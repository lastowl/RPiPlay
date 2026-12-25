"""Exercise green/yellow keys with generated HLS on an idle rooted LG."""
import argparse
import contextlib
import hashlib
import subprocess
import http.client
import http.server
import ipaddress
import json
from pathlib import Path
import re
import secrets
import socket
import tempfile
import threading
import time

import run
from test_master import fixture


@contextlib.contextmanager
def test_page(tv, url):
    """Instrument only the exact generated clip. Restore before exiting."""
    path = '/media/developer/apps/usr/palm/applications/com.rpiplay.airplay/index.html'
    original = (run.ROOT/'webos-build/app/index.html').read_bytes()
    marker = b'document.addEventListener("keydown",key,true);'
    assert original.count(marker)==1
    js = """
    if (playUrlForTest === %s) {
        var stage = 0, next = 3;
        video.addEventListener('timeupdate', function(){
            if (stage >= 3 || video.currentTime < next || video.seeking) return;
            var code = [405,405,404][stage++];
            next = video.currentTime + 2;
            report('Track test key=' + code);
            key({keyCode:code,preventDefault:function(){}});
        });
    }
    """ % json.dumps(url)
    test = original.replace(b'plan, switchAudio) {', b'plan, switchAudio, playUrlForTest) {')
    test = test.replace(b'video.load();\n                });\n            } else if (result && result.ts',
                        b'video.load();\n                }, playUrl);\n            } else if (result && result.ts')
    assert b'}, playUrl);' in test
    test = test.replace(marker,marker+js.encode())
    def install(expected, data):
        old = hashlib.md5(expected).hexdigest()
        new = hashlib.md5(data).hexdigest()
        command = f"""set -e
p={path}
test "$(md5sum "$p" | cut -d " " -f1)" = {old}
tmp=$(mktemp "$p.tracks.XXXXXX")
cp -p "$p" "$tmp"
cat >"$tmp"
test "$(md5sum "$tmp" | cut -d " " -f1)" = {new}
mv "$tmp" "$p"
"""
        subprocess.run(['ssh','-oBatchMode=yes','-oStrictHostKeyChecking=yes',
                        '-oHostKeyAlgorithms=+ssh-rsa','-oPubkeyAcceptedAlgorithms=+ssh-rsa',
                        'root@'+tv,command],input=data,check=True,timeout=12)
    install(original,test)
    try:
        yield
    finally:
        install(test,original)
        print('Restored installed player')


def exercise(tv, folder, manual):
    fixture(folder, 48)
    with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as route:
        route.connect((tv,7001))
        host = route.getsockname()[0]
    run.require_idle(tv,host)
    prefix = '/'+secrets.token_hex(12)+'/'
    with http.server.ThreadingHTTPServer((host,0),run.Media) as server, contextlib.closing(
            http.client.HTTPConnection(tv,7001,timeout=8)) as conn:
        server.files = {prefix+p.name:p for p in folder.iterdir()}
        server.tv, server.fetches = tv, []
        threading.Thread(target=server.serve_forever,daemon=True).start()
        url = f'http://{host}:{server.server_port}{prefix}master.m3u8'
        headers = {'Content-Type':'application/x-apple-binary-plist','X-Apple-Session-ID':secrets.token_hex(16)}

        def post(endpoint, data=b''):
            conn.request('POST',endpoint,data,headers)
            res = conn.getresponse()
            res.read()
            assert res.status==200, (endpoint,res.status)

        def wait(check):
            deadline = time.monotonic()+16
            while time.monotonic()<deadline:
                time.sleep(.6)
                log = run.run_player_log(tv)
                if url not in log:
                    continue
                current = log.rsplit('launching URL player: ',1)[-1]
                assert current.startswith(url), 'Different playback session'
                frames = [json.loads(x) for x in re.findall(r'ms: decoder (\{.*\})',current)]
                if check(current,frames):
                    return frames[-1]['ms']
            raise RuntimeError((server.fetches[-8:],log[-650:]))

        with contextlib.nullcontext() if manual else test_page(tv,url):
            try:
                post('/play',run.play_body(url))
                start = wait(lambda log,f:'HLS caption visible' in log and 'HLS master audio=2' in log
                             and f and f[-1]['width']==320 and f[-1]['ms']>2000)
                print('PASS initial playback and captions',start)
                assert not any(x.startswith('1-') for x in server.fetches)
                if manual: print('Press yellow twice, two seconds apart')
                wait(lambda log,f:log.count('HLS caption visible')>=2)
                print('PASS yellow key caption cycle')
                before = wait(lambda log,f:bool(f))
                if manual: print('Press green once and listen for a higher tone')
                after = wait(lambda log,f:any(x.startswith('1-') for x in server.fetches)
                             and 'HLS seek target=' in log and f and not f[-1]['muted']
                             and f[-1]['width']==320 and f[-1]['ms']>before+1800)
                log = run.run_player_log(tv).rsplit(url,1)[-1]
                landing = re.search(r'HLS seek target=([0-9.]+) landed=([0-9.]+)',log)
                assert landing, 'Missing switch timestamp'
                target, actual = map(float,landing.groups())
                assert target <= actual < target+.65, (target, actual)
                samples = [json.loads(x) for x in re.findall(r'ms: decoder (\{.*\})',log[landing.end():])]
                assert samples and all(f['muted'] or f['ms'] >= target*1000-50 for f in samples),samples
                print('Switch target and landing',target,actual)
                print('PASS green key alternate audio and resumed decoder',before,after)
            finally:
                try:
                    post('/stop')
                finally:
                    server.shutdown()


if __name__=='__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tv',type=ipaddress.IPv4Address)
    parser.add_argument('--manual',action='store_true',help='Use the physical remote without instrumenting the page')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        exercise(str(args.tv),Path(tmp),args.manual)
