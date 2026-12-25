"""Test scheduled PCM against an injected clock. No audio device required."""
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class BufferedOutput(unittest.TestCase):
    def test_scheduling(self):
        flags = shlex.split(subprocess.check_output(
            ['pkg-config', '--cflags', '--libs', 'libplist-2.0'], text=True))
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / 'output'
            subprocess.run(['cc', '-std=gnu99', '-Wall', '-Wextra', '-Werror',
                            '-Ilib', '-Iwebos-build', 'tests/airplay/buffered_output.c',
                            'webos-build/buffered_output.c', 'lib/buffered_control.c',
                            *flags, '-o', exe], cwd=ROOT, check=True)
            subprocess.run([exe], check=True)
