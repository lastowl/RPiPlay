"""Exclusive worker ownership and retry after a sender disconnect."""
from pathlib import Path
import os
import shlex
import subprocess as sp
import tempfile
import unittest

from test_buffered_alac import fixture
from test_buffered_audio import ROOT, WRAP


def handover_fixture(folder):
    wire, pcm = bytearray(), bytearray()
    for stream_id, rate in ((12,44100),(13,48000),(14,48000)):
        with tempfile.TemporaryDirectory(dir=folder) as tmp:
            packet, expected = fixture(Path(tmp),rate,16,352)
        if stream_id == 14:
            # A distinct second packet makes replay of pre-seek PCM visible.
            quiet, zeros = fixture(folder,rate,16,352,silent=True)
            packet += quiet
            expected += zeros
        # Each stream has an independent synthetic key and nonce space.
        wrap = WRAP.replace('Buffer.alloc(32,7)', f'Buffer.alloc(32,{stream_id})')
        wire.extend(sp.check_output(['node','-e',wrap,'352'],input=packet))
        pcm.extend(expected)
    return wire, pcm


class BufferedHandover(unittest.TestCase):
    def test_exclusive_route_then_retry(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            exe = folder/'handover'
            flags = shlex.split(sp.check_output(['pkg-config','--cflags','--libs',
                                                 'libplist-2.0','openssl','libavcodec',
                                                 'libavutil'],text=True))
            sp.run(['cc','-std=gnu11','-Wno-deprecated-declarations','-Ilib','-Iwebos-build',
                    '-Irenderers','-pthread','-DRPIPLAY_WITH_ALAC','-fsanitize=address,undefined',
                    '-fno-sanitize-recover=all','tests/airplay/buffered_handover.c',
                    'lib/buffered_session.c','lib/buffered_control.c','lib/audio_metadata.c',
                    'lib/buffered_audio.c','lib/crypto.c','lib/utils.c','webos-build/buffered_worker.c',
                    'webos-build/buffered_player.c','webos-build/buffered_output.c',
                    'webos-build/buffered_alac.c',*flags,'-o',exe],cwd=ROOT,check=True)
            wire, pcm = handover_fixture(folder)
            got = sp.check_output([exe],input=wire,timeout=10)
            for delay, writes in (('0',0),('100',1)):
                early = sp.check_output([exe,str(writes)],input=wire,timeout=10,
                                        env=dict(os.environ,RPIPLAY_AUDIO_DELAY=delay))
                self.assertEqual(early,pcm[:352*4*writes])
            self.assertEqual(len(got),len(pcm))
            self.assertTrue(got == pcm,'handover changed PCM or mixed senders')
