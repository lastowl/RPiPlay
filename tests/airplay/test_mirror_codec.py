"""The codec kept across a quality change."""
from pathlib import Path
import shlex
import subprocess as sp
import tempfile
import unittest


class MirrorCodec(unittest.TestCase):
    def test_quality_change(self):
        root = Path(__file__).resolve().parents[2]
        flags = shlex.split(sp.check_output(['pkg-config', '--cflags', '--libs',
                                             'openssl'], text=True))
        sources = ['raop_ntp', 'logger', 'netutils', 'mirror_buffer', 'utils',
                   'crypto', 'byteutils']
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'codec'
            sp.run(['cc', '-std=gnu11', '-Ilib', '-Wno-deprecated-declarations',
                    '-pthread', '-DRPIPLAY_WEBOS', 'tests/airplay/mirror_codec.c',
                    *(f'lib/{source}.c' for source in sources), *flags, '-o', exe],
                   cwd=root, check=True)
            sp.run([exe], check=True, timeout=10)
