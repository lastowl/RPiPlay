"""Run the pairing store across three processes using disposable test records."""
from pathlib import Path
import shlex
import subprocess as sp
import tempfile
import unittest


class PairingPolicy(unittest.TestCase):
    def test_restart_and_session_scope(self):
        root = Path(__file__).resolve().parents[2]
        flags = shlex.split(sp.check_output(['pkg-config', '--cflags', '--libs', 'openssl'], text=True))
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'policy'
            sp.run(['cc', '-std=gnu11', '-Ilib', '-fsanitize=address,undefined',
                    '-fno-sanitize-recover=all', '-Wno-deprecated-declarations',
                    'tests/airplay/pairing_policy.c', 'lib/tlv8.c', 'lib/crypto.c',
                    'lib/pairing.c', 'lib/srp.c', 'lib/utils.c', *flags, '-o', exe],
                   cwd=root, check=True)
            for stage in ('create', 'restart', 'after-removal'):
                sp.run([exe, stage], cwd=tmp, check=True, timeout=10)
