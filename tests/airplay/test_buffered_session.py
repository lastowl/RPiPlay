"""Send independently encrypted AAC packets through the local TCP session.

RPIPLAY_BUFFERED_STRESS=1 python3 -B -m unittest test_buffered_session
runs 4,096 seeks across 64 sessions under ASan and UBSan on the host.
"""
import os
from pathlib import Path
import shlex
import subprocess as sp
import tempfile
import unittest

from test_buffered_audio import ROOT, WRAP
from test_buffered_decode import fixture


def reliability_case(clear, sessions=4, seeks=16):
    """Reproduce repeated iPhone seeks with encrypted 38-byte boundaries."""
    frames = []
    while clear:
        size = 2 + int.from_bytes(clear[:2], 'big')
        frames.append(clear[:size])
        clear = clear[size:]
    data, expected = bytearray(), bytearray()
    for i in range(sessions*seeks):
        target = frames[(i+1) % len(frames)]
        boundaries = 1 + (i % seeks) % 2
        data.extend(frames[i % len(frames)] + b'\0\0' * boundaries + target)
        expected.extend(target)
    wire = sp.check_output(['node', '-e', WRAP], input=data)
    return 'reliability', bytes([sessions, seeks]) + wire, bytes(expected)


def cases(folder, *, stress=False):
    clear, _ = fixture(folder, 44100)
    wire = sp.check_output(['node', '-e', WRAP], input=clear)
    offset = 0
    for _ in range(2):
        offset += 2 + int.from_bytes(clear[offset:offset+2], 'big')
    yield 'normal', wire, clear
    yield 'flush', wire, clear[offset:]
    boundary = offset + 2 * (38 - 2)
    marker = b'\x00\x0e\x80' + bytes(11)
    yield 'flush', wire[:boundary] + marker + wire[boundary:], clear[offset:]
    yield reliability_case(clear, 64, 64) if stress else reliability_case(clear)
    yield 'short', wire[:-1], b''
    yield 'bad', wire[:-1] + bytes([wire[-1] ^ 1]), b''


class BufferedSession(unittest.TestCase):
    def test_loopback(self):
        with tempfile.TemporaryDirectory() as temp:
            folder = Path(temp)
            exe = folder/'session'
            flags = shlex.split(sp.check_output(['pkg-config','--cflags','--libs',
                                                'libplist-2.0','openssl'],text=True))
            stress = os.environ.get("RPIPLAY_BUFFERED_STRESS") == "1"
            if stress:
                flags.extend(['-g', '-O1', '-fsanitize=address,undefined',
                              '-fno-sanitize-recover=all'])
            sp.run(['cc','-std=gnu99','-Wno-deprecated-declarations','-Ilib','-pthread',
                    'tests/airplay/buffered_session.c','lib/buffered_session.c',
                    'lib/buffered_control.c','lib/audio_metadata.c','lib/buffered_audio.c',
                    'lib/crypto.c','lib/utils.c',*flags,'-o',exe],cwd=ROOT,check=True)
            for mode, wire, expected in cases(folder, stress=stress):
                with self.subTest(mode=mode):
                    got = sp.check_output([exe,mode],input=wire,timeout=90 if stress else 12)
                    self.assertEqual(len(got),len(expected))
                    self.assertTrue(got == expected, 'recovered audio differs from source')
