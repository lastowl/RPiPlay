"""Address changes and name clashes in the webOS advertiser, off the network."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class MdnsNetwork(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.exe = Path(cls.tmp.name) / 't'
        subprocess.run(['cc', '-g', '-fsanitize=address,undefined', '-Ilib', '-Iwebos-build', '-pthread',
                        'tests/airplay/mdns_network.c', 'lib/utils.c', '-o', cls.exe], cwd=ROOT, check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, case):
        subprocess.run([self.exe, case], check=True, timeout=30, stdout=subprocess.DEVNULL)

    def test_new_address_is_announced(self):
        self.run_case('address')

    def test_ipv6_records(self):
        self.run_case('ipv6')

    def test_taken_names(self):
        self.run_case('names')


if __name__ == '__main__':
    unittest.main()
