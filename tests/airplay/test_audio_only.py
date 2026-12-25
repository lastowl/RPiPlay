"""The speaker build (RPIPLAY_AUDIO_ONLY) and the TV build, side by side.

Nothing is advertised: the mDNS sockets are refused.
"""
from pathlib import Path
import shlex
import subprocess as sp
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
CHECK = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']


class AudioOnly(unittest.TestCase):
    def build_and_run(self, *macros):
        flags = shlex.split(sp.check_output(
            ['pkg-config', '--cflags', '--libs', 'openssl', 'libplist-2.0'], text=True))
        if sys.platform == 'darwin':
            flags += ['-D_DARWIN_C_SOURCE', '-DSOL_TCP=IPPROTO_TCP', '-DTCP_KEEPIDLE=TCP_KEEPALIVE']
        else:
            flags += ['-D_GNU_SOURCE', '-lm']
        sources = [s for d in ('lib', 'lib/llhttp', 'lib/playfair') for s in sorted((ROOT / d).glob('*.c'))
                   if s.name not in ('raop.c', 'dnssd.c', 'hap_pairing.c')]
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'audio_only'
            sp.run(['cc', '-std=gnu11', '-Ilib', '-Ilib/llhttp', '-Ilib/playfair', '-Iwebos-build', '-pthread',
                    '-Wno-deprecated-declarations', *CHECK, *macros, 'tests/airplay/audio_only.c',
                    *sources, *flags, '-o', exe], cwd=ROOT, check=True)
            sp.run([exe], cwd=tmp, check=True, timeout=30, stdout=sp.DEVNULL)

    def test_speaker(self):
        self.build_and_run('-DRPIPLAY_AUDIO_ONLY')

    def test_tv(self):
        self.build_and_run()


if __name__ == '__main__':
    unittest.main()
