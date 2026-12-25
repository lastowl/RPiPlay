"""Direct video controls on a physical webOS receiver. Replaces playback."""
import argparse
import contextlib
import json
import re
import http.client
import http.server
import ipaddress
import plistlib
import secrets
import socket
import subprocess
import tempfile
import threading
import time
from pathlib import Path

import run


def generate(folder):
    subprocess.run(['ffmpeg','-v','error','-nostdin','-f','lavfi','-i',
                    'testsrc2=size=640x360:rate=30','-f','lavfi','-i','sine=frequency=330',
                    '-t','30','-af','volume=0.04','-c:a','aac','-c:v','libx264',
                    '-preset','veryfast','-g','60','-sc_threshold','0',
                    '-movflags','+faststart','clip.mp4'], cwd=folder,check=True)
    subprocess.run(['ffmpeg','-v','error','-nostdin','-i','clip.mp4','-c','copy',
                    '-f','hls','-hls_playlist_type','vod','-hls_time','2','clip.m3u8'],
                   cwd=folder,check=True)


def exercise(tv, url):
    sid = secrets.token_hex(16)
    conn = http.client.HTTPConnection(tv,7001,timeout=10)

    def request(path, body=b'', expected=200, session=sid, client=conn):
        method = 'GET' if path in ('/scrub','/playback-info') else 'POST'
        mime = 'text/parameters' if isinstance(body,str) else 'application/x-apple-binary-plist'
        client.request(method,path,body,{'X-Apple-Session-ID':session,'Content-Type':mime})
        res = client.getresponse()
        data = res.read()
        assert res.status == expected, (path,res.status,expected)
        return data

    def wait(label, check):
        deadline = time.monotonic()+12
        while True:
            info = plistlib.loads(request('/playback-info'))
            if check(info):
                print(label,round(info['position'],2),info['rate'])
                return info['position']
            if time.monotonic()>deadline:
                raise AssertionError((label,info))
            time.sleep(.3)

    try:
        if url.endswith('mp4'):
            request('/play',f'Content-Location: {url}\r\nStart-Position: 0.2\r\n')
        else:
            request('/play',plistlib.dumps({'Content-Location':url,'Start-Position-Seconds':6.0},
                                            fmt=plistlib.FMT_BINARY))
        wait('started',lambda v:v['readyToPlay'] and 5.5<=v['position']<10 and
             abs(v['duration']-30)<1 and v['rate']==1)
        request('/stop',session='other',expected=404)
        request('/scrub?position=nan',expected=400)
        request('/rate?value=2',expected=400)
        other = http.client.HTTPConnection(tv,7001,timeout=5)
        try:
            request('/rate?value=0',client=other)
        finally:
            other.close()
        pos = wait('paused',lambda v:v['rate']==0)
        time.sleep(1.3)
        scrub = dict(line.split(': ') for line in request('/scrub').decode().splitlines())
        assert abs(float(scrub['position'])-pos)<.2 and abs(float(scrub['duration'])-30)<1, (pos,scrub)
        assert plistlib.loads(request('/playback-info'))['rate']==0
        for target in (20,4):
            request('/scrub?position='+str(target))
            wait('seek',lambda v:abs(v['position']-target)<1 and v['rate']==0)
        request('/rate?value=1')
        wait('resumed',lambda v:v['rate']==1 and v['position']>5)
    finally:
        try:
            request('/stop')
            request('/playback-info',expected=404)
        finally:
            conn.close()


def https_probe(tv):
    """Opt-in internet check, independent of the LAN media server."""
    if run.ssh(tv, 'netstat -nt | grep ":700[01] .*ESTABLISHED" || true'):
        raise RuntimeError('Receiver in use')
    url = ('https://interactive-examples.mdn.mozilla.net/media/cc0-videos/flower.mp4'
           '?probe='+secrets.token_hex(6))
    headers = {'Content-Type':'application/x-apple-binary-plist',
               'X-Apple-Session-ID':secrets.token_hex(16)}
    with contextlib.closing(http.client.HTTPConnection(tv,7001,timeout=8)) as conn:
        conn.request('POST','/play',run.play_body(url),headers)
        response = conn.getresponse()
        response.read()
        if response.status != 200:
            raise RuntimeError(f'HTTPS handoff returned {response.status}')
        try:
            for _ in range(18):
                time.sleep(1)
                log = run.run_player_log(tv)
                events = run.events(log,url)
                if any(e in events for e in ('ended','error','interrupted')):
                    break
            assert 'playing' in events and 'ended' in events[events.index('playing')+1:], events
            samples = [json.loads(s) for s in re.findall(r'ms: decoder (\{.*\})',log.rsplit(url,1)[-1])]
            assert any((s['width'],s['height']) == (960,540) and s['ms'] > 4000 for s in samples), samples
            print('PASS HTTPS MP4',events)
        finally:
            conn.request('POST','/stop',b'',headers)
            conn.getresponse().read()


def main(tv):
    with socket.create_connection((tv,7001),timeout=5) as sock:
        host = sock.getsockname()[0]
    with tempfile.TemporaryDirectory() as tmp, http.server.ThreadingHTTPServer((host,0),run.Media) as server:
        folder = Path(tmp)
        generate(folder)
        prefix = '/'+secrets.token_hex(12)+'/'
        server.tv, server.fetches = tv, []
        server.files = {prefix+f.name:f for f in folder.iterdir()}
        threading.Thread(target=server.serve_forever,daemon=True).start()
        try:
            for name in ('clip.mp4','clip.m3u8'):
                exercise(tv,f'http://{host}:{server.server_port}{prefix}{name}')
                print('PASS',name)
        finally:
            server.shutdown()


if __name__=='__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tv',type=ipaddress.IPv4Address)
    parser.add_argument('--https',action='store_true',help='Only play the public MDN flower clip via HTTPS')
    args = parser.parse_args()
    if args.https:
        https_probe(str(args.tv))
    else:
        main(str(args.tv))
