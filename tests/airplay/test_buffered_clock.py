"""Synthetic PTPv2 mapping with no sockets or system clock changes."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class BufferedClock(unittest.TestCase):
    def test_passive_mapping(self):
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder)/'clock-test'
            subprocess.run(['cc', '-std=c99', '-Wall', '-Wextra', '-Werror', '-Ilib',
                            'lib/buffered_clock.c', 'tests/airplay/buffered_clock.c',
                            '-o', exe], cwd=ROOT, check=True)
            subprocess.run([exe], check=True)
