import unittest

from mirror_offline import timing


class OutputTiming(unittest.TestCase):
    def test_boundary(self):
        self.assertEqual(timing(3200, 1472, 60)['estimated_hz'], 318570000)
        self.assertEqual(timing(3200, 1488, 60)['estimated_hz'], 321930000)
        self.assertEqual(timing(3200, 1488, 59)['estimated_hz'], 316564500)
        self.assertEqual(timing(3200, 1488, 60)['max_integer_fps_below_switch'], 59)

    def test_width_rounding(self):
        self.assertEqual(timing(3198, 1472, 60), timing(3200, 1472, 60))
        self.assertNotEqual(timing(3202, 1472, 60), timing(3200, 1472, 60))

    def test_outside_model(self):
        with self.assertRaises(ValueError):
            timing(640, 480, 60)
