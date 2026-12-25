import unittest

from direct_report import report


LOG = """basesink: rendered: 360, dropped: 0
Probe codec=vp9 stage=decoder fps=60 inputs=360 outputs=360 first_us=280000 span_us=5983333 max_gap_us=20000
DECODE_COMPLETE buffered frames=360
"""


class DirectReport(unittest.TestCase):
    def test_complete(self):
        result = report(LOG, 360, 60)
        self.assertTrue(result['counters_ok'])
        self.assertFalse(result['panel_verified'])

    def test_decode_complete_with_drops(self):
        data = LOG.replace('360, dropped: 0', '15, dropped: 345')
        self.assertFalse(report(data, 360, 60)['counters_ok'])

    def test_sink_geometry(self):
        self.assertEqual(report(LOG, 360, 60)['sink_media_info'], [])
        log = ('Output caps video/x-raw, width=(int)32, height=(int)32\n'
               'Sink media-info width=3840 height=2160 rate=30/1\n' + LOG)
        result = report(log, 360, 60)
        self.assertEqual(result['sink_media_info'], [dict(width=3840, height=2160, rate='30/1')])
        self.assertFalse(result['panel_verified'])

    def test_preroll_and_real_sink_cadence(self):
        log = 'Render times 360 0:00:00.508316165 0:00:06.491602808\n' + LOG.replace('5983333', '6225144')
        result = report(log, 360, 60)
        self.assertTrue(result['output_span_over_budget'])
        self.assertTrue(result['counters_ok'])
        self.assertEqual(result['render_fps'], 60.0)
        self.assertFalse(result['panel_verified'])
        self.assertFalse(report(log.replace('06.491', '08.491'), 360, 60)['counters_ok'])
        with self.assertRaises(ValueError):
            report(log.replace('times 360', 'times 359'), 360, 60)

    def test_full_log(self):
        lines = ''.join(f'0:00:{i/60:012.9f} DEBUG gst_base_sink_chain_unlocked:<display> '
                        'rendering object\n' for i in range(360))
        self.assertTrue(report(lines + LOG, 360, 60)['render_cadence_ok'])
        self.assertIsNone(report(LOG, 360, 60)['render_cadence_ok'])

    def test_slow(self):
        self.assertFalse(report(LOG.replace('5983333', '8012000'), 360, 60)['counters_ok'])

    def test_missing_or_wrong_trial(self):
        for data in ('', LOG+LOG, LOG.replace('decoder', 'input'), LOG.replace('fps=60', 'fps=30'),
                     LOG.replace('360, dropped', '350, dropped'), LOG.replace('DECODE_COMPLETE','FAIL')):
            with self.subTest(data=data), self.assertRaises(ValueError):
                report(data, 360, 60)
