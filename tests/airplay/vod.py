"""Exercise the installed Perch handler with clear synthetic VOD over RTSP."""
import argparse
import http.server
import ipaddress
import json
import plistlib
import re
import socket
import subprocess
import tempfile
import threading
import time
from pathlib import Path
import run


def fixture(folder, height=720, high_rate=False, probe120=False, long_gop=False, silent=False, markers=False, high_bitrate=False):
    if height in (1440,2160):
        fixture(folder, 720, silent=silent, markers=markers)
        fps, interval = (30,6) if long_gop else (24,4)
        if high_bitrate:
            fps = 30
        source = '3840x2160' if high_bitrate else '640x360'
        encoding = (['-b:v','24M','-minrate','24M','-maxrate','24M','-bufsize','24M']
                    if high_bitrate else ['-b:v','5M'])
        bandwidth = 30000000 if high_bitrate else 5300000
        size = f'{height*16//9}x{height}'
        if height == 1440:
            fps, interval, source, bandwidth = 60, 4, size, 18000000
            encoding = ['-b:v','12M','-minrate','12M','-maxrate','12M','-bufsize','12M']
        (folder/'uhd').mkdir()
        subprocess.run(['ffmpeg','-v','error','-nostdin','-f','lavfi','-i',
            f'testsrc2=size={source}:rate={fps}','-vf',f'scale={size}','-t','76',
            '-c:v','libvpx-vp9','-deadline','realtime','-cpu-used','8','-row-mt','1',
            '-tile-columns','2','-g',str(fps*interval),*encoding,'-f','hls','-hls_time',str(interval),
            '-hls_playlist_type','vod','-hls_flags','single_file','-hls_segment_type',
            'fmp4','uhd/index.m3u8'],cwd=folder,check=True)
        if high_bitrate:
            playlist = (folder/'uhd/index.m3u8').read_text()
            parts = re.findall(r'#EXTINF:([0-9.]+),.*\n#EXT-X-BYTERANGE:(\d+)@',playlist)
            rates = [8*int(size)/float(seconds)/1e6 for seconds,size in parts]
            assert len(parts)==19 and all(float(d)==4 for d,_ in parts),parts
            print('4K30 fragment Mbit/s min, mean, max',
                  *(round(x,2) for x in (min(rates),sum(rates)/len(rates),max(rates))))
            assert min(rates) >= 20 and max(rates) < 30, rates
        master = folder/'master.m3u8'
        master.write_text(master.read_text().replace('#EXTM3U\n',
            f'#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH={bandwidth},CODECS="vp09.00.50.08,mp4a.40.2",'
            f'RESOLUTION={size},FRAME-RATE={fps}.000,VIDEO-RANGE=SDR,AUDIO="aud"\nuhd/index.m3u8\n'))
        return
    width, fps, kbps = (1920,30,4500) if height==1080 else (1280,25,1200)
    if high_rate:
        assert height == 1080
        fps, kbps = 60, 6500
    if probe120:
        assert height == 720 and not high_rate
        fps, kbps = 120, 5000
    tone = 'sine=frequency=440:sample_rate=44100'
    if markers:
        # 100 ms amplitude pulses on odd seconds, aligned to 24 and 30 fps.
        tone = "aevalsrc='sin(2*PI*440*t)*(0.125+0.5*between(mod(t,2),1,1.1))':s=44100"
    for name, source, opts, seconds in (
        ('video',f'testsrc2=size={width}x{height}:rate={fps}',['-c:v','libx264','-preset','veryfast',
         '-g',str(4*fps),'-sc_threshold','0','-b:v',f'{kbps}k'],4),
        ('audio',tone,['-af','volume=0' if silent else 'volume=0.12','-c:a','aac'],10)):
        (folder/name).mkdir()
        subprocess.run(['ffmpeg','-nostdin','-v','error','-f','lavfi','-i',source,'-t','76',*opts,
                        '-f','hls','-hls_time',str(seconds),'-hls_playlist_type','vod','-hls_flags',
                        'single_file','-hls_segment_type','fmp4',name+'/index.m3u8'],cwd=folder,check=True)
    # Only the expected track exists. Choosing any decoy fails the test.
    def variant(size, rate, path='unexpected', codec='avc1.640028', video_range='SDR',
                group='aud', bandwidth=9000000):
        return (f'#EXT-X-STREAM-INF:BANDWIDTH={bandwidth},CODECS="{codec},mp4a.40.2",'
                f'RESOLUTION={size},FRAME-RATE={rate}.000,VIDEO-RANGE={video_range},'
                f'AUDIO="{group}"\n{path}/index.m3u8\n')
    hd = '1920x1080'
    master = ('#EXTM3U\n' + variant('3840x2160',30) + variant(hd,120 if high_rate else 60) +
              (variant(hd,30) if high_rate else '') +
              variant(hd,30,codec='vp09.00.50.08') + variant(hd,30,video_range='PQ') +
              variant(hd,30,group='missing') +
              variant(f'{width}x{height}',fps,'video',bandwidth=kbps*1000+200000) +
              variant('1280x720' if height==1080 else '854x480',30) +
              '#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="aud",DEFAULT=YES,URI="audio/index.m3u8"\n')
    (folder/'master.m3u8').write_text(master)


def options(hardware=False):
    parser = argparse.ArgumentParser(description=__doc__)
    if hardware:
        parser.add_argument('--silent', action='store_true',
                            help='Encode silent AAC instead of the test tone for unattended runs')
        parser.add_argument('--scrub-gap-ms',type=int,choices=(65,180,240,290),
                            help='Interval between reversal targets in ms (implies --reverse-scrub)')
        parser.add_argument('--reverse-scrub',action='store_true',
                            help='Scrub away and back to the active VP9 decoder before crossing a keyframe')
        parser.add_argument('--boundary-seek',action='store_true',
                            help='Require decoder reuse when moving from 23.5 to 24.25 seconds')
        parser.add_argument('--legacy-preroll', action='store_true',
                            help='Expect the previous 500 ms VP9 settling interval (1.5.1–1.5.3)')
        parser.add_argument('--long-gop',action='store_true',help='Use 2160p30 with six-second keyframes')
        parser.add_argument('--high-bitrate',action='store_true',
                            help='Use native 2160p30 at 24 Mbit/s for continuous playback or seeks')
        parser.add_argument('--continuous',action='store_true',help='Check uninterrupted 76-second UHD playback')
        parser.add_argument('--fail-uhd',action='store_true',help='Interrupt VP9 after startup and verify AVC recovery')
        parser.add_argument('--direct',action='store_true',help='Queue a direct MP4 without Perch')
        parser.add_argument('tv',type=ipaddress.IPv4Address)
    parser.add_argument('--height',type=int,choices=(720,1080,1440,2160) if hardware else (720,1080),default=720)
    if not hardware:
        parser.add_argument('--probe-120',action='store_true')
        parser.add_argument('--allow-60',action='store_true')
    args = parser.parse_args()
    if getattr(args,'allow_60',False) and args.height != 1080:
        parser.error('--allow-60 requires --height 1080')
    if getattr(args,"probe_120",False) and args.height != 720:
        parser.error("--probe-120 requires --height 720")
    if hardware and args.scrub_gap_ms is not None:
        args.reverse_scrub = True
    if hardware and args.reverse_scrub:
        args.boundary_seek = True
    if hardware and args.height == 1440 and (args.direct or args.legacy_preroll):
        parser.error('1440p60 requires the experimental Perch player')
    if hardware and args.high_bitrate:
        if args.height != 2160 or args.fail_uhd or args.direct or args.long_gop or args.legacy_preroll:
            parser.error('--high-bitrate requires the current 2160p four-second Perch fixture')
        if not args.boundary_seek:
            args.continuous = True
    if hardware and args.boundary_seek and (args.height < 1440 or args.direct or args.continuous or
                                            args.fail_uhd or args.legacy_preroll):
        parser.error('--boundary-seek requires the current 1440p or 2160p seek test')
    if hardware and args.continuous and (args.height < 1440 or args.direct or args.fail_uhd):
        parser.error('--continuous requires a 1440p or 2160p Perch fixture without failure injection')
    if hardware and args.fail_uhd and (args.height < 1440 or args.direct):
        parser.error('--fail-uhd requires a 1440p or 2160p Perch fixture')
    if hardware and args.long_gop and (args.height != 2160 or args.direct or args.fail_uhd or args.continuous):
        parser.error('--long-gop requires the standard 2160p seek test')
    return args


def binary(value):
    return plistlib.dumps(value,fmt=plistlib.FMT_BINARY)


def verify_decoder(tv, height, before):
    log = run.run_player_log(tv)
    marker = 'launching URL player: '
    launch = log.rsplit(marker,1)
    if len(launch) != 2 or launch[-1].splitlines()[0] in before:
        raise RuntimeError('No fresh player launch')
    samples = [json.loads(line.split('decoder ',1)[1]) for line in launch[-1].splitlines()
               if 'ms: decoder {' in line]
    if not any(d.get('height')==height and d.get('width')==height*16//9 and
               d.get('ms',0)>0 for d in samples):
        raise RuntimeError(f'Expected {height}p decoder output, got {samples[-2:]}')
    print(f'PASS TV decoder {height}p')


def exercise(sock, url, full, tv, height, direct=False, interrupt=None, continuous=False, long_gop=False, legacy_preroll=False, boundary_seek=False, reverse_scrub=False, scrub_gap_ms=65):
    before = run.run_player_log(tv)
    stream = sock.makefile('rb')
    seq = 0
    def command(name, sid=4, **fields):
        nonlocal seq
        seq += 1
        if name == 'TEARDOWN':
            method = 'TEARDOWN rtsp://'+tv+'/probe'
            body = binary({'streams':[{'type':130,'streamID':sid}]})
        else:
            method = 'POST /command'
            inner = dict(type=name, messageID=seq, kind='request', **fields)
            body = binary({'params':{'data':binary(inner)}})
        sock.sendall((f'{method} RTSP/1.0\r\nCSeq: {seq}\r\nContent-Length: {len(body)}\r\n'
                      f'X-Apple-StreamID: {sid}\r\n'
                      'Content-Type: application/x-apple-binary-plist\r\n\r\n').encode()+body)
        status = stream.readline()
        if b' 200 ' not in status:
            raise ValueError(status)
        length = 0
        while True:
            h = stream.readline()
            if not h or not h.strip():
                break
            if h.lower().startswith(b'content-length:'):
                length = int(h.split(b':')[1])
        if length:
            reply = plistlib.loads(plistlib.loads(stream.read(length))['params']['data'])
            assert reply['messageID'] == seq and reply['type'] == name and reply['kind']=='response'
            return reply['info'] if name=='playbackInfo' else reply

    def wait(playing, minimum, sid=4, uuid="probe"):
        for _ in range(36):
            info = command('playbackInfo', sid=sid)
            def seconds(key):
                return info[key]['value']/info[key]['timescale']
            pos = seconds('position')
            if bool(info['rate']) == playing and pos >= minimum and seconds('duration') >= 75:
                assert info['readyToPlay'] and info['item']['uuid']==uuid
                assert info['seekableTimeRanges'][0]['duration']==info['duration']
                print('Playing' if playing else 'Paused',pos,'of',seconds('duration'))
                return pos
            time.sleep(0.5)
        raise RuntimeError(info)

    # Build 8 may hand off the phone-local and Wi-Fi items in either
    # order. The local player can issue a late pause and stop as it exits.
    old = {'clientBundleID':'com.justsanity.youtvfree.mobile',
           'Content-Location':'http://127.0.0.1:54632/v/old/master-136.m3u8','uuid':'old'}
    if not full and not direct:
        command('insertPlayQueueItem',sid=3,item=old)
    bundle = 'test.direct' if direct else 'com.justsanity.youtvfree.mobile'
    item = {'clientBundleID':bundle,'Content-Location':url,'uuid':'probe'}
    if direct:
        # QuickTime encodes the resume point as CMTime. Explicit seconds
        # take priority if the sender includes both representations.
        item['Start-Position'] = {'timescale':600,'value':12150,'flags':1,'epoch':0}
        if not full:
            item['Start-Position-Seconds'] = 6.0
    command('insertPlayQueueItem',item=item)
    if full and not direct:
        command('insertPlayQueueItem',sid=3,item=old)
    command('setRate',sid=3,rate=0.0)
    command('stop',sid=3)
    if direct:
        command('TEARDOWN',sid=3)
    position = wait(True, 3)
    if direct:
        expected = 20.25 if full else 6.0
        assert expected-0.5 <= position <= expected+3, (position,expected)
        print('PASS direct start',expected)
    verify_decoder(tv,height,before)
    if continuous:
        start = time.monotonic()
        last = position
        advances = []
        for _ in range(44):
            time.sleep(2)
            info = command('playbackInfo')
            t = info['position']['value']/info['position']['timescale']
            if t < 75:
                advances.append(t-last)
            assert t >= last and t-last < 4, (last,t)
            last = t
            if not info['rate'] and t >= 75:
                break
        else:
            raise RuntimeError('VP9 playback did not complete')
        elapsed = time.monotonic()-start
        assert abs(elapsed-(76-position))<5, elapsed
        log = run.run_player_log(tv).rsplit('launching URL player: ',1)[-1]
        assert 'Perch player avc' not in log
        samples = [json.loads(s.split('decoder ',1)[1]) for s in log.splitlines() if 'ms: decoder {' in s]
        active = [s for s in samples if s['ms'] > 0]
        events = re.findall(r'ms: (waiting|stalled)\b',log.partition('ms: playing')[2])
        print('Decoder samples',len(active),'post-start events',events,
              'minimum progress per 2 s poll',round(min(advances),3))
        print('Final decoder sample',active[-1])
        assert all((s['width'],s['height']) == (height*16//9,height) for s in active), 'Resolution changed'
        assert active[-1]['ms'] >= 75000 and min(advances) > 0, 'Incomplete or stalled playback'
        print(f'PASS continuous {height}p',last,'seconds, measured',round(elapsed,2),'seconds after startup')
        command('stop')
        stream.close()
        return
    if interrupt:
        interrupt.set()
        for _ in range(30):
            log = run.run_player_log(tv).rsplit('launching URL player: ',1)[-1]
            # Metadata may report the prior clock at 0x0 before the
            # replacement has produced a single picture.
            avc = log.rpartition('Perch player avc')[2] if 'Perch player avc' in log else ''
            samples = [json.loads(s.split('decoder ',1)[1]) for s in avc.splitlines()
                       if 'ms: decoder {' in s]
            times = [s['ms'] for s in samples if (s['width'],s['height']) == (1280,720)]
            if len(times) >= 2 and times[-1] > times[-2] > 0:
                print('AVC decoder progress (ms)',times[-2:])
                break
            time.sleep(.4)
        else:
            raise RuntimeError('No advancing 720p AVC decoder after VP9 interruption')
        wait(True,position+.5)
        verify_decoder(tv,720,before)
        command('stop')
        stream.close()
        print('PASS fallback after VP9 interruption')
        return
    if full:
        command('setRate', rate=0.0)
        paused = wait(False,1)
        time.sleep(2)
        if abs(wait(False,1)-paused)>0.25:
            raise RuntimeError('Pause drift')
        if height >= 1440 and not direct:
            # The decoder clock is local to the new WebM. Verify its origin
            # independently from the sender's absolute seek positions.
            if legacy_preroll:
                goals = [2.625,3.375,2.75] if long_gop else [1.625,2.375,1.0]
                first_offset = '20.125' if long_gop else '21.125'
                last_offset = '62.25' if long_gop else '64'
            else:
                goals = [2.5,3.25,2.625] if long_gop else [1.5,2.25,0.625]
                first_offset = '20.25' if long_gop else '21.25'
                last_offset = '62.375' if long_gop else '64.375'
            command('seek', time={'timescale':1000,'value':22750})
            for _ in range(20):
                log = run.run_player_log(tv).rsplit('launching URL player: ',1)[-1]
                if f'Perch seek target={goals[0]:.3f}' in log:
                    break
                time.sleep(.5)
            else:
                raise RuntimeError('Paused VP9 seek never landed')
            time.sleep(1)
            paused = wait(False,22.7)
            assert abs(paused-22.75) < .25, paused
            if reverse_scrub:
                # End just ahead of the paused decoder. A premature reload
                # would discard it and force another seek back to this GOP.
                intervals = []
                for target in (55000, 62000, 8000, 41000, 16000):
                    sent = time.monotonic()
                    command('seek', time={'timescale':1000,'value':target})
                    time.sleep(max(0, scrub_gap_ms/1000 - (time.monotonic()-sent)))
                    intervals.append(round(1000*(time.monotonic()-sent)))
                print('Scrub intervals ms',intervals)
            command('seek', time={'timescale':1000,'value':23500})
            for _ in range(10):
                log = run.run_player_log(tv).rsplit('launching URL player: ',1)[-1]
                if f'Perch seek target={goals[1]:.3f}' in log:
                    break
                time.sleep(.4)
            assert 'Perch reuse decoder' in log and log.count('Perch player vp9 offset='+first_offset) == 1
            if reverse_scrub:
                assert log.count('Perch player vp9 offset=') == 2, 'Reload during scrub'
                print('PASS direction changes preserved the paused decoder')
            time.sleep(.5)
            paused = wait(False,23.5)
            assert abs(paused-23.5) < .25, paused
            if boundary_seek:
                # Both four- and six-second fixtures have a sync frame at 24 s.
                goals.insert(2,24.25-float(first_offset))
                loads = log.count('Perch player vp9 offset=')
                command('seek',time={'timescale':1000,'value':24250})
                for _ in range(12):
                    log = run.run_player_log(tv).rsplit('launching URL player: ',1)[-1]
                    if f'Perch seek target={goals[2]:.3f}' in log:
                        break
                    time.sleep(.4)
                else:
                    raise RuntimeError('Cross-keyframe VP9 seek never landed on the existing decoder')
                assert log.count('Perch player vp9 offset=') == loads
                assert log.count('Perch reuse decoder') == 2
                time.sleep(.5)
                paused = wait(False,24.25)
                assert abs(paused-24.25) < .25, paused
        command('setRate',rate=1.0)
        wait(True,paused+1)
        ranges = command('property',property='seekableTimeRanges')
        assert ranges['key']=='seekableTimeRanges' and ranges['value'][0]['duration']['value']==76000000
        assert command('seek',time={'timescale':1000,'value':65000})['type']=='seek'
        wait(True,67)
        wait(False,75.95 if height >= 1440 and not direct else 75)
        if height >= 1440 and not direct:
            log = run.run_player_log(tv).rsplit('launching URL player: ',1)[-1]
            assert 'Perch player vp9 offset='+last_offset in log and 'Perch player avc' not in log
            landings = re.findall(r'Perch seek target=([0-9.]+) landed=([0-9.]+) elapsedMs=(\d+)', log)
            print('VP9 target, landed, elapsed ms',landings)
            if reverse_scrub:
                # Installed 1.5.5 lacks dispatch timing. Newer helpers must
                # release only the final target from the six-command burst.
                trace = run.ssh(tv, "grep -E 'launching URL player:|Perch dispatch serial=' "
                                   "/tmp/rpiplay.log | tail -n 30").rsplit('launching URL player: ',1)[-1]
                waits = re.findall(r'Perch dispatch serial=(\d+) waitMs=(\d+)', trace)
                if waits:
                    print('VP9 serial, dispatch delay ms',waits)
                    assert [int(n) for n,_ in waits] == [1,7,8,9], waits
                    assert int(waits[1][1]) >= 320, waits
            assert [float(x[0]) for x in landings] == goals, landings
            assert all(0 <= float(t)-float(goal) < .25 for goal,t,_ in landings)
            tail = log.rsplit('Perch player vp9 offset='+last_offset,1)[-1]
            assert any(f'"width":{height*16//9},"height":{height}' in line for line in tail.splitlines())
    elif direct:
        # Replace an active item twice without a disconnect. Each previous
        # stream sends a late stop and teardown after the new insertion.
        for sid, target in ((5, 32), (6, 11)):
            before = run.run_player_log(tv)
            uuid = f'probe-{sid}'
            selected = url+'&switch='+str(sid)
            item.update({'Content-Location': selected, 'uuid': uuid,
                         'Start-Position-Seconds': float(target)})
            command('insertPlayQueueItem', sid=sid, item=item)
            command('stop', sid=sid-1)
            command('TEARDOWN', sid=sid-1)
            actual = wait(True, target-.5, sid, uuid)
            assert actual < target+4, (actual, target)
            verify_decoder(tv, height, before)
        print('PASS repeated queue replacements with late stops and teardowns')
        command('TEARDOWN',sid=sid)
        url = selected
        log = run.ssh(tv,'grep -E "launching URL player:|old pipeline gone" /tmp/rpiplay.log | tail -n 8')
        assert url in log and 'old pipeline gone' in log.rsplit(url,1)[-1]
        print('PASS stale teardown ignored and matching teardown closed the player before disconnect')
    else:
        command('stop')
    stream.close()


def main(tv, height, direct=False, fail_uhd=False, continuous=False, long_gop=False, legacy_preroll=False, boundary_seek=False, silent=False, reverse_scrub=False, scrub_gap_ms=65, high_bitrate=False):
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        if direct:
            subprocess.run(['ffmpeg','-v','error','-nostdin','-f','lavfi','-i',
                f'testsrc2=size={height*16//9}x{height}:rate=25','-f','lavfi','-i','sine=frequency=440',
                '-t','76','-af','volume=0' if silent else 'volume=0.03','-c:a','aac','-c:v','libx264','-preset','veryfast',
                '-g','25','-movflags','+faststart','direct.mp4'],cwd=folder,check=True)
        else:
            fixture(folder,height,long_gop=long_gop,silent=silent,high_bitrate=high_bitrate)
        with socket.create_connection((tv,7001),timeout=8) as first:
            host = first.getsockname()[0]
            interrupt = threading.Event() if fail_uhd else None
            class FixtureMedia(run.Media):
                def do_GET(self):
                    if interrupt and self.path == '/v/probe/uhd/index.m4s':
                        self.server.requests += 1
                        if self.server.requests >= 5:
                            interrupt.wait(timeout=15)
                            return self.send_error(503)
                    super().do_GET()
            server = http.server.ThreadingHTTPServer((host,0),FixtureMedia)
            server.requests = 0
            server.tv, server.fetches = tv, []
            server.files = {'/v/probe/'+p.relative_to(folder).as_posix():p
                            for p in folder.rglob('*') if p.is_file()}
            threading.Thread(target=server.serve_forever,daemon=True).start()
            url = f'http://{host}:{server.server_port}/v/probe/master.m3u8'
            try:
                if direct:
                    url = url.rsplit('/',1)[0]+'/direct.mp4'
                exercise(first,url,True,tv,height,direct,interrupt,continuous,long_gop,legacy_preroll,boundary_seek,reverse_scrub,scrub_gap_ms)
            finally:
                print('Fetches',server.fetches[:12])
        if interrupt or continuous:
            server.shutdown()
            return
        time.sleep(2)
        with socket.create_connection((tv,7001),timeout=8) as second:
            # Decoder evidence is keyed by the launch URL. Perch generates
            # its own new token, direct playback needs a distinct marker.
            if direct:
                url += '?attempt=2'
            exercise(second,url,False,tv,height,direct)
        server.shutdown()
        print('PASS', 'direct queue' if direct else 'both Perch queue orders',
              'playback clock, pause, resume, seek, end and reconnect')


if __name__ == '__main__':
    args = options(hardware=True)
    main(str(args.tv),args.height,args.direct,args.fail_uhd,args.continuous,args.long_gop,args.legacy_preroll,args.boundary_seek,args.silent,args.reverse_scrub,args.scrub_gap_ms or 65,args.high_bitrate)
