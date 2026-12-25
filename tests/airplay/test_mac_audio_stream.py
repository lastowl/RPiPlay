from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import mac_audio_stream as probe
import route


class StreamTests(unittest.TestCase):
    def results(self, *lines):
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp)/'receiver.log'
            log.write_text('\n'.join(lines)+'\n')
            def ssh(tv, command):
                return subprocess.check_output(['sh','-c',command],text=True).strip()
            with patch.object(route,'LOG',str(log)), patch.object(route.run,'ssh',ssh):
                _, rows = route.events(None, 0)
                self.assertNotIn('private',str(rows))
                return list(probe.output(rows))

    def test_buffered(self):
        setup = 'SETUP stream type = 103'
        fmt = '[buffered] format=4194304 spf=1024 ptp=1'
        play = '[buffered] playing written=1022 dropped=2 flushes=0'
        self.assertEqual(self.results(setup,fmt,play,play), ['103 AAC-LC 44100'])
        self.assertEqual(self.results(setup,fmt.replace('4194304','2097152'),play),
                         ['103 ALAC 48000/24'])
        self.assertFalse(self.results(fmt,play))
        self.assertFalse(self.results(setup,fmt,play.replace('1022','0')))
        for reset in ('[buffered] unadvertised format=4194304 private',
                      'SETUP stream type = 96',setup,
                      '[buffered] stopped written=0 dropped=2 flushes=0'):
            self.assertFalse(self.results(setup,fmt,reset,play))

    def test_realtime(self):
        setup = 'SETUP stream type = 96'
        fmt = 'audio ALAC rate=44100 bits=16 explicit=1 private'
        write = '[realtime] first PCM write 352 frames'
        self.assertEqual(self.results(setup,fmt,write), ['96 ALAC 44100/16'])
        self.assertFalse(self.results(setup,fmt,write.replace('352','0')))
        self.assertFalse(self.results(setup,'ALAC via PCM WAV 16 bit 44100 Hz',write))
