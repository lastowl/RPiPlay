"""Run real-time ALAC against a simulated sink and verify all PCM bytes."""
from pathlib import Path
import os
import shlex
import subprocess as sp
import tempfile
import unittest

from test_buffered_alac import ROOT, fixture


class RealtimeMusic(unittest.TestCase):
    def test_queue(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            exe = folder/'realtime'
            flags = shlex.split(sp.check_output(['pkg-config','--cflags','--libs',
                                                 'libavcodec','libavutil'], text=True))
            sp.run(['cc','-std=c99','-Wall','-Wextra','-Werror','-Iwebos-build','-Ilib',
                    'tests/airplay/realtime_music.c','webos-build/realtime_music.c',
                    'webos-build/buffered_alac.c','tests/airplay/no_aac.c',*flags,'-o',exe],cwd=ROOT,check=True)
            routes = folder/'routes'
            sp.run(['cc','-std=gnu11','-Wall','-Wextra','-Werror','-Iwebos-build','-Ilib',
                    '-DRPIPLAY_OMX_AUDIO','-DTEST_WORKER','-Dclock_gettime=mock_gettime',
                    'tests/airplay/realtime_music.c','webos-build/realtime_music.c',
                    'webos-build/buffered_alac.c','tests/airplay/no_aac.c',*flags,'-o',routes],cwd=ROOT,check=True)
            for rate in (44100,48000):
                for bits in (16,24):
                    with self.subTest(rate=rate,bits=bits):
                        self.check_queue(folder,exe,rate,bits)

    def check_queue(self,folder,exe,rate,bits):
        wide, long_wide = bytearray(), bytearray()
        packet, pcm = fixture(folder,rate,bits,352,expected_s32=wide)
        packets, audio = fixture(folder,rate,bits,4096,expected_s32=long_wide)
        stride = 4
        if bits == 24:
            pcm, audio, stride = wide, long_wide, 8
        silent = folder/'silent'
        silent.mkdir(exist_ok=True)
        zeros, _ = fixture(silent,rate,bits,352,silent=True)
        observed = sp.run([exe,str(rate),str(bits)],input=packet+zeros,
                          env=dict(os.environ,TEST_SILENCE='1'),
                          capture_output=True,timeout=5,check=True)
        self.assertTrue(observed.stdout == pcm*8 + bytes(72*352*stride) + pcm,
                        'Silence observation changed the decoded samples')
        classic = sp.run([exe,str(rate),str(bits)],input=packet+zeros,
                         env=dict(os.environ,TEST_CLASSIC='1'),
                         capture_output=True,timeout=5,check=True)
        self.assertTrue(classic.stdout == pcm*(2*(2*rate//352)), 'Lost audio sent ahead of time')
        self.assertIn(b'dropped=0 ', classic.stderr)
        recovery = sp.run([folder/'routes',str(rate),str(bits)],input=packet+zeros,
                          env=dict(os.environ,PROBE_AUTO_STALL='1'),
                          capture_output=True,timeout=5,check=True)
        self.assertTrue(recovery.stdout == pcm*55, 'Lost or replayed queued samples on recovery')
        self.assertEqual(recovery.stderr.count(b'Auto switched from PulseAudio to OpenMAX'),3)
        self.assertEqual(recovery.stderr.count(b'Auto OpenMAX unavailable'),1)
        self.assertEqual(recovery.stderr.count(b'switching to PulseAudio'),1)
        first = sp.run([folder/'routes',str(rate),str(bits)],input=packet+zeros,
                       env=dict(os.environ,PROBE_AUTO_FIRST='1',PROBE_AUTO_STALL='1'),
                       capture_output=True,timeout=5,check=True)
        self.assertTrue(first.stdout == pcm*52, 'Lost or replayed queued samples on fallback')
        self.assertEqual(first.stderr.count(b'OpenMAX output failed, switching to PulseAudio'),1)
        self.assertNotIn(b'Auto switched', first.stderr)
        # The last packet has an explicit length of 119 frames.
        for _ in range(2):
            packets = packets[2+int.from_bytes(packets[:2],'big'):]
        short = audio[-119*stride:]
        result = sp.run([exe,str(rate),str(bits)],input=packet+packets,capture_output=True,timeout=5,check=True)
        route = sp.run([folder/'routes',str(rate),str(bits)],input=packet+packets,
                       env=dict(os.environ,TEST_REALTIME_ROUTES='1'),
                       capture_output=True,timeout=5,check=True)
        self.assertTrue(route.stdout == pcm*40, 'Lost or repeated PCM on fallback')
        self.assertEqual(route.stderr.count(b'switching to PulseAudio'),3)
        self.assertEqual(route.stderr.count(b'OpenMAX unavailable'),1)
        self.assertEqual(route.stderr.count(b'OpenMAX selected'),5)
        full = sp.run([folder/'routes',str(rate),str(bits)],input=packet+packets,
                      env=dict(os.environ,TEST_REALTIME_ROUTES='1',TEST_WIDE='1'),
                      capture_output=True,timeout=5,check=True)
        self.assertTrue(full.stdout == route.stdout, 'PCM changed during full precision fallback')
        self.assertEqual(full.stderr.count(f'selected (S{bits}LE stereo)'.encode()),5)
        self.assertEqual(full.stderr.count(b'switching to PulseAudio'),3)
        expected = pcm*8 + short*2 + pcm[:137*stride] + pcm*52
        initial_frames = len(expected)//stride
        expected += pcm*53 + short + pcm*96 + pcm*52 + short[:100*stride] + pcm*52
        self.assertEqual(len(result.stdout),len(expected))
        self.assertTrue(result.stdout == expected, 'PCM content or order changed')
        self.assertIn(f'packets=80 invalid=1 written={initial_frames} dropped=119 flushes=2',
                      result.stderr.decode())
        self.assertIn(b'pending_drops=0 full_drops=119 partial_drops=0',result.stderr)
        self.assertIn(b'pending_drops=119 full_drops=0 partial_drops=0',result.stderr)
        self.assertIn(b'packets=53 invalid=0 written=18656 dropped=0',result.stderr)
        self.assertIn(f'peak_queued_frames=18304 capacity_frames=18304 rate={rate}'.encode(),
                      result.stderr)
        self.assertIn(b'packets=97 invalid=0 written=33911 dropped=0',result.stderr)
        self.assertIn(b'pressure_writes=2 pending_drops=0 full_drops=0 partial_drops=19',
                      result.stderr)
        for failure in ('poll','write','flush'):
            self.assertEqual(result.stderr.count(f'sink {failure} failed'.encode()),1)
