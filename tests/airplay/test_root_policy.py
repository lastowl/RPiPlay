"""Check root overrides and the redacted policy passed to the TV menu."""
from pathlib import Path
import subprocess
import tempfile
import unittest


class RootPolicy(unittest.TestCase):
    def test_extra_speaker_requires_explicit_open_and_supported_mode(self):
        script = (Path(__file__).resolve().parents[2]/'webos-build/rpiplay-start.sh').read_text()
        body = script[script.index('conf_get()'):script.index('settings_stamp()')]
        body = body.replace('/tmp/rpiplay-policy', './policy')
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for override, choice, beta, expected, lock in [
                ('', '', 1, '0', '-'),
                ('', '1', 0, '0', None),
                ('', '1', 1, '1', '-'),
                ('mode=ap1', '1', 1, '1', '-'),
                ('mode=ap2', '1', 1, '0', '-'),
                ('classic=0', '1', 1, '0', '0'),
                ('classic=1', '0', 1, '1', '1'),
                ('access=pin', '1', 1, '0', '-'),
                ('access=pin-always\nclassic=1', '1', 1, '0', '1'),
                ('access=password\npassword=abc', '1', 1, '0', '-'),
                ('profile=tv', '1', 1, '0', 'x'),
                ('profile=video', '1', 1, '0', 'x'),
            ]:
                with self.subTest(override=override, choice=choice, beta=beta):
                    (root/'override').write_text(override+'\n')
                    (root/'app').write_text('access=open\nmode=hybrid\nclassic='+choice+'\n')
                    result = subprocess.check_output(
                        ['sh', '-c', body+'\nload_settings && publish_policy 42 && echo "$RPIPLAY_CLASSIC_MUSIC"'],
                        cwd=root, env=dict(PATH='/bin:/usr/bin', PERSIST=tmp, CONF='override',
                                           APPCONF='app', CLASSIC_AVAILABLE=str(beta)), text=True)
                    self.assertEqual(result.strip(), expected)
                    fields = (root/'policy').read_text().split()
                    self.assertEqual(fields[4:], [] if lock is None else [lock])

    def test_report(self):
        script = (Path(__file__).resolve().parents[2]/'webos-build/rpiplay-start.sh').read_text()
        body = script[script.index('conf_get()'):script.index('settings_stamp()')]
        body = body.replace('/tmp/rpiplay-policy', './policy')
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for config, report, active in [
                ('access=open\nmode=hybrid', '42 open hybrid 0', 'open hybrid'),
                ('', '42 - - 0', 'pin ap2'),
                ('access=password', '42 pin - 0', 'pin ap2'),
                ('access=password\npassword=fixture', '42 password - 1', 'password ap2'),
            ]:
                (root/'override').write_text(config+'\n')
                (root/'app').write_text('access=pin\nmode=ap2\n')
                text = subprocess.check_output(
                    ['sh','-c',body+'\nload_settings && publish_policy 42 && echo "$RPIPLAY_ACCESS $RPIPLAY_MODE"'],
                    cwd=root, env=dict(PATH='/bin:/usr/bin', PERSIST=tmp, CONF='override', APPCONF='app'),
                    text=True)
                self.assertEqual(text.strip(), active)
                self.assertEqual((root/'policy').read_text().strip(), report)
