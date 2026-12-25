from pathlib import Path
import tempfile
import unittest

from mirror_managed import motion_confirmed, slices, unpack


class ManagedControl(unittest.TestCase):
    def test_motion_after_startup(self):
        self.assertTrue(motion_confirmed(['other', 'misaligned'] + ['red', 'blue'] * 2 + ['red']))
        self.assertFalse(motion_confirmed(['red'] + ['blue'] * 6))
        self.assertFalse(motion_confirmed(['red', 'blue'] * 3 + ['misaligned']))
        self.assertFalse(motion_confirmed([]))

    def test_slice_comparison_ignores_parameter_sets_and_start_code_length(self):
        frame = bytes.fromhex('000000014001ab0000012601ff000000010201cd')
        self.assertEqual(slices(frame), [bytes.fromhex('2601ff'), bytes.fromhex('0201cd')])

    def test_exact_frame_count(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'clip.frames'
            frames = (bytes.fromhex('00000004') + b'data') * 180
            path.write_bytes(frames)
            self.assertEqual(unpack(path), b'data' * 180)
            for bad in [frames[:-1], frames + b'x', b'', b'\xff' * 4]:
                path.write_bytes(bad)
                with self.assertRaises(ValueError):
                    unpack(path)
