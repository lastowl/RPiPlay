"""Nonblocking sink tests with simulated PulseAudio symbols and no audio output."""
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile
import unittest


class BufferedSink(unittest.TestCase):
    def test_async_playback(self):
        with tempfile.TemporaryDirectory() as tmp:
            executable = Path(tmp)/'sink'
            export = '-Wl,-export_dynamic' if sys.platform == 'darwin' else '-rdynamic'
            def build(*flags):
                sp.run(['cc', '-std=c99', '-Wall', '-Wextra', '-Werror', *flags, export,
                        Path(__file__).with_name('buffered_sink.c'), '-ldl', '-o', executable],
                       check=True)

            def check(requested, expected, route='default', actual='default'):
                env = dict(os.environ, PROBE_BUFFER_MS=requested, PROBE_ROUTE=route)
                sp.run([executable, str(expected), actual], env=env, check=True, timeout=5,
                       stderr=sp.PIPE)

            # A production build must ignore the probe environment.
            build()
            check('325', 50, 'pmedia')
            build('-DTEST_WORKER')
            check('50', 50, 'pmedia', 'pmedia')
            check('50', 50, 'unrecognized')
            for requested, expected in [('50', 50), ('275', 275), ('325', 325), ('350', 350),
                                        ('49', 50), ('351', 50), ('325x', 50), ('', 50)]:
                with self.subTest(requested=requested):
                    check(requested, expected)
