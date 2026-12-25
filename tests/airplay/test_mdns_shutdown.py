"""Exercise the actual webOS advertiser without publishing a network service."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest


class MdnsShutdown(unittest.TestCase):
    def test_service_goodbye_preserves_host(self):
        root = Path(__file__).resolve().parents[2]
        strip = '-Wl,-dead_strip' if sys.platform == 'darwin' else '-Wl,--gc-sections'
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'announce'
            subprocess.run(['cc', '-O2', '-Ilib', '-Iwebos-build', '-pthread',
                            '-ffunction-sections', '-fdata-sections', strip,
                            'tests/airplay/mdns_shutdown.c', 'lib/utils.c', '-o', exe],
                           cwd=root, check=True)
            shared = subprocess.check_output([exe], timeout=4)
            own = subprocess.check_output([exe, 'classic'], timeout=4)
            subprocess.run([exe, 'records'], timeout=4, check=True, stdout=subprocess.DEVNULL)
        self.check(shared, [12, 33, 16, 1], b'')
        self.check(own, [12, 33, 16, 1, 47], b'-airplay\x05local\0')

    def check(self, data, announced, host):
        for ttl, types in [(120, announced), (0, [12, 33, 16])]:
            self.assertEqual(struct.unpack_from('!6H', data), (0, 0x8400, 0, len(types), 0, 0))
            data = data[12:]
            for kind in types:
                while data[0]:
                    self.assertLessEqual(data[0], 63)
                    data = data[1 + data[0]:]
                rr, cls, lifetime, size = struct.unpack_from('!HHIH', data, 1)
                self.assertEqual((rr, lifetime), (kind, ttl))
                self.assertEqual(cls, 1 if kind == 12 else 0x8001)
                self.assertGreaterEqual(len(data), 11 + size)
                if kind == 33:
                    self.assertEqual(b'-airplay' in data[11:11 + size], bool(host))
                if kind == 47:  # only an IPv4 address exists for this name
                    self.assertTrue(data[11:11 + size].endswith(host + b'\0\1\x40'))
                data = data[11 + size:]
        self.assertFalse(data)
