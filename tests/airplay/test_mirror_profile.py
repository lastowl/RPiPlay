from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class MirrorProfile(unittest.TestCase):
    def test_model_and_override(self):
        with tempfile.TemporaryDirectory() as folder:
            binary = Path(folder)/'profile'
            subprocess.run(['cc','-Wall','-Ilib','-Irenderers','-Iwebos-build','tests/airplay/mirror_profile.c',
                            'webos-build/mirror_profile.c','-o',binary],cwd=ROOT,check=True)
            subprocess.run([binary],check=True,stdout=subprocess.PIPE)

    def test_supervisor_choices(self):
        script = (ROOT/'webos-build/rpiplay-start.sh').read_text()
        functions = script[script.index('take_request()'):script.index('settings_stamp()')]
        with tempfile.TemporaryDirectory() as folder:
            work = Path(folder)
            def resolve(choice):
                (work/'request').write_text('mode=hybrid\nquality='+choice+'\n')
                cmd = ('PERSIST=. CONF=root APPCONF=app REQ=request PAIRED=paired\n' +
                       functions + 'take_request\nload_settings\necho "$RPIPLAY_MIRROR_QUALITY"')
                return subprocess.check_output(['sh','-c',cmd],cwd=folder,text=True).strip()
            for quality in ['auto','hd60','qhd60','fit60','uhd30','hevc60','wide59','hevc51','full42','adaptive','hevc30']:
                self.assertEqual(resolve(quality),quality)
            self.assertEqual(resolve('unknown'),'auto')
            (work/'root').write_text('quality=hd60\n')
            self.assertEqual(resolve('hevc60'),'hd60')
            self.assertEqual((work/'mirror-quality').read_text(),'hd60\n')

    def test_quality_alone_does_not_restart(self):
        script = (ROOT/'webos-build/rpiplay-start.sh').read_text()
        functions = script[script.index('take_request()'):script.index('settings_stamp()')]
        cmd = ('PERSIST=. CONF=root APPCONF=app REQ=request PAIRED=paired\n' + functions +
               'printf "mode=hybrid\\nquality=hd60\\n" > app; a=$(restart_settings)\n'
               'printf "mode=hybrid\\nquality=uhd30\\n" > app; [ "$(restart_settings)" = "$a" ] || exit 1\n'
               'save_quality; [ "$(cat mirror-quality)" = uhd30 ] || exit 2\n'
               'printf "mode=ap2\\nquality=uhd30\\n" > app; [ "$(restart_settings)" != "$a" ] || exit 3\n')
        with tempfile.TemporaryDirectory() as folder:
            subprocess.run(['sh','-c',cmd],cwd=folder,check=True)

    def test_overscan_isolation(self):
        import plistlib
        from unittest.mock import patch
        import mirror_clock
        with patch.object(mirror_clock.http.client,'HTTPConnection') as client:
            response=client.return_value.getresponse.return_value
            response.status=200
            display=dict(width=3840,height=2160,maxFPS=60,overscanned=True)
            info=dict(features=1<<42,displays=[display])
            response.read.side_effect=lambda: plistlib.dumps(info)
            mirror_clock.check_offer('tv','hevc60')
            mirror_clock.check_offer('tv','hevc51')
            with self.assertRaises(RuntimeError):
                mirror_clock.check_offer('tv','full60')
            display['overscanned']=False
            mirror_clock.check_offer('tv','full60')
            mirror_clock.check_offer('tv','full42')
            with self.assertRaises(RuntimeError):
                mirror_clock.check_offer('tv','hevc60')
            display.update(width=3200,height=1800)
            mirror_clock.check_offer('tv','wide60')
            mirror_clock.check_offer('tv','wide59')
            with self.assertRaises(RuntimeError):
                mirror_clock.check_offer('tv','fit60')
            display.update(width=3168,height=1782)
            mirror_clock.check_offer('tv','fit60')
            display.update(width=3072,height=1728)
            mirror_clock.check_offer('tv','mid60')
            display.update(width=3840,height=2160)
            info['features']=0
            with self.assertRaises(RuntimeError):
                mirror_clock.check_offer('tv','full60')
