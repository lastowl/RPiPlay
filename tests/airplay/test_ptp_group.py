"""Passive PTP group clocks with independent simulated receivers."""
from pathlib import Path
import subprocess as sp
import tempfile
import unittest


class GroupTiming(unittest.TestCase):
    def test_membership_and_drift(self):
        root = Path(__file__).resolve().parents[2]
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp)/'ptp-group'
            sp.run(['cc','-std=gnu99','-pthread','-Ilib','-Wall','-Wextra',
                    '-fsanitize=address,undefined','-fno-sanitize-recover=all',
                    'tests/airplay/ptp_group.c','lib/logger.c','lib/buffered_clock.c',
                    '-o',exe],cwd=root,check=True)
            sp.run([exe],check=True,timeout=10)
