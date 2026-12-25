"""Run the standalone type 103 control state tests without starting a receiver."""
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class BufferedControl(unittest.TestCase):
    def test_commands(self):
        flags = shlex.split(subprocess.check_output(
            ['pkg-config', '--cflags', '--libs', 'libplist-2.0'], text=True))
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / 'control'
            subprocess.run(['cc', '-std=gnu99', '-Wall', '-Wextra', '-Werror', '-Ilib',
                            'tests/airplay/buffered_control.c', 'lib/buffered_control.c',
                            *flags, '-o', exe], cwd=ROOT, check=True)
            subprocess.run([exe], check=True)
