"""Guess codes and passwords against the receiver's own server on loopback."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import hashlib
import os
import plistlib
import re
import secrets
import shlex
import socket
import subprocess as sp
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
OPEN, PIN, PIN_ALWAYS, PASSWORD = 0, 1, 2, 3
SECRET = 'fixture-password'


def raw(n):
    return n.to_bytes((n.bit_length() + 7) // 8, 'big')


def integer(b):
    return int.from_bytes(b, 'big')


def digest(name, *parts):
    return hashlib.new(name, b''.join(parts)).digest()


def srp(name, n, g, user, code, salt, pub, minimal, session_key):
    """A sender's half of SRP-6a: its public key and proof."""
    size = (n.bit_length() + 7) // 8
    pad = lambda v: v.to_bytes(size, 'big')
    trim = (lambda b: b.lstrip(b'\0')) if minimal else bytes
    a, b = secrets.randbits(256), integer(pub)
    big_a = pow(g, a, n)
    k, u = integer(digest(name, pad(n), pad(g))), integer(digest(name, pad(big_a), pad(b)))
    x = integer(digest(name, salt.lstrip(b'\0'), trim(digest(name, user + b':' + code.encode()))))
    key = trim(session_key(raw(pow((b - k * pow(g, x, n)) % n, a + u * x, n))))
    mix = bytes(i ^ j for i, j in zip(digest(name, raw(n)), digest(name, raw(g))))
    proof = digest(name, trim(mix), trim(digest(name, user)), salt.lstrip(b'\0'), raw(big_a), raw(b), key)
    return raw(big_a), proof


def group(path, marker):
    """The first group constant after marker, so the primes are not repeated here."""
    text = (ROOT / path).read_text().split(marker, 1)[1]
    return int(''.join(re.findall(r'"([0-9A-Fa-f]+)"', text.split(';', 1)[0].split('"5"')[0].split('"2"')[0])), 16)


def tlv(*items):
    out = b''
    for kind, value in items:
        for i in range(0, len(value), 255):
            out += bytes((kind, len(value[i:i + 255]))) + value[i:i + 255]
    return out


def untlv(data):
    out = {}
    while data:
        out[data[0]] = out.get(data[0], b'') + data[2:2 + data[1]]
        data = data[2 + data[1]:]
    return out


class Sender:
    """One RTSP connection."""
    def __init__(self, port):
        self.s = socket.create_connection(('127.0.0.1', port), 5)
        self.f = self.s.makefile('rb')

    def close(self):
        self.f.close()
        self.s.close()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def ask(self, method, path, body=b'', **headers):
        lines = [f'{method} {path} RTSP/1.0', 'CSeq: 1', f'Content-Length: {len(body)}']
        lines += [f'{k.replace("_", "-")}: {v}' for k, v in headers.items()]
        self.s.sendall('\r\n'.join(lines).encode() + b'\r\n\r\n' + body)
        status = int(self.f.readline().split()[1])
        got = {}
        while (line := self.f.readline().strip()):
            k, v = line.decode().split(': ', 1)
            got[k] = v
        return status, got, self.f.read(int(got.get('Content-Length', 0)))

    def pair_pin(self, body):
        return self.ask('POST', '/pair-setup-pin', plistlib.dumps(body, fmt=plistlib.FMT_BINARY),
                        Content_Type='application/x-apple-binary-plist')

    def older(self, code):
        """/pair-setup-pin steps 1 and 2."""
        status, _, body = self.pair_pin({'method': 'pin', 'user': 'fixture'})
        assert status == 200, status
        m = plistlib.loads(body)
        two = lambda s: digest('sha1', s, bytes(4)) + digest('sha1', s, b'\0\0\0\1')
        pk, proof = srp('sha1', N2048, 2, b'fixture', code, m['salt'], m['pk'], False, two)
        return self.pair_pin({'pk': pk, 'proof': proof})

    def tlv(self, *items, path='/pair-setup'):
        return self.ask('POST', path, tlv(*items), Content_Type='application/pairing+tlv8')

    def homekit(self, code, *flags):
        """/pair-setup M1 and M3."""
        status, _, body = self.tlv((6, b'\1'), (0, b'\0'), *flags)
        assert status == 200, status
        m = untlv(body)
        pk, proof = srp('sha512', N3072, 5, b'Pair-Setup', code, m[2], m[3], True, lambda s: digest('sha512', s))
        return self.tlv((6, b'\3'), (3, pk), (4, proof))

    def digest(self, password, nonce=None):
        if not nonce:
            status, headers, _ = self.ask('SETUP', 'rtsp://x/1')
            assert status == 401, status
            nonce = re.search('nonce="(.*?)"', headers['WWW-Authenticate'])[1]
        md5 = lambda *p: hashlib.md5(':'.join(p).encode()).hexdigest()
        answer = md5(md5('AirPlay', 'raop', password), nonce, md5('GET_PARAMETER', 'rtsp://x/1'))
        return self.ask('GET_PARAMETER', 'rtsp://x/1', Authorization=(
            f'Digest username="AirPlay", realm="raop", nonce="{nonce}", uri="rtsp://x/1", response="{answer}"'))


class GuessLimit(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        global N2048, N3072
        N2048 = group('lib/srp.c', '/* 2048 */')
        N3072 = group('lib/hap_pairing.c', 'N3072_HEX =')
        cls.tmp = tempfile.TemporaryDirectory()
        flags = shlex.split(sp.check_output(
            ['pkg-config', '--cflags', '--libs', 'openssl', 'libplist-2.0'], text=True))
        if sys.platform == 'darwin':
            flags += ['-D_DARWIN_C_SOURCE', '-DSOL_TCP=IPPROTO_TCP', '-DTCP_KEEPIDLE=TCP_KEEPALIVE']
        else:
            flags += ['-D_GNU_SOURCE', '-ldns_sd', '-lm']
        sources = [s for d in ('lib', 'lib/llhttp', 'lib/playfair')
                   for s in sorted((ROOT / d).glob('*.c')) if s.name != 'raop.c']
        cls.exe = Path(cls.tmp.name) / 'guess'
        sp.run(['cc', '-std=gnu11', '-Ilib', '-Ilib/llhttp', '-Ilib/playfair', '-pthread',
                '-Wno-deprecated-declarations', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                'tests/airplay/guess_limit.c', *sources, *flags, '-o', cls.exe], cwd=ROOT, check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def start(self, access, password=''):
        self.doCleanups()               # an earlier server in the same test
        env = dict(os.environ, RPIPLAY_HAP_PAIRS=str(Path(self.tmp.name) / 'pairs'))
        self.log = tempfile.TemporaryFile('w+')
        self.server = sp.Popen([self.exe, str(access), password], stdin=sp.PIPE, stdout=sp.PIPE, stderr=self.log,
                               cwd=self.tmp.name, env=env, text=True, bufsize=1)
        self.addCleanup(self.stop)
        self.out, self.codes = [], []
        self.port = int(self.line('port'))

    def line(self, word):
        """The value of the next output line of this kind; codes are kept."""
        while text := self.server.stdout.readline():
            self.out.append(text)
            kind, _, value = text.strip().partition(' ')
            if kind == 'code' and value != '-':
                self.codes.append(value)
            if kind == word:
                return value
        self.fail('the receiver stopped: ' + ''.join(self.out[-5:]))

    def stop(self):
        self.server.stdin.close()
        self.out += self.server.stdout.readlines()
        self.server.stdout.close()
        code = self.server.wait(10)
        self.log.seek(0)
        logged = ''.join(l for l in self.out if not l.startswith('code ')) + self.log.read()
        self.log.close()
        self.assertEqual(code, 0, logged[-3000:])
        self.assertIn('clean', logged)
        self.assertNotIn(SECRET, logged)
        for shown in self.codes:
            self.assertNotRegex(logged, rf'(?i)(code|pin|password)\W+{shown}\b')

    def later(self, seconds):
        self.server.stdin.write(f'{seconds}\n')
        self.line('moved')

    def once(self, how, *args):
        """One try on a connection of its own."""
        with Sender(self.port) as s:
            return getattr(s, how)(*args)

    def new_code(self):
        self.assertEqual(self.once('ask', 'POST', '/pair-pin-start')[0], 200)
        self.line('code')
        return self.codes[-1]

    def refused(self, how, reply, low, high):
        status, headers, body = reply
        if how == 'homekit':
            self.assertEqual((status, headers['Content-Type']), (200, 'application/pairing+tlv8'))
            m = untlv(body)
            self.assertEqual((m[6], m[7], set(m)), (b'\4', b'\3', {6, 7, 8}))
            wait = int.from_bytes(m[8], 'little')
        else:
            self.assertEqual((status, body), (503, b''))
            self.assertNotIn('WWW-Authenticate', headers)
            wait = int(headers['Retry-After'])
        self.assertTrue(low <= wait <= high, wait)

    def check_route(self, how, secret):
        """`secret()` gives the right code now; every try uses a new connection."""
        wrong = 401 if how == 'digest' else 470
        def bad():
            return self.once(how, 'wrong-guess')
        for _ in range(3):
            self.assertEqual(bad()[0], wrong)
        delays = (5, 10, 20, 40, 80, 160, 300, 300)
        for i, delay in enumerate(delays):
            if i:
                self.assertEqual(bad()[0], wrong)
            self.refused(how, bad(), delay - 2, delay)
            self.refused(how, self.once(how, secret()), delay - 2, delay)
            self.later(delay)
        self.assertEqual(self.once(how, secret())[0], 200)
        for _ in range(3):
            self.assertEqual(bad()[0], wrong)
        self.refused(how, bad(), 3, 5)

    def test_policy(self):
        sp.run([self.exe, 'policy'], check=True, timeout=20)

    def test_password(self):
        for how in ('digest', 'older', 'homekit'):
            with self.subTest(how):
                self.start(PASSWORD, SECRET)
                self.check_route(how, lambda: SECRET)

    def test_codes(self):
        for access in (PIN, PIN_ALWAYS):
            for how in ('older', 'homekit'):
                with self.subTest(access=access, how=how):
                    self.start(access)
                    self.new_code()
                    # a new code on screen does not end the back-off
                    self.check_route(how, self.new_code)

    def test_third_wrong_code_shows_a_new_one(self):
        for how in ('older', 'homekit'):
            self.start(PIN)
            old = self.new_code()
            for _ in range(3):
                self.assertEqual(self.once(how, 'wrong-guess')[0], 470)
            self.line('code')
            self.assertEqual(len(self.codes), 2, old)

    def test_routes_share_the_back_off(self):
        self.start(PASSWORD, SECRET)
        self.assertEqual([self.once(how, 'wrong-guess')[0] for how in ('digest', 'older', 'homekit')], [401, 470, 470])
        for how in ('digest', 'older', 'homekit'):
            self.refused(how, self.once(how, SECRET), 3, 5)

    def test_parallel_guesses(self):
        self.start(PASSWORD, SECRET)
        with ThreadPoolExecutor(12) as pool:
            got = [r[0] for r in pool.map(lambda _: self.once('older', 'wrong-guess'), range(12))]
        self.assertEqual((got.count(470), got.count(503)), (3, 9))

    def test_a_refused_answer_is_good_after_the_wait(self):
        self.start(PASSWORD, SECRET)
        for _ in range(3):
            self.once('digest', 'wrong-guess')
        with Sender(self.port) as s:
            nonce = re.search('nonce="(.*?)"', s.ask('SETUP', 'rtsp://x/1')[1]['WWW-Authenticate'])[1]
            self.refused('digest', s.digest(SECRET, nonce), 3, 5)
            self.later(5)
            self.assertEqual(s.digest(SECRET, nonce)[0], 200)

    def test_an_old_nonce_is_not_a_guess(self):
        self.start(PASSWORD, SECRET)
        for _ in range(6):
            self.assertEqual(self.once('digest', SECRET, '0' * 32)[0], 401)
        self.assertEqual(self.once('digest', SECRET)[0], 200)

    def test_others_are_not_held_up(self):
        """Signed-in connections and pair-verify go on during a back-off."""
        self.start(PASSWORD, SECRET)
        with Sender(self.port) as signed_in:
            self.assertEqual(signed_in.digest(SECRET)[0], 200)
            for _ in range(3):
                self.once('older', 'wrong-guess')
            self.refused('older', self.once('older', SECRET), 3, 5)
            self.assertEqual(signed_in.ask('GET_PARAMETER', 'rtsp://x/1')[0], 200)
            for _ in range(4):
                with Sender(self.port) as s:
                    status, _, body = s.tlv((6, b'\1'), (3, secrets.token_bytes(32)), path='/pair-verify')
                    self.assertEqual((status, untlv(body)[6]), (200, b'\2'))

    def test_the_proof_cannot_be_skipped(self):
        sp.run([self.exe, 'skip'], check=True, timeout=20, cwd=self.tmp.name)

    def test_proof_without_a_first_step(self):
        self.start(PASSWORD, SECRET)
        self.assertEqual(self.once('pair_pin', {'pk': b'\2', 'proof': bytes(20)})[0], 470)
        self.assertEqual(self.once('pair_pin', {'epk': bytes(32), 'authTag': bytes(16)})[0], 470)
        with Sender(self.port) as s:
            self.assertEqual(s.pair_pin({'method': 'pin', 'user': 'fixture'})[0], 200)
            self.assertEqual(s.pair_pin({'pk': b'\0', 'proof': bytes(20)})[0], 470)

    def test_homekit_client_key_out_of_range(self):
        """0 and N make the shared secret 0 whatever the password is."""
        sha = lambda *p: digest('sha512', *p)
        for key in (b'\0', raw(N3072), b'\xff' * 512):
            with self.subTest(len(key)):
                self.start(PASSWORD, SECRET)
                with Sender(self.port) as s:
                    m = untlv(s.tlv((6, b'\1'), (0, b'\0'))[2])
                    mix = bytes(i ^ j for i, j in zip(sha(raw(N3072)), sha(b'\5')))
                    proof = sha(mix.lstrip(b'\0'), sha(b'Pair-Setup').lstrip(b'\0'), m[2],
                                raw(integer(key)), m[3], sha(b'').lstrip(b'\0'))
                    self.assertEqual(s.tlv((6, b'\3'), (3, key), (4, proof))[0], 470)

    def test_code_step_in_password_mode(self):
        self.start(PASSWORD, SECRET)
        self.assertEqual(self.once('ask', 'POST', '/pair-pin-start')[0], 200)
        self.later(0)
        self.assertEqual(self.codes, [])          # nothing shown
        self.assertEqual(self.once('homekit', 'wrong-guess')[0], 470)
        self.assertEqual(self.once('homekit', SECRET)[0], 200)
        # iOS pairs for one session with the typed password, never with 3939
        transient = (19, b'\x10')
        self.assertEqual(self.once('homekit', '3939', transient)[0], 470)
        status, _, body = self.once('homekit', SECRET, transient)
        self.assertEqual((status, untlv(body)[6]), (200, b'\4'))
        for access in (PIN, PIN_ALWAYS):          # the public code opens neither
            self.start(access)
            self.once('ask', 'POST', '/pair-pin-start')
            self.later(0)
            with Sender(self.port) as s:
                self.assertEqual(s.tlv((6, b'\1'), (0, b'\0'), transient)[0], 470)
        self.start(OPEN)
        self.assertEqual(self.once('ask', 'POST', '/pair-pin-start')[0], 404)

    def test_open_access(self):
        self.start(OPEN)
        transient = (19, b'\x10')
        for _ in range(12):
            self.assertEqual(self.once('homekit', 'wrong-guess', transient)[0], 470)
        status, _, body = self.once('homekit', '3939', transient)
        self.assertEqual((status, untlv(body)[6]), (200, b'\4'))
        self.assertEqual(self.once('ask', 'GET_PARAMETER', 'rtsp://x/1')[0], 200)


if __name__ == '__main__':
    unittest.main()
