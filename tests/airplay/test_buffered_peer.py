"""Check AP2 SETUP and /info helpers without opening network sockets."""
from pathlib import Path
import shlex
import subprocess as sp
import sys
import tempfile
import unittest


class BufferedPeer(unittest.TestCase):
    def test_negotiation(self):
        root = Path(__file__).resolve().parents[2]
        strip = '-Wl,-dead_strip' if sys.platform == 'darwin' else '-Wl,--gc-sections'
        flags = shlex.split(sp.check_output(['pkg-config', '--cflags', '--libs',
                                             'libplist-2.0', 'openssl'], text=True))
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'peer'
            sp.run(['cc', '-std=gnu99', '-Ilib', '-ffunction-sections', '-fdata-sections',
                    '-fvisibility=hidden', 'tests/airplay/buffered_peer.c',
                    'lib/mfi_sap.c', strip, *flags, '-o', exe], cwd=root, check=True)
            sp.run([exe], check=True, timeout=5)
