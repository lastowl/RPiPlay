"""Exercise the ALAC URL helper and FFmpeg using a local range origin."""
import contextlib
import hashlib
import http.server
import json
from pathlib import Path
import random
import secrets
import select
import shutil
import socket
import struct
import subprocess
import tempfile
import threading
import unittest
from urllib.error import HTTPError
from urllib.request import Request, urlopen

import run


class Origin(run.Media):
    def do_GET(self):
        self.server.ranges.append(self.headers.get('Range'))
        if self.server.hold:
            # Keep FFmpeg waiting for its first bytes until the player closes.
            self.server.waiting.set()
            self.connection.settimeout(5)
            try:
                if not self.connection.recv(1):
                    self.server.closed.set()
            except ConnectionResetError:
                self.server.closed.set()
            except socket.timeout:
                pass
            return
        super().do_GET()


class AlacURL(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        (self.root / 'ffmpeg').symlink_to(shutil.which('ffmpeg'))
        self.media = self.root / 'clip.mp4'  # run.Media MIME table
        self.origin = server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Origin)
        self.addCleanup(server.server_close)
        server.files = {'/track.m4a': self.media}
        server.tv, server.fetches, server.ranges = '127.0.0.1', [], []
        server.waiting, server.closed = threading.Event(), threading.Event()
        server.hold = False
        threading.Thread(target=server.serve_forever, args=(.05,), daemon=True).start()
        self.addCleanup(server.shutdown)

    @contextlib.contextmanager
    def player(self, bits=16, rate=44100, tail=False, codec='alac'):
        frames = 3 * rate + 137
        stride = bits // 4
        pcm = random.Random(1337).randbytes(frames * stride)
        args = ['ffmpeg', '-nostdin', '-v', 'error', '-y', '-f', f's{bits}le',
                '-ar', str(rate), '-ac', '2', '-i', '-', '-c:a', codec]
        if not tail:
            args += ['-movflags', '+faststart']
        subprocess.run(args + ['-f', 'ipod', self.media], input=pcm, check=True, timeout=10)
        source = self.media.read_bytes()
        start, index = source.index(b'mdat') + 4, source.index(b'moov') - 4
        self.assertEqual(start < index, tail)
        header = struct.pack('<4sI8sIHHIIHH4sI', b'RIFF', 36 + len(pcm), b'WAVEfmt ',
                             16, 1, 2, rate, rate * stride, stride, bits, b'data', len(pcm))
        token = secrets.token_hex(16)
        script = Path(__file__).resolve().parents[2] / 'webos-build/hls-ts.js'
        self.origin.ranges.clear()
        with subprocess.Popen(['node', script, '127.0.0.1'], cwd=self.root,
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as proc:
            try:
                print(token, f'http://127.0.0.1:{self.origin.server_port}/track.m4a',
                      file=proc.stdin, flush=True)
                self.assertTrue(select.select([proc.stdout], [], [], 4)[0])
                base = f'http://127.0.0.1:{int(proc.stdout.readline())}/{token}/'
                with urlopen(base + 'plan', timeout=6) as resp:
                    plan = json.load(resp)
                if codec == 'alac':
                    self.assertTrue(plan.get('wav'), plan)
                    self.assertEqual((plan['rate'], plan['bits']), (rate, bits))
                    self.assertAlmostEqual(plan['duration'], frames / rate)
                    if tail:
                        for request in self.origin.ranges:
                            lo, hi = run.byte_range(request, len(source))
                            self.assertTrue(hi <= start or lo >= index, request)
                else:
                    self.assertFalse(plan.get('wav'))
                    self.assertFalse(plan.get('ts'))
                yield base + 'audio.wav', header + pcm
            finally:
                proc.stdin.close()
                try:
                    proc.wait(timeout=4)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    raise
                self.assertEqual(proc.returncode, 0)

    def test_identity_and_ranges(self):
        for bits, rate, tail in [(16, 44100, False), (24, 48000, True),
                                 (24, 44100, False), (16, 48000, True)]:
            with self.subTest(bits=bits, rate=rate), self.player(bits, rate, tail) as (url, wav):
                length = len(wav)
                with urlopen(Request(url, method='HEAD'), timeout=4) as r:
                    self.assertEqual(int(r.headers['Content-Length']), length)
                    self.assertEqual(r.headers['Accept-Ranges'], 'bytes')
                    self.assertEqual(r.read(), b'')
                with urlopen(url, timeout=8) as r:
                    self.assertEqual(r.status, 200)
                    self.assertEqual(hashlib.sha256(r.read()).digest(), hashlib.sha256(wav).digest())
                for spec, expected in [('0-43', wav[:44]), ('41-61', wav[41:62]),
                                       ('45-45', wav[45:46]), ('279799-280432', wav[279799:280433]),
                                       ('-137', wav[-137:]), (f'{length-17}-', wav[-17:])]:
                    with self.subTest(spec=spec), urlopen(Request(url, headers={
                            'Range': 'bytes=' + spec}), timeout=8) as r:
                        self.assertEqual(r.status, 206)
                        lo = length - 137 if spec == '-137' else int(spec.split('-')[0])
                        self.assertEqual(r.headers['Content-Range'],
                                         f'bytes {lo}-{lo+len(expected)-1}/{length}')
                        self.assertEqual(r.read(), expected)

    def test_invalid_ranges(self):
        with self.player() as (url, wav):
            for spec in ('bytes=9-1', 'bytes=-', 'bytes=-0', 'bytes=1-2,4-5',
                         'items=1-2', f'bytes={len(wav)}-'):
                with self.subTest(spec=spec), self.assertRaises(HTTPError) as err:
                    urlopen(Request(url, headers={'Range': spec}), timeout=4)
                with err.exception as r:
                    self.assertEqual(r.code, 416)
                    self.assertEqual(r.headers['Content-Range'], f'bytes */{len(wav)}')

    def test_aac_native(self):
        with self.player(codec='aac') as (url, _):
            with self.assertRaises(HTTPError) as err:
                urlopen(url, timeout=4)
            with err.exception as r:
                self.assertEqual(r.code, 404)

    def test_cancel_then_reopen(self):
        with self.player() as (url, wav):
            self.origin.hold = True
            with urlopen(url, timeout=5) as response:
                self.assertEqual(response.read(44), wav[:44])
                self.assertTrue(self.origin.waiting.wait(3))
            self.assertTrue(self.origin.closed.wait(3), 'decoder kept the origin open')
            self.origin.hold = False
            with urlopen(url, timeout=8) as response:
                self.assertEqual(hashlib.sha256(response.read()).digest(), hashlib.sha256(wav).digest())


if __name__ == '__main__':
    unittest.main()
