"""Check POST /auth-setup (MFi-SAP) dispatch and cryptographic replies.

The identity (identity.pk8 + certificate.p7b) is a user-supplied licensed
credential kept outside git; the test skips when it is not present."""
from pathlib import Path
import os
import shlex
import subprocess as sp
import sys
import tempfile
import unittest


class AuthSetup(unittest.TestCase):
    def test_mfi_sap_exchange(self):
        root = Path(__file__).resolve().parents[2]
        identity = root.parent / 'mfi-identity'
        if not (identity / 'identity.pk8').exists():
            self.skipTest(f'no MFi identity at {identity}')
        flags = shlex.split(sp.check_output(
            ['pkg-config', '--cflags', '--libs', 'openssl', 'libplist-2.0'], text=True))
        if sys.platform == 'darwin':
            flags += ['-D_DARWIN_C_SOURCE', '-DSOL_TCP=IPPROTO_TCP', '-DTCP_KEEPIDLE=TCP_KEEPALIVE']
        else:
            flags += ['-ldns_sd', '-lm']
        sources = [src for folder in ('lib', 'lib/llhttp', 'lib/playfair')
                   for src in sorted((root / folder).glob('*.c')) if src.name != 'raop.c']
        env = dict(os.environ, RPIPLAY_MFI_SAP_DIR=str(identity))
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'auth_setup'
            sp.run(['cc', '-std=gnu11', '-Ilib', '-Ilib/llhttp', '-Ilib/playfair',
                    '-pthread', '-Wno-deprecated-declarations', '-fsanitize=address,undefined',
                    '-fno-sanitize-recover=all', 'tests/airplay/auth_setup.c',
                    *sources, *flags, '-o', exe], cwd=root, check=True, env=env)
            sp.run([exe], cwd=tmp, check=True, timeout=10, env=env)


if __name__ == '__main__':
    unittest.main()
