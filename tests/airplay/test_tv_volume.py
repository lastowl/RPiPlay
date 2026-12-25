"""TV and sender volume stay in step without reporting each other's changes back."""
from pathlib import Path
import subprocess as sp
import tempfile
import unittest


class TvVolume(unittest.TestCase):
    def test_agreement(self):
        root = Path(__file__).resolve().parents[2]
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder)/'volume'
            sp.run(['cc', '-std=c99', '-Wall', '-Wextra', '-Werror', '-Iwebos-build',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    'tests/airplay/tv_volume.c', '-lm', '-o', exe], cwd=root, check=True)
            sp.run([exe], check=True, timeout=5)
