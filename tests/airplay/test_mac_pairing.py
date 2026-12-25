"""Pair with the client that macOS itself uses. Only runs on a Mac."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
LIB = HERE.parents[1]/'lib'


@unittest.skipUnless(sys.platform == 'darwin', 'needs macOS')
class MacPairing(unittest.TestCase):
    def test_many(self):
        ssl = subprocess.check_output(['brew', '--prefix', 'openssl@3'], text=True).strip()
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run(['clang', '-O1', '-w', f'-I{LIB}', f'-I{ssl}/include', HERE/'mac_pairing.c',
                            *(LIB/f'{n}.c' for n in ('hap_pairing', 'tlv8', 'crypto', 'utils', 'pairing', 'srp')),
                            f'-L{ssl}/lib', '-lcrypto', '-o', f'{tmp}/pair'], check=True)
            # 700 each: a fault that hits one value in 256 is missed once in 57,000 runs
            jobs = [subprocess.Popen([f'{tmp}/pair', '700', f'{tmp}/key{n}.pem'], stdout=subprocess.PIPE, text=True) for n in range(4)]
            for job in jobs:
                out, _ = job.communicate(timeout=60)
                self.assertEqual(job.returncode, 0, out)


if __name__ == '__main__':
    unittest.main()
