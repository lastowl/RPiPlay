"""Transport-only checks, including the last video PES before an idle interval."""
import json
from pathlib import Path
import struct
import subprocess as sp
import tempfile
import unittest

import mirror_mux


class MirrorMux(unittest.TestCase):
    def test_lengths(self):
        with tempfile.TemporaryDirectory() as tmp:
            mux = Path(tmp)/'mux'
            sp.run(['cc','-std=c99','-Wall','-Wextra','-Werror',Path(mirror_mux.__file__).with_suffix('.c'),
                    '-o',mux],check=True)
            for mode, codec in [([],0x24), (['hevc-fast'],0x24), (['avc-fast'],0x1b)]:
                for size in (1, 162, 163, 65527, 65528, 130000):
                    body = bytes(i % 251 for i in range(size))
                    # The video must flush without a following picture or AAC packet.
                    data = sp.check_output([mux,*mode], input=f'0 1 {size} 0\n'.encode()+body,timeout=5)
                    offset = 0
                    pes = bytearray()
                    types = []
                    while offset < len(data):
                        length = struct.unpack_from('>H',data,offset)[0]
                        rtp = data[offset+2:offset+2+length]
                        offset += length+2
                        for i in range(12,len(rtp),188):
                            packet = rtp[i:i+188]
                            pid = int.from_bytes(packet[1:3],'big') & 8191
                            if pid == 0x1000:
                                types.append(packet[17])
                            if pid == 0x100:
                                start = 5+packet[4] if packet[3]&32 else 4
                                self.assertEqual(bool(packet[1]&64),not pes)
                                pes.extend(packet[start:])
                    self.assertEqual(types,[codec])
                    self.assertEqual(pes[:4],b'\0\0\1\xe0')
                    self.assertEqual(int.from_bytes(pes[4:6],'big'),size+8 if mode and size<=65527 else 0)
                    self.assertEqual(pes[14:],body)

    def test_still_screen_keeps_sound(self):
        """One picture, then two seconds of sound: every sound frame goes out."""
        with tempfile.TemporaryDirectory() as tmp:
            mux = Path(tmp)/'mux'
            sp.run(['cc','-std=c99','-Wall','-Wextra','-Werror',Path(mirror_mux.__file__).with_suffix('.c'),
                    '-o',mux],check=True)
            sound = [bytes([255,241,i]) * 60 for i in range(90)]
            feed = b'0 1 500 0\n' + bytes(500)
            for i, frame in enumerate(sound):
                feed += f'1 0 {len(frame)} {i*2090}\n'.encode() + frame
            data = sp.check_output([mux,'avc-fast'],input=feed,timeout=5)
            offset, got = 0, []
            while offset < len(data):
                length = struct.unpack_from('>H',data,offset)[0]
                rtp = data[offset+2:offset+2+length]
                offset += length+2
                for i in range(12,len(rtp),188):
                    packet = rtp[i:i+188]
                    start = 5+packet[4] if packet[3]&32 else 4
                    if packet[1]&64 and packet[start:start+4] == b'\0\0\1\xc0':
                        got.append(packet[start+16])
            self.assertEqual(got,list(range(90)))

    def test_mux_decode(self):
        for mode in ('avc','hevc',None):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory() as tmp:
                folder = Path(tmp)
                mirror_mux.fixture(folder,60,2,fast=mode)
                result = json.loads(sp.check_output(['ffprobe','-v','error','-show_entries',
                    'stream=codec_name:packet=pts,stream_index','-of','json',folder/'test.ts']))
                codec = 'h264' if mode == 'avc' else 'hevc'
                self.assertEqual([s['codec_name'] for s in result['streams']],[codec,'aac'])
                for stream,step in [(0,1500),(1,1920)]:
                    pts = [p['pts'] for p in result['packets'] if p['stream_index']==stream]
                    self.assertEqual(len(pts), 120 if stream == 0 else 95)
                    self.assertEqual(pts,[9000+i*step for i in range(len(pts))])
