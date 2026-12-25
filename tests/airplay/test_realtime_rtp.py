"""Exercise type 96 ALAC dispatch and switching back to mirroring audio."""
from pathlib import Path
import shlex
import subprocess as sp
import tempfile
import unittest


class RealtimeRTP(unittest.TestCase):
    def test_encrypted_datagrams(self):
        root = Path(__file__).resolve().parents[2]
        flags = shlex.split(sp.check_output(['pkg-config', '--cflags', '--libs',
                                             'openssl'], text=True))
        sources = ['raop_ntp', 'logger', 'netutils', 'raop_buffer', 'utils',
                   'crypto', 'byteutils']
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'rtp'
            sp.run(['cc', '-std=gnu11', '-Ilib', '-Wno-deprecated-declarations',
                    '-pthread', 'tests/airplay/realtime_rtp.c',
                    *(f'lib/{source}.c' for source in sources), *flags, '-o', exe],
                   cwd=root, check=True)
            sp.run([exe], check=True, timeout=10)
