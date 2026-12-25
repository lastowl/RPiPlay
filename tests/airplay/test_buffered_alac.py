"""Decode standalone ALAC access units and compare against known stereo PCM."""
from pathlib import Path
import json
import math
import shlex
import struct
import subprocess as sp
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def fixture(folder, rate, bits, spf, *, expected_s32=None, silent=False):
    # The 352-frame fixture is a single explicit-length ALAC packet.
    count = 352 if spf == 352 else 2*spf+119
    pcm, expected = bytearray(), bytearray()
    for i in range(count):
        for hz in (440, 880):
            value = 0 if silent else int(math.sin(2*math.pi*hz*i/rate) * ((1 << (bits-1))-1))
            pcm.extend(value.to_bytes(bits//8, 'little', signed=True))
            expected.extend(struct.pack('=h', value >> (bits-16)))
            if expected_s32 is not None:
                expected_s32.extend(struct.pack('=i', value << (32-bits)))
    path = folder/f'{rate}-{bits}-{spf}.m4a'
    sp.run(['ffmpeg', '-v', 'error', '-f', f's{bits}le', '-ar', str(rate), '-ac', '2',
            '-i', '-', '-c:a', 'alac', '-sample_fmt', 's16p' if bits == 16 else 's32p',
            path], input=pcm, check=True)
    info = json.loads(sp.check_output(['ffprobe', '-v', 'error', '-show_entries',
        'packet=pos,size:stream=bits_per_raw_sample,sample_rate', '-of', 'json', path]))
    stream = info['streams'][0]
    if int(stream['bits_per_raw_sample']) != bits or int(stream['sample_rate']) != rate:
        raise ValueError(stream)
    raw = path.read_bytes()
    wire = bytearray()
    for p in info['packets']:
        pos, size = int(p['pos']), int(p['size'])
        wire.extend(struct.pack('>H', size))
        wire.extend(raw[pos:pos+size])
    return wire, expected


def scheduled_fixtures(folder, rate, bits):
    """Include two full packets and a distinct short tail after the sequence wrap."""
    def scheduled(spf):
        wide = bytearray() if bits == 24 else None
        data, narrow = fixture(folder, rate, bits, spf, expected_s32=wide)
        return data, wide if bits == 24 else narrow

    frame_bytes = 8 if bits == 24 else 4
    long, pcm = scheduled(4096)
    yield 4096, long, pcm
    # FFmpeg's last ALAC packet carries its own length (119 stereo frames),
    # so we can also use it with a smaller negotiated frame limit.
    tail = long
    for _ in range(2):
        tail = tail[2 + int.from_bytes(tail[:2], 'big'):]
    short, samples = scheduled(352)
    yield 352, short * 2 + tail, samples * 2 + pcm[2 * 4096 * frame_bytes:]


class BufferedALAC(unittest.TestCase):
    def test_lossless(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            exe = folder/'alac'
            flags = shlex.split(sp.check_output(['pkg-config','--cflags','--libs',
                                                 'libavcodec','libavutil'], text=True))
            sp.run(['cc','-std=c99','-Wall','-Wextra','-Werror','-Iwebos-build',
                    'tests/airplay/buffered_alac.c','webos-build/buffered_alac.c',
                    *flags,'-o',exe],cwd=ROOT,check=True)
            for rate in (44100,48000):
                for bits in (16,24):
                    for spf in (352,4096):
                        with self.subTest(rate=rate,bits=bits,spf=spf):
                            wide = bytearray()
                            data, expected = fixture(folder,rate,bits,spf,expected_s32=wide)
                            args = [exe,str(rate),str(bits),str(spf)]
                            got = sp.check_output(args,input=data)
                            self.assertEqual(len(got),len(expected))
                            self.assertTrue(got==expected, 'decoded PCM differs from source')

                            if bits == 24:
                                self.assertTrue(any(n & 0xff00 for n, in struct.iter_unpack('=i', wide)))
                            got = sp.check_output([*args,'s32'],input=data)
                            self.assertEqual(len(got), len(wide))
                            self.assertTrue(got == wide, 'S32 output differs from left-aligned source')
