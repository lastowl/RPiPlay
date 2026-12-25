"""Lost audio packets: ask for every gap, keep the order, give up in time."""
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class PacketLoss(unittest.TestCase):
    def test_queue(self):
        flags = shlex.split(subprocess.check_output(['pkg-config', '--cflags', '--libs', 'openssl'], text=True))
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'loss'
            subprocess.run(['cc', '-std=gnu11', '-g', '-fsanitize=address,undefined', '-Ilib',
                            '-Wno-deprecated-declarations', '-pthread', 'tests/airplay/packet_loss.c',
                            *(f'lib/{s}.c' for s in ('raop_buffer', 'logger', 'utils', 'crypto', 'byteutils')),
                            *flags, '-o', exe], cwd=ROOT, check=True)
            subprocess.run([exe], check=True, timeout=10)


if __name__ == '__main__':
    unittest.main()
