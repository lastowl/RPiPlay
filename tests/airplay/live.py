"""Exercise a sliding live HLS window on an idle open-profile webOS receiver."""
import argparse
import contextlib
import http.client
import http.server
import ipaddress
import json
import plistlib
import re
import secrets
import socket
import tempfile
import threading
import time
from pathlib import Path

import controls
import run


def exercise(tv, folder):
    controls.generate(folder)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as route:
        route.connect((tv,7001))
        host = route.getsockname()[0]
    run.require_idle(tv,host)
    prefix = '/'+secrets.token_hex(10)+'/'
    playlist = prefix+'live.m3u8'
    updates = []
    files = sorted(folder.glob('clip*.ts'),key=lambda p:int(p.stem[4:]))
    assert len(files) == 15
    start = time.monotonic()

    class Window(run.Media):
        def do_GET(self):
            if self.path != playlist or self.client_address[0] != tv:
                return super().do_GET()
            first = min(9,int((time.monotonic()-start)/2))
            updates.append(first)
            data = ('#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:2\n'
                    f'#EXT-X-MEDIA-SEQUENCE:{first}\n'+''.join(
                    '#EXTINF:2.000,\n'+p.name+'\n' for p in files[first:first+6])).encode()
            self.send_response(200)
            self.send_header('Cache-Control','no-store')
            self.send_header('Content-Type','application/vnd.apple.mpegurl')
            self.send_header('Content-Length',str(len(data)))
            self.end_headers()
            if self.command != 'HEAD':
                self.wfile.write(data)

    with http.server.ThreadingHTTPServer((host,0),Window) as server:
        server.tv,server.fetches = tv,[]
        server.files = {prefix+p.name:p for p in files}
        threading.Thread(target=server.serve_forever,daemon=True).start()
        url = f'http://{host}:{server.server_port}{playlist}'
        headers = {'Content-Type':'application/x-apple-binary-plist','X-Apple-Session-ID':secrets.token_hex(12)}
        with contextlib.closing(http.client.HTTPConnection(tv,7001,timeout=8)) as conn:
            def command(method,path,body=b''):
                conn.request(method,path,body,headers)
                resp = conn.getresponse()
                data = resp.read()
                assert resp.status == 200,(resp.status,path)
                return data
            command('POST','/play',run.play_body(url))
            try:
                positions = []
                for _ in range(32):
                    time.sleep(.5)
                    v = plistlib.loads(command('GET','/playback-info'))
                    if v['readyToPlay'] and v['rate'] == 1 and v['position'] > 0:
                        positions.append(v['position'])
                print('window',v['duration'],'positions',[round(x,2) for x in positions])
                log = run.run_player_log(tv)
                assert url in log
                frames = [json.loads(x) for x in re.findall(r'ms: decoder (\{.*\})',log.rsplit(url,1)[-1])]
                samples = [f['ms'] for f in frames if (f['width'],f['height'])==(640,360)]
                print('playlist sequence',updates,'segments',server.fetches,'decoder',samples)
                assert max(updates)-min(updates)>=4
                assert any(f.name in server.fetches for f in files[updates[0]+6:])
                # webOS rebases currentTime when each two-second segment expires.
                # Count motion between rebases, excluding the initial live-edge jump.
                deltas = [b-a for a,b in zip(positions,positions[1:])]
                assert len(positions) >= 20 and abs(v['duration']-12) < .1
                assert sum(d < -.5 for d in deltas) >= 4
                assert sum(d for d in deltas if 0 < d <= 1.6) > 6
                assert len(samples) >= 8 and sum(b>a for a,b in zip(samples,samples[1:])) >= 4
                assert 'HEVC HLS via continuous TS' not in log.rsplit(url,1)[-1]
                assert v['readyToPlay'] and v['rate']==1
                print('PASS live HLS across playlist updates')
            finally:
                command('POST','/stop')
                server.shutdown()


if __name__=='__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tv',type=ipaddress.IPv4Address)
    with tempfile.TemporaryDirectory() as tmp:
        exercise(str(parser.parse_args().tv),Path(tmp))
