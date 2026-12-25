import unittest

from mirror_pattern import expected_markers, marker_positions


class PatternGeometry(unittest.TestCase):
    def strip(self,left,right):
        row=bytearray(480*3)
        for x,c in [(left,b'\x00\xff\x00'),(right,b'\xff\x00\xff')]:
            if x is not None:
                row[(x-4)*3:(x+5)*3]=c*9
        return row*8

    def test_aspect_fit(self):
        self.assertEqual(expected_markers('3200x1474'),(48,432))
        self.assertAlmostEqual(expected_markers('3456x2160')[0],67.2)
        self.assertAlmostEqual(expected_markers('3456x2160')[1],412.8)

    def test_full_width(self):
        self.assertEqual(marker_positions(self.strip(48,432)),(48,432))

    def test_left_half(self):
        self.assertEqual(marker_positions(self.strip(24,216)),(24,216))

    def test_clipped_right(self):
        self.assertEqual(marker_positions(self.strip(48,None)),(48,None))


class ActiveRows(unittest.TestCase):
    def test_uhd_borders(self):
        from mirror_pattern import active_rows
        bar = bytes(480)
        row = bytes([128]) * 480
        self.assertEqual(active_rows(bar * 25 + row * 220 + bar * 25), (25, 244))
        self.assertEqual(active_rows(row * 270), (0, 269))
        self.assertEqual(active_rows(bar * 270), (None, None))
        with self.assertRaises(ValueError):
            active_rows(row)
