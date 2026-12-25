"""Recover the receiver's last connection slot without disturbing another sender."""
from pathlib import Path
import shlex
import subprocess as sp
import tempfile
import unittest


class HTTPRecovery(unittest.TestCase):
    def test_control_reconnect_and_server_restart(self):
        root = Path(__file__).resolve().parents[2]
        flags = shlex.split(sp.check_output(['pkg-config', '--cflags', '--libs',
                                             'openssl'], text=True))
        sources = ['http_request', 'http_response', 'logger', 'netutils', 'crypto', 'utils']
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'recovery'
            sp.run(['cc', '-std=gnu11', '-Ilib', '-Ilib/llhttp', '-pthread',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-Wno-deprecated-declarations', 'tests/airplay/httpd_recovery.c',
                    *(f'lib/{s}.c' for s in sources), *sorted((root/'lib/llhttp').glob('*.c')),
                    *flags, '-o', exe], cwd=root, check=True)
            sp.run([exe], cwd=tmp, check=True, timeout=15)
