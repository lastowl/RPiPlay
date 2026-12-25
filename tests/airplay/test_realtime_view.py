from pathlib import Path
import shlex
import subprocess as sp
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class RealtimeView(unittest.TestCase):
    def test_track_lifecycle(self):
        flags = shlex.split(sp.check_output(['pkg-config','--cflags','libplist-2.0'], text=True))
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp)/'view'
            sp.run(['cc','-std=gnu11','-pthread','-Iwebos-build','-Irenderers','-Ilib',*flags,
                    'tests/airplay/realtime_view.c','webos-build/realtime_view.c',
                    'lib/audio_metadata.c','-o',exe],cwd=ROOT,check=True)
            sp.run([exe],check=True,timeout=5)
