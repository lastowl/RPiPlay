import unittest

from buffer_report import summarize


def sample(ms, late=0, underruns=0):
    return f"""Comparing {ms} ms requested buffer, format bit 19
pulse target_frames=4410 request_frames=441 prebuffer_frames=1 underruns={underruns} refreshes=1
Silent sink: 300000 frames, peak reported latency 300000 us, 1 flushes
max write gap 201000 us
buffer comparison holds=3 late_trim={late}
"""


class BufferReportTest(unittest.TestCase):
    def test_reports_worst_trim_even_without_underruns(self):
        log = sample(50, 441) + sample(350, underruns=-1) + sample(350) + sample(50)
        _, small, large = summarize(log)
        self.assertEqual(small.split(), '50 100.0 2 1 10.0 300.0 0'.split())
        self.assertEqual(large.split(), '350 100.0 2 2 0.0 300.0 unknown'.split())

    def test_rejects_partial_or_invalid_comparisons(self):
        pair = sample(250) * 2
        for log in ('', sample(250), sample(250) + sample(350), pair[:-5],
                    pair.replace('holds=3', 'holds=2'), pair.replace('201000', '150000')):
            with self.subTest(log=log), self.assertRaises(ValueError):
                list(summarize(log))
