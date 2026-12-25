"""Verify the NTP-only receiver profile offline, without network listeners."""
from pathlib import Path
import shlex
import subprocess as sp
import sys
import tempfile
import unittest


class RealtimeProfile(unittest.TestCase):
    def test_offers_and_clock(self):
        root = Path(__file__).resolve().parents[2]
        flags = shlex.split(sp.check_output(
            ['pkg-config', '--cflags', '--libs', 'libplist-2.0', 'openssl'], text=True))
        strip = '-Wl,-dead_strip' if sys.platform == 'darwin' else '-Wl,--gc-sections'
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'profile'
            sp.run(['cc', '-std=gnu11', '-Ilib', '-O2', '-ffunction-sections',
                    '-fdata-sections', strip, 'tests/airplay/realtime_profile.c',
                    'lib/mfi_sap.c', *flags, '-o', exe], cwd=root, check=True)
            sp.run([exe], cwd=tmp, check=True, timeout=10)

    def test_encrypted_sender_to_pcm(self):
        from test_buffered_alac import ROOT, scheduled_fixtures

        flags = shlex.split(sp.check_output(
            ['pkg-config', '--cflags', '--libs', 'openssl', 'libavcodec', 'libavutil'],
            text=True))
        sources = ['raop_ntp', 'logger', 'netutils', 'raop_buffer', 'utils',
                   'crypto', 'byteutils']
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            exe = folder / 'sender'
            sp.run(['cc', '-std=gnu11', '-Ilib', '-Iwebos-build', '-DRPIPLAY_WITH_ALAC',
                    '-Wno-deprecated-declarations', '-pthread', 'tests/airplay/realtime_sender.c',
                    'webos-build/realtime_music.c', 'webos-build/buffered_alac.c', 'tests/airplay/no_aac.c',
                    *(f'lib/{source}.c' for source in sources), *flags, '-o', exe],
                   cwd=ROOT, check=True)
            for rate in (44100, 48000):
                for bits in (16, 24):
                    with self.subTest(rate=rate, bits=bits):
                        fixtures = scheduled_fixtures(folder, rate, bits)
                        wire, pcm = next((w, p) for spf, w, p in fixtures if spf == 352)
                        frames = len(pcm) // (8 if bits == 24 else 4)
                        for mode in ('ap1', 'ap2'):
                            with self.subTest(mode=mode):
                                result = sp.run([exe, str(rate), str(bits), str(frames), mode],
                                                cwd=tmp, input=wire, capture_output=True, timeout=5)
                                self.assertEqual(result.returncode, 0, result.stderr)
                                self.assertEqual(len(result.stdout), len(pcm))
                                self.assertTrue(result.stdout == pcm, 'Decoded stereo PCM differs')
