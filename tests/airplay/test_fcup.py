"""Exercise the sender relay's framed byte protocol independently of AirPlay."""
import concurrent.futures
import http.client
from pathlib import Path
import select
import subprocess
import unittest
import urllib.parse

HELPER = Path(__file__).resolve().parents[2]/'webos-build/fcup.js'
BASE = 'http://127.0.0.1:54321/movie/'


class Relay(unittest.TestCase):
    def setUp(self):
        self.proc = subprocess.Popen(['node', str(HELPER)], stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, bufsize=0)
        self.addCleanup(self.close)

    def close(self):
        self.proc.stdin.close()
        try:
            self.proc.wait(timeout=2)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
            self.fail('Relay failed to shut down')
        finally:
            self.proc.stdout.close()

    def line(self):
        self.assertTrue(select.select([self.proc.stdout], [], [], 3)[0])
        return self.proc.stdout.readline().decode().strip()

    def send(self, content, root=False, base=BASE):
        suffix = ' '+base+'master.m3u8' if root else ''
        self.proc.stdin.write(f'{len(content)}{suffix}\n'.encode())
        self.proc.stdin.write(content)

    def fetch(self, path):
        client = http.client.HTTPConnection(self.url.hostname, self.url.port, timeout=4)
        try:
            client.request('GET', urllib.parse.urljoin(self.url.path, path))
            response = client.getresponse()
            return response.status, response.read()
        finally:
            client.close()

    def test_nested_playlist_and_segment(self):
        self.send(b'#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=400000\nvideo/index.m3u8\n', True)
        self.url = urllib.parse.urlsplit(self.line())
        self.assertEqual(self.url.hostname, '127.0.0.1')
        self.assertEqual(self.fetch('/0.m3u8')[0], 404)
        self.assertTrue(self.fetch('0.m3u8')[1].endswith(b'1.m3u8\n'))
        with concurrent.futures.ThreadPoolExecutor(1) as worker:
            child = worker.submit(self.fetch, '1.m3u8')
            self.assertEqual(self.line(), BASE+'video/index.m3u8')
            self.send(b'#EXTM3U\n#EXTINF:6,\n../clip.ts?q=1\n')
            self.assertEqual(child.result(), (200,b'#EXTM3U\n#EXTINF:6,\n2.ts\n'))
            for data in (b'\x00\n\xffpayload', b''):
                segment = worker.submit(self.fetch, '2.ts')
                self.assertEqual(self.line(), BASE+'clip.ts?q=1')
                self.send(data)
                self.assertEqual(segment.result(), (200 if data else 502, data))

    def test_mlhls_subtitle_track(self):
        base = 'mlhls://127.0.0.1:54321/movie/'
        self.send(b'#EXTM3U\r\n#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID="cc",URI="en/sub.m3u8"\r\n'
                  b'#EXT-X-STREAM-INF:BANDWIDTH=900000,SUBTITLES="cc"\r\nvideo.m3u8\r\n',
                  True,base)
        self.url = urllib.parse.urlsplit(self.line())
        self.assertEqual(self.url.hostname,'127.0.0.1')
        code, master = self.fetch('0.m3u8')
        self.assertEqual(code,200)
        self.assertIn(b'URI="1.m3u8"',master)
        self.assertTrue(master.endswith(b'2.m3u8\n'))
        with concurrent.futures.ThreadPoolExecutor(1) as worker:
            child = worker.submit(self.fetch, '1.m3u8')
            self.assertEqual(self.line(),base+'en/sub.m3u8')
            self.send(b'#EXTM3U\n#EXTINF:2,\ncaption.vtt?v=3\n')
            self.assertEqual(child.result(),(200,b'#EXTM3U\n#EXTINF:2,\n3.vtt\n'))
            text = worker.submit(self.fetch, '3.vtt')
            self.assertEqual(self.line(),base+'en/caption.vtt?v=3')
            caption = b'WEBVTT\n\n00:00.000 --> 00:01.000\nTest\n'
            self.send(caption)
            self.assertEqual(text.result(),(200,caption))

    def test_cross_origin(self):
        self.send(b'#EXTM3U\nhttp://localhost:54322/video.ts\n', True)
        self.assertEqual(self.proc.wait(timeout=3), 1)

    def test_key(self):
        self.send(b'#EXTM3U\n#EXT-X-KEY:METHOD=AES-128,URI="test"\n', True)
        self.assertEqual(self.proc.wait(timeout=3), 1)
