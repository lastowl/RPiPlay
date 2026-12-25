"""The newest sender that starts to play takes over from the last one."""
from pathlib import Path
import shlex
import subprocess as sp
import sys
import tempfile
import unittest


class Takeover(unittest.TestCase):
    def test_newest_sender_plays(self):
        root = Path(__file__).resolve().parents[2]
        flags = shlex.split(sp.check_output(
            ['pkg-config', '--cflags', '--libs', 'openssl', 'libplist-2.0'], text=True))
        if sys.platform == 'darwin':
            flags += ['-D_DARWIN_C_SOURCE', '-DSOL_TCP=IPPROTO_TCP', '-DTCP_KEEPIDLE=TCP_KEEPALIVE']
        else:
            flags += ['-D_GNU_SOURCE', '-ldns_sd', '-lm']
        sources = [s for d in ('lib', 'lib/llhttp', 'lib/playfair') for s in sorted((root / d).glob('*.c'))
                   if s.name not in ('raop.c', 'httpd.c', 'hap_pairing.c')]
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'takeover'
            sp.run(['cc', '-std=gnu11', '-Ilib', '-Ilib/llhttp', '-Ilib/playfair', '-pthread',
                    '-Wno-deprecated-declarations', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    'tests/airplay/takeover.c', *sources, *flags, '-o', exe], cwd=root, check=True)
            sp.run([exe], cwd=tmp, check=True, timeout=60)


if __name__ == '__main__':
    unittest.main()
