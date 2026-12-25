"""Exercise the type 103 TCP reader with real codec packets in synthetic envelopes."""
from itertools import product
import json
from pathlib import Path
import shlex
import subprocess as sp
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
WRAP = """
const crypto = require('crypto'), input = require('fs').readFileSync(0);
const spf = Number(process.argv[1] || 1024);
let pos = 0, seq = 0xfffffe, index = 0;
while (pos < input.length) {
    const n = input.readUInt16BE(pos);
    const h = Buffer.alloc(14), iv = Buffer.alloc(12);
    h.writeUInt16BE(n+38);
    h[2] = 128;
    h.writeUIntBE(seq++ & 0xffffff, 3, 3);
    h.writeUInt32BE((0xffffff00 + index*spf) >>> 0, 6);
    h.writeUInt32BE(456,10);
    if (process.argv[2]) {  // "format:packets:rtp" for each run of packets
        let left = index;
        for (const [format,count,rtp] of process.argv[2].split(',').map(x => x.split(':').map(Number))) {
            if (left >= count) { left -= count; continue; }
            h.writeUInt32BE((0xffffff00 + rtp + left*(format < 22 ? 352 : 1024)) >>> 0, 6);
            h.writeUInt32BE((format << 24) >>> 0, 10);
            break;
        }
    }
    iv.writeUInt32LE(++index, 4);
    const c = crypto.createCipheriv('chacha20-poly1305',Buffer.alloc(32,7),iv,{authTagLength:16});
    c.setAAD(h.subarray(6));
    process.stdout.write(Buffer.concat([h,c.update(input.subarray(pos+2,pos+2+n)),
        c.final(),c.getAuthTag(),iv.subarray(4)]));
    pos += n+2;
}
"""


class BufferedAudio(unittest.TestCase):
    def test_media(self):
        with tempfile.TemporaryDirectory() as temp:
            exe = Path(temp)/'buffered'
            flags = shlex.split(sp.check_output(['pkg-config','--cflags','--libs','openssl'], text=True))
            sp.run(['cc','-std=gnu99','-Wno-deprecated-declarations','-Ilib',
                    'tests/airplay/buffered_audio.c','lib/buffered_audio.c','lib/crypto.c',
                    'lib/utils.c',*flags,'-o',exe], cwd=ROOT, check=True)
            codecs = ('alac', 'aac', 'pcm_s16le', 'pcm_s16be', 'pcm_s24le', 'pcm_s24be')
            for rate, codec in product((44100, 48000), codecs):
                with self.subTest(rate=rate, codec=codec):
                    clip = Path(temp)/f'{rate}-{codec}.mov'
                    sp.run(['ffmpeg','-v','error','-f','lavfi','-i',
                            f'sine=frequency=440:sample_rate={rate}:duration=0.5','-ac','2',
                            '-c:a',codec,clip],check=True)
                    packets = json.loads(sp.check_output(['ffprobe','-v','error','-show_entries',
                        'packet=pos,size','-of','json',clip]))['packets']
                    raw = clip.read_bytes()
                    frames = [raw[int(p['pos']):int(p['pos'])+int(p['size'])] for p in packets]
                    self.assertGreater(len(frames),3)
                    clear = b''.join(len(f).to_bytes(2,'big')+f for f in frames)
                    spf = 4096 if codec == 'alac' else 1024
                    wire = sp.check_output(['node','-e',WRAP,str(spf)],input=clear)
                    self.assertEqual(sp.check_output([exe],input=wire), b''.join(frames))
