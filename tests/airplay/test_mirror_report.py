import contextlib
import io
import unittest

from mirror_report import difference, rotation, windows


class Mirroring(unittest.TestCase):
    def test_wrap_and_clock_skew(self):
        self.assertEqual(difference(13,999976),37)
        self.assertEqual(difference(999976,13),-37)
        self.assertEqual(difference(699906,699865),41)

    def test_rate_uses_elapsed_time_and_excludes_replay(self):
        log = ['[webos-stats] 5s: video 900 frames',
               '[mirror-input] 896x1944 frames=300 us=5000000 fps=60',
               '[mirror-input] 896x1944 frames=300 us=10000000 fps=30',
               '[mirror-input] 1920x1080 frames=295 us=5000000 fps=59']
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            windows(log)
        self.assertEqual(output.getvalue().splitlines(), [
            '896x1944 600 frames 15.0 seconds 40.0 fps',
            '1920x1080 295 frames 5.0 seconds 59.0 fps'])

    def test_rotation_requires_restart_after_cache_expiry(self):
        before = ['HEVC 2304x1060 profile=1', 'GOP cache full',
                  'HEVC 598x1296 profile=1']
        after = ['picture 225 ms after replay', '[mirror-input] 598x1296 frames=300']
        with self.assertRaises(ValueError):
            rotation(before + after)
        with self.assertRaises(ValueError):
            rotation(before + ['old pipeline gone', 'restarting TV pipeline'] + after)
        self.assertEqual(rotation(before + ['restarting TV pipeline'] + after), '598x1296')
