"""Mirror worker teardown and repeated reconnects."""
from pathlib import Path
import shlex
import subprocess as sp
import tempfile
import unittest


class MirrorReconnect(unittest.TestCase):
    def test_reconnect(self):
        root = Path(__file__).resolve().parents[2]
        flags = shlex.split(sp.check_output(['pkg-config', '--cflags', '--libs',
                                             'openssl'], text=True))
        sources = ['raop_ntp', 'logger', 'netutils', 'mirror_buffer', 'utils',
                   'crypto', 'byteutils']
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'rtp'
            sp.run(['cc', '-std=gnu11', '-Ilib', '-Wno-deprecated-declarations',
                    '-pthread', 'tests/airplay/mirror_reconnect.c',
                    *(f'lib/{source}.c' for source in sources), *flags, '-o', exe],
                   cwd=root, check=True)
            sp.run([exe], check=True, timeout=10)
