"""Classic music must be heard when the sender's sync packets say."""
from pathlib import Path
import os
import shlex
import subprocess as sp
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
CASES = ('steady', 'drift', 'pause', 'seek', 'seek-back', 'clockless', 'late-clock', 'lost',
         'no-lead', 'bad-sync', 'step', 'spike', 'wander', 'nonsense')


class ClassicTiming(unittest.TestCase):
    def test_schedule(self):
        flags = shlex.split(sp.check_output(['pkg-config', '--cflags', '--libs',
                                             'libavcodec', 'libavutil'], text=True))
        env = {k: v for k, v in os.environ.items() if not k.startswith('RPIPLAY_')}
        with tempfile.TemporaryDirectory() as tmp:
            for name, extra in (('plain', []), ('auto', ['-DRPIPLAY_OMX_AUDIO', '-DTEST_WORKER'])):
                exe = Path(tmp) / name
                sp.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Iwebos-build', '-Ilib',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-Dclock_gettime=mock_gettime', *extra, 'tests/airplay/classic_timing.c',
                        'webos-build/realtime_music.c', 'webos-build/buffered_alac.c',
                        'tests/airplay/no_aac.c', *flags, '-o', exe], cwd=ROOT, check=True)
                probe = {'PROBE_AUTO_STALL': '1', 'RPIPLAY_AUDIO_BACKEND': 'auto'} if extra else {}
                for case in CASES:
                    with self.subTest(build=name, case=case):
                        got = sp.run([exe, case], env=dict(env, **probe), capture_output=True,
                                     text=True, timeout=30)
                        self.assertEqual(got.returncode, 0, got.stdout + got.stderr)
                        self.assertNotIn('Auto switched', got.stderr)
                with self.subTest(build=name, case='trim'):
                    got = sp.run([exe, 'trim'], env=dict(env, RPIPLAY_AUDIO_DELAY='80', **probe),
                                 capture_output=True, text=True, timeout=30)
                    self.assertEqual(got.returncode, 0, got.stdout + got.stderr)
                    self.assertIn('output delay 60 ms + 80 ms measured', got.stderr)

    def test_delay_setting(self):
        code = ('#include <stdio.h>\n#include "audio_delay.h"\n'
                'int main(void) { printf("%d\\n", (int)(audio_delay_trim_ns()/1000000)); }\n')
        with tempfile.TemporaryDirectory() as tmp:
            exe, path = Path(tmp) / 'delay', Path(tmp) / 'audio-delay'
            sp.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Iwebos-build', '-x', 'c', '-',
                    '-o', exe], cwd=ROOT, input=code, text=True, check=True)

            def read(**env):
                return int(sp.check_output([exe], env=env))
            self.assertEqual(read(), 0)
            for text, value in (('0', 0), ('85', 85), ('500', 500), ('501', 0), ('-5', 0),
                                ('8 ', 0), ('', 0), ('99999999999', 0)):
                self.assertEqual(read(RPIPLAY_AUDIO_DELAY=text), value, text)
                path.write_text(text + '\n')
                path.chmod(0o600)
                self.assertEqual(read(RPIPLAY_AUDIO_DELAY_FILE=str(path)), value, text)
            path.write_text('85\n')
            # The file decides, even when it cannot be trusted.
            path.chmod(0o622)
            self.assertEqual(read(RPIPLAY_AUDIO_DELAY_FILE=str(path), RPIPLAY_AUDIO_DELAY='40'), 0)
            path.chmod(0o600)
            link = Path(tmp) / 'link'
            link.symlink_to(path)
            self.assertEqual(read(RPIPLAY_AUDIO_DELAY_FILE=str(link)), 0)
            self.assertEqual(read(RPIPLAY_AUDIO_DELAY_FILE=tmp), 0)


if __name__ == '__main__':
    unittest.main()
