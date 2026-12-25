"""Exercise a paired LG with Mac senders or an iPhone Safari test page."""
import argparse
import contextlib
import http.server
import ipaddress
import json
import re
import secrets
import socket
import subprocess
import tempfile
import threading
import time
from pathlib import Path
from types import SimpleNamespace

import run
import route as receiver_route


def osa(script, *args):
    return subprocess.check_output(['osascript', '-e', script, *args], text=True, timeout=15).strip()


def generate(clip, uhd=False, silent=False):
    if uhd:
        # Loop a closed six-second GOP sequence to bound encode time.
        seed = clip.with_name('seed.mp4')
        subprocess.run(['ffmpeg','-nostdin','-v','error','-f','lavfi','-i','testsrc2=size=3840x2160:rate=24',
                        '-t','6','-c:v','libx265','-preset','ultrafast','-pix_fmt','yuv420p',
                        '-x265-params','log-level=error:keyint=48:min-keyint=48:scenecut=0:open-gop=0',
                        '-b:v','5M','-tag:v','hvc1',seed],check=True)
        video = ['-stream_loop','29','-i',seed]
        encoder = ['-c:v','copy','-tag:v','hvc1']
    else:
        video = ['-f','lavfi','-i','testsrc2=size=1280x720:rate=25']
        encoder = ['-c:v','libx264','-preset','ultrafast','-b:v','1400k','-g','50']
    audio = 'anullsrc=r=44100:cl=stereo' if silent else 'sine=frequency=440'
    subprocess.run(['ffmpeg','-nostdin','-v','error',*video,'-f','lavfi','-i',audio,
                    '-t','180','-af','volume=0.02',*encoder,'-c:a','aac','-movflags','+faststart',clip],check=True)
    tracks = json.loads(subprocess.check_output(['ffprobe','-v','error','-show_entries',
        'stream=codec_name,width,height','-of','json',clip]))['streams']
    assert [t['codec_name'] for t in tracks] == ['hevc' if uhd else 'h264','aac']
    size = (3840,2160) if uhd else (1280,720)
    assert (tracks[0]['width'],tracks[0]['height']) == size
    print('Source',tracks)
    return size


def pick(name, title, app):
    osa('''on run argv
set targetName to item 1 of argv
set clipName to item 2 of argv
set appName to item 3 of argv
tell application "System Events" to tell process appName
    if appName is "AVPlayerProbe" then
        set picker to button 1 of window clipName
        click picker
    else if appName is "QuickTime Player" then
        set picker to first button of window clipName whose description is "show external playback menu"
        click picker
    end if
    set reason to "no matching device"
    repeat with attempt from 1 to 14
        delay 0.5
        try
            if appName is "Safari" then
                set routes to table 1 of scroll area 1 of pop over 1 of window clipName
            else
                set routes to table 1 of scroll area 1 of pop over 1 of button 1 of picker
            end if
            tell routes
                repeat with i from 1 to count of rows
                    tell UI element 1 of row i
                        if (exists static text 1) and (exists checkbox 1) then
                            if value of static text 1 is targetName then
                                if value of checkbox 1 is 0 then click checkbox 1
                                return
                            end if
                        end if
                    end tell
                end repeat
            end tell
        on error msg
            set reason to msg
        end try
    end repeat
end tell
error "AirPlay receiver missing " & reason
end run''',name,title,app)


# Only touch the two named rows in the new probe's own picker. Route rows
# may reorder after a click, so look both up again for each operation.
GROUP_PICKER = """on run argv
set probePID to (item 1 of argv) as integer
set peerName to item 2 of argv
set operation to item 3 of argv
set peerKind to item 4 of argv
tell application "System Events"
    tell first application process whose unix id is probePID
        set picker to button 1 of window "RPiPlay AVPlayer probe"
        if not (exists pop over 1 of button 1 of picker) then
            click picker
            delay 0.3
        end if
        if not (exists table 1 of scroll area 1 of pop over 1 of button 1 of picker) then return "pending"
        try
            set routes to table 1 of scroll area 1 of pop over 1 of button 1 of picker
            set lgBox to missing value
            set peerBox to missing value
            set peerStatus to "missing-peer"
            tell routes
                repeat with idx from 1 to count of rows
                    tell UI element 1 of row idx
                        if exists static text 1 then
                            set labelText to value of static text 1
                            considering case, diacriticals and punctuation
                                if labelText is "LG Music Test" and (exists checkbox 1) then
                                    if lgBox is not missing value then error "Ambiguous test receiver"
                                    set lgBox to checkbox 1
                                else if labelText is peerName then
                                    -- Bonjour may add a suffix the picker omits. Never
                                    -- select a same-named speaker as the Apple TV.
                                    if exists image 1 then
                                        if peerStatus is "missing-peer" then set peerStatus to "icon-" & (description of image 1)
                                        if description of image 1 is peerKind then
                                            if peerBox is not missing value or peerStatus is "connecting" then error "Ambiguous AirPlay destination"
                                            if exists checkbox 1 then
                                                set peerBox to checkbox 1
                                            else if (role of UI elements) contains "AXBusyIndicator" then
                                                set peerStatus to "connecting"
                                            end if
                                        end if
                                    end if
                                end if
                            end considering
                        end if
                    end tell
                end repeat
            end tell
            if peerBox is missing value then return peerStatus
            if operation is "release" then
                if value of peerBox is 1 then click peerBox
                return "released"
            end if
            if lgBox is missing value then return "missing-lg"
            set state to ((value of lgBox) as text) & ((value of peerBox) as text)
            if operation is "peer-first" and state is "00" then
                click peerBox
                return "selected-peer"
            end if
            if operation is "lg-second" and state is "01" then
                click lgBox
                return "selected-lg"
            end if
            if operation is "first" and state is "00" then
                click lgBox
                return "selected-lg"
            end if
            if operation is "second" and state is "10" then
                click peerBox
                return "selected-peer"
            end if
            return state
        on error number -1719
            return "pending"
        end try
    end tell
end tell
end run"""


def group_trial(pid, peer, ready=None, peer_kind="Apple TV", peer_first=False):
    """Join and release only a previously unchecked second destination."""
    if peer_kind not in ('Apple TV', 'TV'):
        raise ValueError('Expected a TV destination')
    def wait(operation, expected, forbidden=()):
        state = 'pending'
        for _ in range(12):
            previous = state
            state = osa(GROUP_PICKER, str(pid), peer, operation, peer_kind)
            if previous != state:
                print("Group picker", operation, state, flush=True)
            if state == expected:
                return
            if state in forbidden:
                raise RuntimeError(f'Unexpected route state during {operation}: {state}')
            time.sleep(.4)
        raise RuntimeError(f'Group picker {operation} expected {expected}, saw {state}')

    if peer_first:
        wait('peer-first', 'selected-peer', ('10','11','01'))
    else:
        wait('first', 'selected-lg', ('10','11','01'))
        wait('second', 'selected-peer', ('11','01'))
    try:
        if peer_first:
            wait('inspect', '01', ('10','11'))
            time.sleep(3)
            wait('lg-second', 'selected-lg', ('10','11','00'))
        wait('inspect', '11')
        if ready:
            ready.touch()
        time.sleep(12)
        wait('inspect', '11', ('00',))
        print('PASS both named route checkboxes selected twelve seconds apart', flush=True)
    finally:
        wait('release', 'released')
    wait('inspect', '10', ('00',))
    print('PASS second route released, LG still selected', flush=True)


def safari(name, page, fetched):
    win = int(osa(f'''tell application "Safari"
activate
make new document with properties {{URL:"{page}"}}
return id of front window
end tell'''))
    ax = 'tell application "System Events" to tell process "Safari" to '
    attr = 'attribute "AXEnhancedUserInterface"'
    previous = osa(ax+'return value of '+attr)
    try:
        osa(ax+'set value of '+attr+' to true')
        time.sleep(2)
        # Safari may start playback but ignore a scripted AXPress for the
        # route picker. Use a mouse event only over our named page button.
        coords = osa('''tell application "System Events" to tell process "Safari"
            if not frontmost or name of front window is not "RPiPlay Safari probe" then error "Probe not in front"
            set route to button "Choose AirPlay receiver" of group 1 of UI element 1 of scroll area 1 of group 1 of group 1 of tab group 1 of splitter group 1 of front window
            set {x,y} to position of route
            set {w,h} to size of route
            return {x + w div 2,y + h div 2}
        end tell''')
        x,y = map(int,coords.split(','))
        subprocess.run(['swift','-e','''import AppKit
import ApplicationServices
let p = CGPoint(x: Int(CommandLine.arguments[1])!, y: Int(CommandLine.arguments[2])!)
var button: AXUIElement?
var title: CFTypeRef?
guard NSWorkspace.shared.frontmostApplication?.bundleIdentifier == "com.apple.Safari",
      AXUIElementCopyElementAtPosition(AXUIElementCreateSystemWide(),Float(p.x),Float(p.y),&button) == .success,
      let button = button,
      AXUIElementCopyAttributeValue(button,kAXTitleAttribute as CFString,&title) == .success,
      title as? String == "Choose AirPlay receiver" else { exit(1) }
let original = CGEvent(source:nil)?.location
for type in [CGEventType.mouseMoved,.leftMouseDown,.leftMouseUp] {
    CGEvent(mouseEventSource:nil,mouseType:type,mouseCursorPosition:p,mouseButton:.left)?.post(tap:.cghidEventTap)
    usleep(85000)
}
if let point = original { CGWarpMouseCursorPosition(point) }
''',str(x),str(y)],check=True)
        if not fetched.wait(2):
            pick(name, 'RPiPlay Safari probe', 'Safari')
        for _ in range(50):
            time.sleep(1)
            title = osa(f'tell application "Safari" to return name of window id {win}')
            if title.startswith('PASS RPiPlay'):
                return
            if title.startswith('FAIL RPiPlay'):
                raise RuntimeError(title)
        raise TimeoutError("Safari did not finish the wireless playback test")
    finally:
        if previous == 'false':
            osa(ax+'set value of '+attr+' to false')
        osa(f'tell application "Safari" to if URL of current tab of window id {win} is "{page}" then close current tab of window id {win}')


def check_closed(tv, url):
    for _ in range(10):
        log = run.ssh(tv, 'grep -E "launching URL player:|old pipeline gone" /tmp/rpiplay.log | tail -n 10')
        if url in log and 'old pipeline gone' in log.rsplit(url,1)[-1]:
            print('PASS TV player closed')
            return
        time.sleep(.4)
    raise RuntimeError("Receiver did not release the video pipeline")


def avplayer(name, folder, url):
    binary = folder/'AVPlayerProbe'
    subprocess.run(['swiftc',Path(__file__).with_name('AVPlayerProbe.swift'),'-o',binary],check=True)
    with subprocess.Popen([binary,url]) as proc:
        try:
            time.sleep(2)
            pick(name, 'RPiPlay AVPlayer probe', 'AVPlayerProbe')
            if proc.wait(timeout=55):
                raise RuntimeError(f'AVPlayer failed at status {proc.returncode}')
        finally:
            if proc.poll() is None:
                proc.terminate()


@contextlib.contextmanager
def test_origin(tv, host, port):
    origin = f'http://{ipaddress.IPv4Address(host)}:{int(port)}'
    path = '/media/developer/apps/usr/palm/services/com.rpiplay.airplay.service/perch/hls-origin'
    # Never replace an existing administrator setting. Only remove our own file.
    inode = run.ssh(tv, f'set -eC; umask 077; echo {origin} > {path}; stat -c %i {path}')
    if not inode.isdigit():
        raise RuntimeError('Could not verify temporary media origin')
    try:
        yield
    finally:
        run.ssh(tv, f'test "$(stat -c %i {path})" = {inode} && '
                    f'test "$(cat {path})" = {origin} && rm {path} && test ! -e {path}')
        print('Temporary media origin removed')


def exercise(tv, name, folder, uhd=False, sender="quicktime", hls=False, handoff=False,
             allow_origin=False, silent=False):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as route:
        route.connect((tv, 7001))
        host = route.getsockname()[0]
    run.require_idle(tv,host)
    clip = folder / ('RPiPlayProbe-' + secrets.token_hex(5) + '.mp4')
    size = generate(clip, uhd, silent=silent)
    files = {'/'+clip.name:clip}
    if hls:
        source = clip
        clip = clip.with_suffix('.m3u8')
        subprocess.run(['ffmpeg','-nostdin','-v','error','-i',source,'-c','copy','-f','hls',
                        '-hls_time','2','-hls_playlist_type','vod',clip],check=True)
        files = {'/'+f.name:f for f in folder.iterdir() if f.suffix in ('.ts','.m3u8')}
    fetched = threading.Event()
    tv_files = set()
    mobile = sender == 'iphone'
    browser = sender in ('iphone','safari')
    prefix = '/'+secrets.token_urlsafe(12) if browser else ''
    if browser:
        files = {prefix+k:v for k,v in files.items()}
    stages = []
    opened = threading.Event()
    finished = threading.Event()
    lock = threading.Lock()
    phone = None if mobile else host

    class Probe(run.Media):
        def do_POST(self):
            stage = self.path.rsplit('/',1)[-1]
            if (not browser or self.client_address[0] != phone or
                self.path != prefix+'/stage/'+stage or
                stage not in ('picker','wireless','pause','complete','failed')):
                return self.send_error(404)
            self.send_response(204)
            self.end_headers()
            stages.append(stage)
            print('Browser',stage,flush=True)
            if stage in ('complete','failed'):
                finished.set()

        def do_GET(self):
            # Keep run.Media peer validation local to this request.
            nonlocal phone
            peer = self.client_address[0]
            self.connection.settimeout(8)
            if mobile and self.path == prefix+'/mobile' and peer != tv and self.command == 'GET':
                with lock:
                    if phone is None:
                        phone = peer
                        opened.set()
                        print('Test page opened',flush=True)
            if peer not in (phone, tv):
                return self.send_error(404)
            if browser and peer == phone and self.path == prefix+'/mobile':
                page = Path(__file__).with_name('safari-probe.html').read_text()
                data = page.replace('CLIP_URL',clip.name).encode()
                self.send_response(200)
                self.send_header('Content-Type','text/html')
                self.send_header('Cache-Control','no-store')
                self.send_header('Referrer-Policy','no-referrer')
                self.send_header('Content-Length',str(len(data)))
                self.end_headers()
                self.wfile.write(data)
                return
            self.server = SimpleNamespace(tv=peer, files=self.server.files, fetches=self.server.fetches)
            if peer == tv and self.command == 'GET' and self.path in self.server.files:
                tv_files.add(self.path)
                fetched.set()
            super().do_GET()

    def qt(commands):
        return osa(f'tell application "QuickTime Player" to tell document "{clip.name}"\n{commands}\nend tell')

    def sample(commands):
        pos, duration, playing = qt(commands + '\nreturn {current time, duration, playing}').split(', ')
        print(commands.splitlines()[0], pos, playing, 'duration', duration)
        assert abs(float(duration)-180)<.1
        return float(pos), playing == 'true'

    with http.server.ThreadingHTTPServer((host,0), Probe) as server, contextlib.ExitStack() as stack:
        if allow_origin:
            stack.enter_context(test_origin(tv, host, server.server_port))
        server.files = files
        server.fetches = []
        threading.Thread(target=server.serve_forever,daemon=True).start()
        url = f'http://{host}:{server.server_port}{prefix}/{clip.name}'
        try:
            if browser:
                start = receiver_route.cursor(tv)
                page = url.rsplit('/',1)[0]+'/mobile'
                try:
                    if mobile:
                        print('Open in Safari',page,flush=True)
                        print('Choose',name,'and leave the page open.',flush=True)
                        if not opened.wait(180):
                            raise TimeoutError('No Safari page request within three minutes')
                    else:
                        safari(name,page,fetched)
                    if not finished.wait(90 if mobile else 5) or 'complete' not in stages:
                        raise RuntimeError(f'Safari incomplete. Events {stages}, TV fetch {fetched.is_set()}')
                finally:
                    for event in receiver_route.events(tv,start)[1][-12:]:
                        print(event)
            elif sender == "avplayer":
                avplayer(name,folder,url)
            else:
                osa(f'tell application "QuickTime Player"\nactivate\nopen URL "{url}"\ndelay 1\nend tell')
                if handoff:
                    local,playing = sample('set current time to 60\nplay\ndelay 0.9')
                    assert playing and 60 <= local <= 65 and not fetched.is_set()
                pick(name, clip.name, "QuickTime Player")
                if not fetched.wait(20):
                    raise RuntimeError('No media request from TV')
                pos,playing = sample('delay 5')
                assert playing and pos > 0
                if handoff:
                    assert local-1 <= pos <= local+15, (local,pos)
                paused,playing = sample('pause\ndelay 2')
                assert not playing
                for target in (120, 25):
                    pos,playing = sample(f'set current time to {target}\ndelay 3')
                    assert not playing and abs(pos-target)<.5, (pos,target)
                pos,playing = sample('play\ndelay 4')
                assert playing and 25.5 < pos < 31
                pos,playing = sample('set current time to 90\ndelay 4')
                assert playing and 90 < pos < 96
            assert prefix+'/'+clip.name in tv_files, 'No direct TV media GET'
            if hls:
                assert any(path.endswith('.ts') for path in tv_files)
                print('PASS TV fetched the HLS playlist and media segments')
            log = run.run_player_log(tv)
            assert url in log
            log = log.rsplit(url,1)[-1]
            if allow_origin:
                assert 'HEVC HLS via continuous TS' in log
            frames = [json.loads(x) for x in re.findall(r'ms: decoder (\{.*\})',log)]
            if handoff:
                early = [f['ms']/1000 for f in frames if (f['width'],f['height'])==size][:5]
                assert any(local-1 <= t <= local+15 for t in early), early
                print('PASS handoff, local and early TV positions',local,early)
            for target in (120,25,90):
                assert any((f['width'],f['height'])==size and abs(f['ms']-target*1000)<500 for f in frames), target
            print('PASS direct URL, paused seeks, resume and playing seek')
        finally:
            try:
                if sender == "quicktime":
                    osa(f'tell application "QuickTime Player" to if exists document "{clip.name}" then close document "{clip.name}" saving no')
            finally:
                server.shutdown()
        check_closed(tv,url)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tv',type=ipaddress.IPv4Address)
    parser.add_argument('name',help='Exact AirPlay menu name')
    parser.add_argument('--uhd',action='store_true',help='Use a 2160p24 HEVC/AAC MP4')
    parser.add_argument('--sender',choices=('quicktime','avplayer','safari','iphone'),default='quicktime')
    parser.add_argument('--hls',action='store_true',help='Remux the test clip to MPEG-TS HLS')
    parser.add_argument('--handoff',action='store_true',help='Start QuickTime locally at 60 s before selecting AirPlay')
    parser.add_argument('--test-origin',action='store_true',help='Temporarily configure this Mac and port on the rooted TV')
    parser.add_argument('--silent', action='store_true', help='Use silent stereo AAC for unattended checks')
    args = parser.parse_args()
    if args.test_origin and not (args.sender == 'iphone' and args.hls and args.uhd):
        parser.error('--test-origin requires --sender iphone --uhd --hls')
    if args.handoff and args.sender != 'quicktime':
        parser.error('--handoff uses QuickTime')
    with tempfile.TemporaryDirectory() as tmp:
        exercise(str(args.tv),args.name,Path(tmp),args.uhd,args.sender,args.hls,args.handoff,args.test_origin,args.silent)
