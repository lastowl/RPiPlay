"""Act as an AirPlay 1 slideshow sender against the receiver's own server."""
from pathlib import Path
import http.client
import plistlib
import queue
import shlex
import socket
import subprocess as sp
import sys
import tempfile
import threading
import time
import unittest

ROOT = Path(__file__).resolve().parents[2]


def jpeg(size):
    head = b'\xff\xd8\xff\xc0\x00\x11\x08\x00\x40\x00\x40\x03' + bytes(9)
    return head + bytes(size - len(head) - 2) + b'\xff\xd9'


class Slideshow(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        flags = shlex.split(sp.check_output(
            ['pkg-config', '--cflags', '--libs', 'openssl', 'libplist-2.0'], text=True))
        if sys.platform == 'darwin':
            flags += ['-D_DARWIN_C_SOURCE', '-DSOL_TCP=IPPROTO_TCP', '-DTCP_KEEPIDLE=TCP_KEEPALIVE']
        else:
            flags += ['-D_GNU_SOURCE', '-ldns_sd', '-lm']
        sources = [s for d in ('lib', 'lib/llhttp', 'lib/playfair')
                   for s in sorted((ROOT / d).glob('*.c')) if s.name != 'raop.c']
        cls.exe = Path(cls.tmp.name) / 'slideshow'
        sp.run(['cc', '-std=gnu11', '-Ilib', '-Ilib/llhttp', '-Ilib/playfair', '-pthread',
                '-Wno-deprecated-declarations', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                'tests/airplay/slideshow.c', *sources, *flags, '-o', cls.exe], cwd=ROOT, check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def setUp(self):
        self.server = sp.Popen([self.exe], stdin=sp.PIPE, stdout=sp.PIPE, cwd=self.tmp.name, text=True, bufsize=1)
        self.port = int(self.server.stdout.readline())
        self.screen = queue.Queue()
        self.reader = threading.Thread(target=lambda: [self.screen.put(l.strip()) for l in self.server.stdout])
        self.reader.start()
        self.sockets, self.events, self.asked = [], queue.Queue(), queue.Queue()
        self.pictures = {n: jpeg(1000 + n) for n in range(1, 4)}
        self.mode = None

    def tearDown(self):
        self.server.stdin.close()
        self.assertEqual(self.server.wait(10), 0)
        self.reader.join()
        for s in self.sockets:
            s.close()
        last = None
        while not self.screen.empty():
            last = self.screen.get()
        self.assertEqual(last, 'clean')
        self.server.stdout.close()

    def send(self, method, path, body=None, session='one'):
        c = http.client.HTTPConnection('127.0.0.1', self.port, timeout=5)
        c.request(method, path, body, {'X-Apple-Session-ID': session, 'Content-Type': 'text/x-apple-plist+xml'})
        r = c.getresponse()
        data = r.read()
        c.close()
        return r.status, data

    def show(self, state, seconds=1, session='one', fmt=plistlib.FMT_XML):
        body = plistlib.dumps({'settings': {'slideDuration': seconds, 'theme': 'Classic'}, 'state': state}, fmt=fmt)
        return self.send('PUT', '/slideshows/1', body, session)[0]

    def reverse(self, purpose, session='one', expect=b'101'):
        s = socket.create_connection(('127.0.0.1', self.port), 5)
        s.sendall(f'POST /reverse HTTP/1.1\r\nUpgrade: PTTH/1.0\r\nConnection: Upgrade\r\nX-Apple-Purpose: {purpose}\r\n'
                  f'Content-Length: 0\r\nX-Apple-Session-ID: {session}\r\n\r\n'.encode())
        reply = b''
        while not reply.endswith(b'\r\n\r\n'):
            part = s.recv(1)
            self.assertTrue(part, reply)
            reply += part
        self.assertEqual(reply.split()[1], expect)
        self.sockets.append(s)
        if expect == b'101':
            self.assertNotIn(b'Content-Length', reply)
            s.settimeout(None)
            threading.Thread(target=self.answer, args=(s,), daemon=True).start()
        return s

    def answer(self, s):
        """The sender's side of a reversed connection."""
        f = s.makefile('rb')
        try:
            while line := f.readline():
                headers = http.client.parse_headers(f)
                body = f.read(int(headers['Content-Length']))
                method, path, _ = line.decode().split()
                if path == '/event':
                    self.events.put(plistlib.loads(body))
                    s.sendall(b'HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n')
                    continue
                number = int(path.rsplit('/', 1)[1])
                self.asked.put(number)
                if self.mode == 'hang':
                    continue
                if self.mode == 'drop':
                    self.mode = None
                    s.shutdown(socket.SHUT_RDWR)
                    return
                if number not in self.pictures:
                    s.sendall(b'HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n')
                    continue
                data = plistlib.dumps({'data': self.pictures[number], 'info': {'id': 40 + number, 'key': str(number)}},
                                      fmt=plistlib.FMT_BINARY)
                reply = b'HTTP/1.1 200 OK\r\ncontent-length: %d\r\n\r\n' % len(data) + data
                s.sendall(reply[:90])           # split across reads
                time.sleep(.02)
                s.sendall(reply[90:])
        except OSError:
            pass

    def line(self, timeout=5):
        return self.screen.get(timeout=timeout)

    def test_whole_show(self):
        status, data = self.send('GET', '/slideshow-features')
        self.assertEqual((status, plistlib.loads(data)['themes'][0]['key']), (200, 'Classic'))
        self.reverse('event')
        for _ in range(3):
            self.reverse('slideshow')
        self.assertEqual(self.show('playing'), 200)
        self.assertEqual(self.line(), 'first 1001')
        start = time.monotonic()
        self.assertEqual([self.line(), self.line()], ['next 1002', 'next 1003'])
        self.assertAlmostEqual(time.monotonic() - start, 2, delta=.4)
        states = [self.events.get(timeout=5) for _ in range(5)]
        self.assertEqual([(e['state'], e.get('lastAssetID')) for e in states],
                         [('loading', None), ('playing', 41), ('playing', 42), ('playing', 43), ('stopped', 43)])
        self.assertEqual({e['category'] for e in states}, {'slideshow'})
        self.assertEqual(self.send('POST', '/stop')[0], 200)
        self.assertEqual(self.line(), 'stop 0')

    def test_video_events_and_tracks(self):
        self.reverse('event')
        c = http.client.HTTPConnection('127.0.0.1', self.port, timeout=5)
        self.addCleanup(c.close)

        def ask(method, path, body=None):
            c.request(method, path, body, {'X-Apple-Session-ID': 'one', 'Content-Type': 'text/parameters'})
            r = c.getresponse()
            r.read()
            return r.status

        def state(key, expect, reason=None):
            self.server.stdin.write(key)
            self.server.stdin.flush()
            time.sleep(.1)
            self.assertEqual(ask('GET', '/playback-info'), 200)
            event = self.events.get(timeout=3)
            self.assertEqual((event['category'], event['state'], event.get('reason')), ('video', expect, reason))
            self.assertEqual(ask('GET', '/playback-info'), 200)     # nothing new to tell
            with self.assertRaises(queue.Empty):
                self.events.get(timeout=.1)

        self.assertEqual(ask('POST', '/play', b'Content-Location: http://127.0.0.1/a.mp4\nStart-Position: 0\n'), 200)
        state('', 'loading')
        state('r+', 'playing')
        state('-', 'paused')
        state('+', 'playing')
        choice = {'value': [{'MediaSelectionGroupMediaType': 'soun', 'MediaSelectionOptionsName': 'French',
                             'MediaSelectionOptionsExtendedLanguageTag': 'fr'}, {'MediaSelectionGroupMediaType': 'sbtl'}]}
        path = '/setProperty?selectedMediaArray'
        self.assertEqual(ask('PUT', path, plistlib.dumps(choice, fmt=plistlib.FMT_BINARY)), 200)
        self.assertEqual(self.line(), '{"audio":{"name":"French","lang":"fr"},"sub":null}')
        for junk in (b'', b'bplist00', b'bplist00 junk', plistlib.dumps([1], fmt=plistlib.FMT_BINARY)):
            self.assertEqual(ask('PUT', path, junk), 200)
        state('e-', 'stopped', 'ended')

    def test_stopping(self):
        self.reverse('slideshow')
        self.pictures = {n: jpeg(2000) for n in range(1, 99)}
        self.assertEqual(self.show('playing', fmt=plistlib.FMT_BINARY), 200)
        self.assertEqual(self.line(), 'first 2000')
        self.assertEqual(self.show('stopped', session='two'), 200)     # not theirs to stop
        self.assertEqual(self.line(), 'next 2000')
        self.assertEqual(self.show('stopped'), 200)
        with self.assertRaises(queue.Empty):
            self.line(1.5)
        # Start again, then lose the screen to something else.
        self.reverse('slideshow')
        self.assertEqual(self.show('playing'), 200)
        self.assertEqual(self.line(), 'first 2000')
        self.server.stdin.write('\n')
        self.server.stdin.flush()
        self.assertEqual(self.line(), 'refused')
        with self.assertRaises(queue.Empty):
            self.line(1.5)

    def test_bad_senders(self):
        self.mode = 'hang'
        self.reverse('slideshow')
        self.assertEqual(self.show('playing'), 200)
        self.asked.get(timeout=5)
        start = time.monotonic()
        self.assertEqual(self.show('stopped'), 200)                    # never waits for the sender
        self.assertLess(time.monotonic() - start, 1)
        self.mode = 'drop'                                             # one of two links dies
        self.reverse('slideshow', 'three')
        self.reverse('slideshow', 'three')
        self.assertEqual(self.show('playing', session='three'), 200)
        self.assertEqual(self.line(), 'first 1001')
        self.show('stopped', session='three')
        self.pictures[1] = b'not a picture'
        self.reverse('slideshow', 'four')
        self.assertEqual(self.show('playing', session='four'), 200)
        with self.assertRaises(queue.Empty):
            self.line(1)
        for body in (b'', b'junk', plistlib.dumps({'state': 'dancing'}), plistlib.dumps([1])):
            self.assertEqual(self.send('PUT', '/slideshows/1', body)[0], 400)
        self.reverse('other', expect=b'400')
        for _ in range(12):                                            # more than we keep
            self.reverse('event', 'five')
        self.server.stdin.write('p')
        self.server.stdin.flush()
        time.sleep(.2)
        self.assertEqual(self.show('playing'), 470)
        self.reverse('slideshow', expect=b'470')
