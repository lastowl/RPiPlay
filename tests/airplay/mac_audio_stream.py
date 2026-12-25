"""Play a silent local ALAC file and require receiver-side evidence of audio."""
import argparse
import ipaddress
from pathlib import Path
import re
import subprocess as sp
import tempfile
import time

import buffered_offer
import quicktime
import route


FORMATS = {1 << (18+i): fmt for i, fmt in enumerate((
    'ALAC 44100/16', 'ALAC 44100/24', 'ALAC 48000/16', 'ALAC 48000/24',
    'AAC-LC 44100', 'AAC-LC 48000'))}


def output(rows):
    """Match each first positive write to this stream's own SETUP and format."""
    stream = fmt = None
    for row in rows:
        label, _, msg = row.partition(' — ')
        if label.endswith(' request') or label in ('timing negotiation', 'player closed',
                                                     'real-time totals', 'rejected audio format'):
            stream, fmt = label, None
        elif stream == 'buffered audio request':
            if label == 'buffered format':
                fmt = FORMATS.get(int(msg.split('format=')[1].split()[0]))
            elif label == 'buffered output':
                if 'stopped' in msg:
                    stream = fmt = None
                elif fmt and re.search(r'(playing|resumed) written=[1-9]\d* ', msg):
                    yield '103 ' + fmt
                    fmt = None
        elif stream == 'real-time audio request':
            if label == 'real-time ALAC':
                rate, bits = re.search(r'rate=(\d+) bits=(\d+)', msg).groups()
                fmt = 'ALAC ' + rate + '/' + bits
            elif fmt and label == 'real-time output' and re.search(r'write [1-9]\d* frames', msg):
                yield '96 ' + fmt
                fmt = None


def exercise(tv, rate, bits, require_alac=False):
    name, (_, _, masks) = buffered_offer.read_offer(tv)
    print('Source ALAC', rate, bits, 'buffered offer', [hex(m) for m in masks])
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp)/'AVPlayerProbe'
        clip = Path(tmp)/'silence.m4a'
        sp.run(['swiftc', Path(__file__).with_name('AVPlayerProbe.swift'), '-o', binary],
               check=True, timeout=30)
        sp.run(['ffmpeg', '-v', 'error', '-f', 'lavfi', '-i', f'anullsrc=r={rate}:cl=stereo',
                '-t', '90', '-c:a', 'alac', '-sample_fmt', 's16p' if bits == 16 else 's32p',
                clip], check=True, timeout=10)
        offset = route.cursor(tv)
        with sp.Popen([binary, clip.as_uri(), '--stream-audio']) as sender:
            try:
                time.sleep(4)
                quicktime.pick(name, 'RPiPlay AVPlayer probe', 'AVPlayerProbe')
                if sender.wait(timeout=26):
                    raise RuntimeError('Playback probe failed')
            finally:
                if sender.poll() is None:
                    sender.terminate()
        time.sleep(1)
        _, rows = route.events(tv, offset)
        for row in rows:
            print(row)
        results = list(output(rows))
        if not results:
            raise RuntimeError('No matching SETUP, negotiated codec and positive audio write')
        print('Receiver output', results)
        if require_alac and any(' ALAC ' not in result for result in results):
            raise RuntimeError('Sender did not consistently deliver ALAC')


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('tv', type=ipaddress.IPv4Address)
    cli.add_argument('--rate', type=int, choices=(44100,48000), default=44100)
    cli.add_argument('--bits', type=int, choices=(16,24), default=16)
    cli.add_argument('--require-alac', action='store_true')
    args = cli.parse_args()
    exercise(str(args.tv), args.rate, args.bits, args.require_alac)
