"""Decode raw AAC-LC access units and exercise PCM conversion using the bundled FDK."""
from array import array
import json
import math
import os
import shlex
from test_buffered_audio import WRAP
from test_buffered_alac import scheduled_fixtures, fixture as alac_fixture
from pathlib import Path
import subprocess as sp
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
FDK = ROOT / 'renderers/fdk-aac'


def build(folder):
    # An optional prebuilt archive avoids rebuilding FDK during development.
    archive = os.environ.get('RPIPLAY_FDK_ARCHIVE')
    if not archive:
        build_dir = folder/'fdk'
        sp.run(['cmake', '-S', FDK, '-B', build_dir, '-DCMAKE_POLICY_VERSION_MINIMUM=3.5',
                '-DBUILD_SHARED_LIBS=OFF', '-DCMAKE_BUILD_TYPE=Release'],
               check=True, stdout=sp.DEVNULL)
        sp.run(['cmake', '--build', build_dir, '--parallel', '4'], check=True, stdout=sp.DEVNULL)
        archive = build_dir/'libfdk-aac.a'
    include = [s for d in FDK.glob('lib*/include') for s in ('-isystem', d)]
    objects = []
    for index, source in enumerate(['webos-build/buffered_decode.c','tests/airplay/buffered_decode.c',
                                    'webos-build/live_audio.c','tests/airplay/live_audio.c']):
        obj = folder/f'{index}.o'
        sp.run(['cc', '-std=c99', '-Wall', '-Wextra', '-Werror', '-D_GNU_SOURCE', '-Iwebos-build', '-Ilib',
                *include, '-c', source, '-o', obj], cwd=ROOT, check=True)
        objects.append(obj)
    exe = folder/'decode'
    sp.run(['c++', *objects[:2], archive, '-o', exe], check=True)
    # Reuse the same FDK build for the combined TCP session and scheduler.
    packages = ['libplist-2.0', 'openssl', 'libavcodec', 'libavutil']
    def flags(option):
        return shlex.split(sp.check_output(['pkg-config', option, *packages], text=True))
    sources = ['tests/airplay/buffered_session.c', 'lib/buffered_session.c',
               'lib/buffered_control.c', 'lib/audio_metadata.c', 'lib/buffered_audio.c',
               'lib/crypto.c', 'lib/utils.c', 'webos-build/buffered_player.c',
               'webos-build/buffered_output.c', 'webos-build/buffered_alac.c']
    objs = [objects[0]]
    cflags = flags('--cflags')
    live = []
    for source in ('webos-build/live_audio.c', 'tests/airplay/live_audio.c', 'webos-build/buffered_alac.c'):
        live.append(folder/f'live-{len(live)}.o')
        sp.run(['cc','-std=gnu99','-Wall','-Wextra','-Werror','-Ilib','-Iwebos-build','-DRPIPLAY_WITH_ALAC',
                *include,*cflags,'-c',source,'-o',live[-1]], cwd=ROOT, check=True)
    sp.run(['c++', *live, archive, *flags('--libs'), '-o', folder/'live'], check=True)
    objs.append(live[0])
    for source in sources:
        obj = folder/f'player-{len(objs)}.o'
        sp.run(['cc','-std=gnu99','-Wno-deprecated-declarations','-Ilib','-Iwebos-build',
                '-DTEST_PLAYER','-DRPIPLAY_WITH_ALAC',*cflags,'-c',source,'-o',obj],
               cwd=ROOT, check=True)
        objs.append(obj)
    sp.run(['c++', *objs, archive, *flags('--libs'), '-pthread', '-o', folder/'player'], check=True)
    # The same decoder behind the real-time player, for classic AAC and PCM.
    objs = [objects[0], objects[2]]
    for source in ('tests/airplay/classic_codecs.c', 'webos-build/realtime_music.c',
                   'webos-build/buffered_alac.c'):
        obj = folder/f'classic-{len(objs)}.o'
        sp.run(['cc','-std=gnu99','-Wall','-Wextra','-Werror','-Ilib','-Iwebos-build',*cflags,
                '-c',source,'-o',obj], cwd=ROOT, check=True)
        objs.append(obj)
    sp.run(['c++', *objs, archive, *flags('--libs'), '-o', folder/'classic'], check=True)
    return exe


def fixture(folder, rate, silent=False, seconds=2):
    clip = folder/f'{rate}.mov'
    sp.run(['ffmpeg', '-v', 'error', '-f', 'lavfi', '-i',
            f'anullsrc=r={rate}:cl=stereo:d={seconds}' if silent else f'aevalsrc=0.25*sin(2*PI*440*t)|0.25*sin(2*PI*880*t):s={rate}:d=0.5',
            '-c:a', 'aac', '-profile:a', 'aac_low', '-b:a', '192k', clip], check=True)
    packets = json.loads(sp.check_output(['ffprobe', '-v', 'error', '-show_entries',
        'packet=pos,size', '-of', 'json', clip]))['packets']
    raw = clip.read_bytes()
    frames = [raw[int(p['pos']):int(p['pos'])+int(p['size'])] for p in packets]
    return b''.join(len(f).to_bytes(2,'big')+f for f in frames), len(frames)


def check_levels(source, output, rate, wide):
    kind = 'i' if wide else 'h'
    original, actual = array(kind, source), array(kind, output)
    assert len(original) == len(actual) and len(original) > 9000
    ramp = rate // 200
    for index, (before, after) in enumerate(zip(original, actual)):
        frame = index // 2
        if frame < 3072:
            expected = int(before * 0.1)
        elif frame < 4096:
            expected = 0
        elif frame < 4096 + ramp:
            expected = int(before * ((frame-4095)/ramp))
        else:
            expected = before
        tolerance = int(frame < 3072 or 4096 <= frame < 4096+ramp)
        if abs(after-expected) > tolerance:
            raise AssertionError(f'volume mismatch sample {index}: {after} vs {expected}')


class BufferedDecode(unittest.TestCase):
    def test_stereo(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            exe = build(folder)
            print(sp.run([folder/'live'], check=True, capture_output=True, text=True, timeout=50).stdout.strip())
            for rate in (44100, 48000):
                with self.subTest(rate=rate):
                    data, count = fixture(folder, rate)
                    pcm = array('h', sp.check_output([exe, str(rate)], input=data))
                    if rate == 44100:
                        for header in '01':
                            self.assertTrue(sp.check_output([folder/'classic','aac',header],input=data) ==
                                            pcm.tobytes(), 'classic AAC differs from FDK')
                        swapped = array('h', pcm)
                        swapped.byteswap()
                        raw = swapped.tobytes()
                        chunks = [raw[i:i+1408] for i in range(0,len(raw),1408)]
                        sent = b''.join(len(c).to_bytes(2,'big')+c for c in chunks)
                        self.assertTrue(sp.check_output([folder/'classic','pcm','0'],input=sent) ==
                                        pcm.tobytes(), 'classic PCM changed')
                    wire = sp.check_output(['node','-e',WRAP],input=data)
                    bit = 22 if rate == 44100 else 23
                    got = sp.check_output([folder/'player','play',str(bit),'1024'],input=wire,timeout=12)
                    self.assertTrue(got == pcm.tobytes(), 'scheduled AAC differs from FDK')
                    levels = sp.check_output([folder/'player','levels',str(bit),'1024'],input=wire,timeout=12)
                    check_levels(got,levels,rate,False)
                    # A flush must discard the first two packets and the decoder history.
                    tail = data
                    for _ in range(2):
                        tail = tail[2 + int.from_bytes(tail[:2], 'big'):]
                    expected = sp.check_output([exe, str(rate)], input=tail)
                    flushed = sp.check_output([folder/'player', 'play-flush', str(bit), '1024'],
                                              input=wire, timeout=12)
                    self.assertEqual(len(flushed), (count - 2) * 1024 * 4)
                    self.assertTrue(flushed == expected, 'flushed AAC differs from fresh FDK')
                    self.assertEqual(len(pcm), count * 2048)
                    for channel, tone in enumerate([440, 880]):
                        samples = pcm[8192+channel:-4096:2]
                        crossings = sum(x < 0 <= y for x,y in zip(samples, samples[1:]))
                        self.assertAlmostEqual(crossings*rate/len(samples), tone, delta=5)
                        rms = math.sqrt(sum(x*x for x in samples)/len(samples))
                        self.assertTrue(4000 < rms < 7000, rms)

                # Up to 63 packets in a row may be undecodable. A 64th ends playback.
                gaps = folder/f'gaps-{rate}'
                gaps.mkdir()
                spf, data, expected = list(scheduled_fixtures(gaps, rate, 24))[1]
                junk, bit = b'\0\6' + b'\xff'*6, 19 if rate == 44100 else 21
                first = 2 + int.from_bytes(data[:2], 'big')
                for name, sent, good in [('start', junk + data, True),
                                         ('longest', data[:first] + junk*63 + data[first:], True),
                                         ('broken', data[:first] + junk*64 + data[first:], False)]:
                    with self.subTest(rate=rate, undecodable=name):
                        wire = sp.check_output(['node', '-e', WRAP, str(spf)], input=sent)
                        run = sp.run([folder/'player', 'play', str(bit), str(spf)], input=wire,
                                     capture_output=True, timeout=12)
                        self.assertEqual(run.stderr.count(b'skipping undecodable packet bytes=6'), 1)
                        self.assertEqual(run.returncode == 0, good, run.stderr)
                        if good:
                            self.assertTrue(run.stdout == expected, 'audio around the gap changed')

                # Music can change codec, and with it the rate, without a new SETUP.
                def packets(data):
                    n = 0
                    while data:
                        data, n = data[2 + int.from_bytes(data[:2], 'big'):], n + 1
                    return n
                def widened(pcm):
                    return array('i', [x << 16 for x in array('h', pcm)]).tobytes()
                mixed = folder/f'mixed-{rate}'
                mixed.mkdir()
                spf, sound = 352, bytearray()
                lossless, _ = alac_fixture(mixed, rate, 24, spf, expected_s32=sound)
                n = packets(lossless)
                for aac_rate in (44100, 48000):
                    aac, count = fixture(mixed, aac_rate)
                    heard = sp.check_output([exe, str(aac_rate)], input=aac)
                    aac_bit = 22 if aac_rate == 44100 else 23
                    runs = f'{bit}:{n}:0,{aac_bit}:{count}:100000,{bit}:{n}:300000'
                    with self.subTest(rate=rate, change_to=aac_rate):
                        wire = sp.check_output(['node', '-e', WRAP, str(spf), runs], input=lossless + aac + lossless)
                        got = sp.check_output([folder/'player', 'play', str(bit), str(spf)], input=wire, timeout=12)
                        self.assertTrue(got == bytes(sound) + widened(heard) + bytes(sound))

                for bits in (16, 24):
                    bit = (18 if rate == 44100 else 20) + (bits == 24)
                    for spf, data, expected in scheduled_fixtures(folder, rate, bits):
                        wire = sp.check_output(['node', '-e', WRAP, str(spf)], input=data)
                        if spf == 4096:
                            levels = sp.check_output([folder/'player','levels',str(bit),str(spf)],input=wire,timeout=12)
                            check_levels(expected,levels,rate,bits==24)
                        for mode, offset in [('play', 0), ('play-flush', 2 * spf * (8 if bits == 24 else 4))]:
                            with self.subTest(rate=rate, bits=bits, spf=spf, mode=mode):
                                got = sp.check_output([folder/'player', mode, str(bit), str(spf)],
                                                      input=wire, timeout=12)
                                self.assertEqual(len(got), len(expected) - offset)
                                self.assertTrue(got == expected[offset:], 'scheduled ALAC differs from source')
