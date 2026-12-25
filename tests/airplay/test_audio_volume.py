"""Bounded volume parsing without a receiver or audio device."""
from pathlib import Path
import subprocess as sp
import tempfile
import unittest


class AudioVolume(unittest.TestCase):
    def test_text_parameters(self):
        root = Path(__file__).resolve().parents[2]
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder)/'volume'
            sp.run(['cc', '-std=c99', '-Wall', '-Wextra', '-Werror', '-Ilib',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    'tests/airplay/audio_volume.c', '-o', exe], cwd=root, check=True)
            sp.run([exe], check=True, timeout=5)
