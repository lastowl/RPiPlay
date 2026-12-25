"""Loopback checks for the webOS continuous transport stream helper."""
import contextlib
import http.server
import json
from pathlib import Path
import secrets
import subprocess
import tempfile
import threading
import unittest
from urllib.error import HTTPError
from urllib.request import Request, urlopen

import run


class TransportStream(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        root = Path(folder.name)
        self.playlist = root/'index.m3u8'
        for codec in ('libx265', 'libx264'):
            subprocess.run(['ffmpeg', '-v', 'error', '-f', 'lavfi', '-i',
                            'testsrc2=size=160x90:rate=24', '-t', '1', '-c:v', codec,
                            '-x265-params', 'log-level=error', '-f', 'mpegts', codec+'.ts'],
                           cwd=root, check=True)
        self.data = (root/'libx265.ts').read_bytes()
        self.server = http.server.ThreadingHTTPServer(('127.0.0.1',0), run.Media)
        self.addCleanup(self.server.server_close)
        self.server.tv = '127.0.0.1'
        self.server.fetches = []
        self.server.files = {'/'+p.name:p for p in root.iterdir()}
        self.server.files['/index.m3u8'] = self.playlist
        threading.Thread(target=self.server.serve_forever,daemon=True).start()
        self.addCleanup(self.server.shutdown)

    @contextlib.contextmanager
    def helper(self, entries, finite=True):
        self.playlist.write_text('#EXTM3U\n#EXT-X-TARGETDURATION:1\n'+entries+
                                 ('#EXT-X-ENDLIST\n' if finite else ''))
        token = secrets.token_hex(16)
        script = Path(__file__).resolve().parents[2]/'webos-build/hls-ts.js'
        with subprocess.Popen(['node',script,'127.0.0.1'], stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, text=True) as proc:
            try:
                print(token, f'http://127.0.0.1:{self.server.server_port}/index.m3u8',
                      file=proc.stdin, flush=True)
                port = int(proc.stdout.readline())
                base = f'http://127.0.0.1:{port}/{token}/'
                with urlopen(base+'plan',timeout=6) as resp:
                    plan = json.load(resp)
                    use_ts = plan['ts']
                    self.assertEqual(plan['duration'],2.25 if use_ts else 0)
                yield base+'video.ts' if use_ts else None
            finally:
                proc.stdin.close()
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    raise
                self.assertEqual(proc.returncode,0)

    def test_ranges(self):
        n = len(self.data)
        with self.helper('#EXTINF:1,\nlibx265.ts?part=1\n#EXTINF:1.25,\nlibx265.ts?part=2\n') as url:
            self.assertIsNotNone(url)
            with urlopen(Request(url,method='HEAD'),timeout=3) as r:
                self.assertEqual(int(r.headers['Content-Length']),2*n)
            with urlopen(url,timeout=3) as r:
                self.assertEqual(r.read(),self.data*2)
            with urlopen(Request(url,headers={'Range':f'bytes={n-7}-{n+8}'}),timeout=3) as r:
                self.assertEqual(r.status,206)
                self.assertEqual(r.headers['Content-Range'],f'bytes {n-7}-{n+8}/{2*n}')
                self.assertEqual(r.read(),self.data[-7:]+self.data[:9])
            with self.assertRaises(HTTPError) as exc:
                urlopen(Request(url,headers={'Range':f'bytes={2*n}-'}),timeout=3)
            self.assertEqual(exc.exception.code,416)
            exc.exception.close()

    def test_native(self):
        clip = '#EXTINF:1,\nlibx265.ts\n'
        for entries,finite in [(clip,False), (clip.replace('265','264'),True),
                               ('#EXT-X-DISCONTINUITY\n'+clip,True),
                               ('#EXT-X-KEY:METHOD=AES-128,URI="key"\n'+clip,True),
                               (clip+'http://127.0.0.1:1/other.ts\n',True),
                               (clip+'//example.invalid/other.ts\n',True)]:
            self.server.fetches.clear()
            with self.subTest(entries=entries), self.helper(entries,finite) as url:
                self.assertIsNone(url)
                self.assertNotIn('libx265.ts',self.server.fetches)
