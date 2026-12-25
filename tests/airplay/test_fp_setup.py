"""Check receiver negotiation over fragmented requests without a network or TV."""
from pathlib import Path
import shlex
import subprocess as sp
import sys
import tempfile
import unittest


class SetupDispatch(unittest.TestCase):
    def test_legacy_media_session(self):
        root = Path(__file__).resolve().parents[2]
        flags = shlex.split(sp.check_output(
            ['pkg-config', '--cflags', '--libs', 'openssl', 'libplist-2.0'], text=True))
        if sys.platform == 'darwin':
            flags += ['-D_DARWIN_C_SOURCE', '-DSOL_TCP=IPPROTO_TCP', '-DTCP_KEEPIDLE=TCP_KEEPALIVE']
        else:
            flags += ['-ldns_sd', '-lm']
        sources = [src for folder in ('lib', 'lib/llhttp', 'lib/playfair')
                   for src in sorted((root / folder).glob('*.c')) if src.name != 'raop.c']
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'setup'
            sp.run(['cc', '-std=gnu11', '-Ilib', '-Ilib/llhttp', '-Ilib/playfair',
                    '-pthread', '-Wno-deprecated-declarations', '-fsanitize=address,undefined',
                    '-fno-sanitize-recover=all', 'tests/airplay/fp_setup.c',
                    *sources, *flags, '-o', exe], cwd=root, check=True)
            sp.run([exe], cwd=tmp, check=True, timeout=10)
