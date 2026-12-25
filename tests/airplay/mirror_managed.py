"""Compare the standalone HEVC fixtures through the registered LG video player."""
import argparse
import http.server
import ipaddress
import json
from pathlib import Path
import re
import secrets
import socket
import subprocess as sp
import tempfile
import threading
import time

import mirror_boundary
import mirror_direct
import mirror_pattern
import run


def unpack(path):
    data = bytearray()
    with path.open('rb') as f:
        for _ in range(180):
            header = f.read(4)
            n = int.from_bytes(header, 'big')
            if len(header) != 4 or not 4 <= n <= 4 * 1024 * 1024:
                raise ValueError('Bad frame length')
            frame = f.read(n)
            if len(frame) != n:
                raise ValueError('Short frame')
            data.extend(frame)
        if f.read(1):
            raise ValueError('Extra frames')
    return bytes(data)


def slices(data):
    return [nal for nal in re.split(rb'\x00\x00\x00?\x01', data)
            if nal and nal[0] < 64]


def prepare(folder, fixtures, height, tick=None, *, crop=False):
    if crop and (height != 2160 or tick):
        raise ValueError('Crop needs original UHD input')
    source = (fixtures or folder) / f'{height}.frames'
    if not fixtures:
        mirror_direct.fixture('hevc', 60, f'3840x{height}', source)
    raw = unpack(source)
    if crop:
        height = 1768
    mp4 = folder / f'{height}.mp4'
    timing = ['-bsf:v', f'hevc_metadata=tick_rate={tick}'] if tick else []
    if crop:
        timing = ['-bsf:v', 'hevc_metadata=crop_top=196:crop_bottom=196']
    sp.run(['ffmpeg', '-v', 'error', '-r', '60', '-f', 'hevc', '-i', '-',
            '-c:v', 'copy', *timing, '-tag:v', 'hvc1', '-movflags', '+faststart', mp4],
           input=raw * 5, check=True)
    stream = json.loads(sp.check_output([
        'ffprobe', '-v', 'error', '-show_entries',
        'stream=width,height,coded_height,avg_frame_rate,nb_frames', '-of', 'json', mp4]))['streams'][0]
    if (stream['width'], stream['height'], stream['avg_frame_rate'], stream['nb_frames']) != (
            3840, height, '60/1', '900'):
        raise ValueError(stream)
    if crop and stream['coded_height'] != 2160:
        raise ValueError(stream)
    check = sp.check_output(['ffmpeg', '-v', 'error', '-i', mp4, '-c:v', 'copy',
                             '-bsf:v', 'hevc_mp4toannexb', '-f', 'hevc', '-'])
    if not slices(raw) or slices(raw) * 5 != slices(check):
        raise ValueError('Encoded slices changed')
    print(stream, 'matching slices', flush=True)
    return mp4


class Media(run.Media):
    def stream(self, folder):
        self.send_response(200)
        self.send_header('Content-Type', 'video/mp2t')
        self.send_header('Connection', 'close')
        self.end_headers()
        if self.command != 'GET':
            return
        self.server.fetches.append('live.ts')
        self.connection.settimeout(3)
        with sp.Popen(['ffmpeg', '-nostdin', '-v', 'error', '-re', '-i', self.server.mp4,
                       '-c:v', 'copy', '-flush_packets', '1', '-f', 'mpegts', '-'],
                      stdout=sp.PIPE) as mux:
            try:
                while not self.server.stop.is_set() and (chunk := mux.stdout.read1(65536)):
                    self.wfile.write(chunk)
            except (ConnectionError, socket.timeout):
                pass
            finally:
                if mux.poll() is None:
                    mux.kill()


def idle(tv, host):
    run.require_idle(tv, host)
    if run.ssh(tv, "grep -i ':13AB ' /proc/net/udp || true"):
        raise RuntimeError('Miracast in use')


def test_player(tv, mp4, live, *, check_rows=False):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as route:
        route.connect((tv, 5035))
        host = route.getsockname()[0]
    idle(tv, host)
    path = '/' + secrets.token_hex(16) + ('.ts' if live else '.mp4')
    with http.server.ThreadingHTTPServer((host, 0), Media) as server:
        server.tv = tv
        server.mp4 = mp4
        server.files = {path: mp4.parent if live else mp4}
        server.fetches = []
        server.stop = threading.Event()
        url = f'http://{host}:{server.server_port}{path}'
        offset = int(run.ssh(tv, 'wc -c < /tmp/rpiplay.log'))
        threading.Thread(target=server.serve_forever, daemon=True).start()
        print('Live TS' if live else 'MP4', mp4.stem, flush=True)
        samples = []
        try:
            mirror_pattern.app(tv, 'launch', testFile=url)
            try:
                for _ in range(50):
                    if server.fetches:
                        break
                    time.sleep(.1)
                if server.fetches:
                    time.sleep(1)
                    for _ in range(7):
                        samples.append(mirror_pattern.sample(tv, '3840x' + mp4.stem, managed=True, check_rows=check_rows))
                        print(samples[-1], flush=True)
                trace = run.ssh(tv, f"tail -c +{offset+1} /tmp/rpiplay.log | grep 'ms: decoder ' | tail -2")
                print('GETs', len(server.fetches), trace, flush=True)
            finally:
                idle(tv, host)
                mirror_pattern.app(tv, 'closeByAppId')
        finally:
            server.stop.set()
            server.shutdown()
    return motion_confirmed(samples)


def test_rtp(tv, mp4, visible=None, width=3840):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as route:
        route.connect((tv, 5035))
        host = route.getsockname()[0]
    queue = "grep -i ':13AB ' /proc/net/udp || true"
    with tempfile.TemporaryFile() as fixture:
        sp.run(['ffmpeg', '-v', 'error', '-i', mp4, '-c', 'copy',
                '-f', 'mpegts', '-'], stdout=fixture, check=True)
        fixture.seek(0)
        mirror_pattern.stream(tv, host, queue, 60, True, False, fixture,
                              '3840x2160', f'{width}x' + (visible or mp4.stem), check_rows=True)


def uhd_pair(folder, padded=False):
    # Five-second colour cycle avoids aliasing with the ~3 s RTP sampling interval.
    data = mirror_boundary.encode(1768 if padded else 2160, 60, 3840, pad_uhd=padded)
    original = slices(mirror_boundary.ffmpeg('-i', '-', '-c', 'copy', '-f', 'hevc', '-', data=data))
    for height in ([2160] if padded else [2160, 1768]):
        clip = folder / f'{height}.mp4'
        crop = ['-bsf:v', 'hevc_metadata=crop_top=196:crop_bottom=196'] if height == 1768 else []
        sp.run(['ffmpeg', '-v', 'error', '-i', '-', '-c', 'copy', *crop, '-tag:v', 'hvc1',
                clip], input=data, check=True)
        raw = mirror_boundary.ffmpeg('-i', clip, '-c', 'copy', '-f', 'hevc', '-')
        if not original or original != slices(raw):
            raise ValueError('Encoded slices changed')
        info = json.loads(sp.check_output(['ffprobe', '-v', 'error', '-show_entries',
            'stream=width,height,coded_height,avg_frame_rate,nb_frames', '-of', 'json', clip]))['streams'][0]
        print(info, 'padded' if padded else 'crop comparison', flush=True)
        if info != dict(width=3840, height=height, coded_height=2160, avg_frame_rate='60/1', nb_frames='840'):
            raise ValueError(info)
        yield clip, '1768' if padded else str(height)


def motion_confirmed(samples):
    return len(samples) == 7 and set(samples[2:]) == {'red', 'blue'}


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--fixtures', type=Path, help='Directory with HEIGHT.frames from mirror_direct')
    cli.add_argument('--tv', type=ipaddress.IPv4Address, help='Omit for local validation only')
    cli.add_argument('--mode', choices=['mp4', 'live', 'both', 'rtp'], default='both')
    controls = cli.add_mutually_exclusive_group()
    controls.add_argument('--pad', action='store_true', help='Test real UHD padding with --mode rtp')
    controls.add_argument('--crop', action='store_true', help='Crop UHD to 1768 visible rows')
    controls.add_argument('--wide-tick', type=int, choices=[42, 60],
                     help='Only test 3840x1768 with explicit HEVC timing and 60 fps timestamps')
    args = cli.parse_args()
    if args.pad and args.mode != 'rtp':
        cli.error('--pad requires --mode rtp')
    if args.mode == 'rtp':
        if args.fixtures or not (args.crop or args.pad):
            cli.error('RTP generates fresh patterns and requires --crop or --pad without --fixtures')
        with tempfile.TemporaryDirectory() as tmp:
            for clip, visible in uhd_pair(Path(tmp), args.pad):
                if args.tv:
                    test_rtp(str(args.tv), clip, visible)
                    time.sleep(3)
        raise SystemExit(0)

    passed = True
    with tempfile.TemporaryDirectory() as tmp:
        heights = (2160,) if args.crop else (1768,) if args.wide_tick else (2160, 1768)
        for height in heights:
            clip = prepare(Path(tmp), args.fixtures, height, args.wide_tick, crop=args.crop)
            if args.tv:
                for mode in (['mp4', 'live'] if args.mode == 'both' else [args.mode]):
                    passed &= test_player(str(args.tv), clip, mode == 'live', check_rows=args.crop)
                    time.sleep(2)
    if not passed:
        raise SystemExit('Motion and width not confirmed in every case')
