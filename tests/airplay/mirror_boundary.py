"""Offline HEVC boundary check. Pass --tv explicitly to run the same cases on an idle LG."""
import argparse
import hashlib
import ipaddress
import json
import socket
import subprocess
import tempfile
import time

from mirror_pattern import run, stream


def ffmpeg(*args, data=None):
    return subprocess.check_output(['ffmpeg', '-nostdin', '-v', 'error', *args], input=data)


def encode(height, fps, width=3200, *, pad_uhd=False):
    # Keep the marker geometry and colour cadence used by mirror_pattern.sample.
    filters = ('drawbox=x=0:y=ih*0.4:w=iw:h=ih*0.2:t=fill:color=black,'
               'drawbox=x=iw*0.08:y=ih*0.4:w=iw*0.04:h=ih*0.2:t=fill:color=lime,'
               'drawbox=x=iw*0.88:y=ih*0.4:w=iw*0.04:h=ih*0.2:t=fill:color=magenta,'
               'drawbox=x=iw/3:y=ih/3:w=iw/3:h=ih/3:t=fill:color=red,'
               "drawbox=x=iw/3:y=ih/3:w=iw/3:h=ih/3:t=fill:color=blue:enable='gte(mod(t,5),2.5)'")
    if pad_uhd:
        filters += ',pad=3840:2160:0:(oh-ih)/2:black'
    return ffmpeg('-f', 'lavfi', '-i', f'testsrc2=size={width}x{height}:rate={fps}',
                  '-t', '14', '-vf', filters, '-an', '-c:v', 'libx265', '-preset', 'ultrafast',
                  '-x265-params', 'log-level=error', '-tune', 'zerolatency', '-b:v', '6M',
                  '-maxrate', '7M', '-bufsize', '4M', '-g', str(fps), '-f', 'mpegts', 'pipe:1')


def check(data, visible, coded, fps):
    info = json.loads(subprocess.check_output([
        'ffprobe', '-v', 'error', '-select_streams', 'v:0', '-show_entries',
        'stream=codec_name,width,height,coded_width,coded_height,r_frame_rate,level',
        '-of', 'json', 'pipe:0'], input=data))['streams'][0]
    expected = dict(codec_name='hevc', width=3200, height=visible, coded_width=3200,
                    coded_height=coded, r_frame_rate=f'{fps}/1', level=153)
    if info != expected:
        raise RuntimeError(f'Unexpected encoder settings {info}, expected {expected}')
    slices = ffmpeg('-i', 'pipe:0', '-c:v', 'copy', '-bsf:v', 'filter_units=pass_types=0-31',
                    '-f', 'hevc', 'pipe:1', data=data)
    if not slices:
        raise RuntimeError('Missing HEVC slices')
    digest = hashlib.sha256(slices).hexdigest()
    print(f'3200x{visible} coded {coded} @ {fps}, slice SHA256 {digest}', flush=True)
    return digest


def cases():
    for visible, coded, fps in [(1472, 1472, 60), (1474, 1488, 60), (1474, 1488, 59)]:
        data = encode(visible, fps)
        digest = check(data, visible, coded, fps)
        if visible == 1474 and fps == 60:
            cropped = ffmpeg('-i', 'pipe:0', '-c:v', 'copy', '-bsf:v', 'hevc_metadata=crop_bottom=16',
                             '-f', 'mpegts', 'pipe:1', data=data)
            if check(cropped, 1472, coded, fps) != digest:
                raise RuntimeError('Crop test changed picture data')
            yield 'crop-only', cropped, fps, 1472
        yield f'original-{visible}-{fps}', data, fps, visible


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--tv', type=ipaddress.IPv4Address)
    args = cli.parse_args()
    fixtures = list(cases())
    if not args.tv:
        print('Offline checks passed')
        return
    tv = str(args.tv)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as route:
        route.connect((tv, 5035))
        host = route.getsockname()[0]
    queue = "grep -i ':13AB ' /proc/net/udp || true"
    failures = []
    for name, data, fps, height in fixtures:
        print('Testing', name, flush=True)
        for _ in range(6):
            if not run.ssh(tv, queue):
                break
            time.sleep(1)
        with tempfile.TemporaryFile() as fixture:
            fixture.write(data)
            fixture.seek(0)
            try:
                # Fixed launch geometry leaves the HEVC crop as the only size hint that changes.
                stream(tv, host, queue, fps, True, False, fixture, '3840x2160', f'3200x{height}')
            except SystemExit as error:
                if str(error) not in ('Horizontal scaling unverified', 'Motion unverified'):
                    raise
                failures.append((name, str(error)))
                print(name, error)
    if failures:
        raise SystemExit(f'Unverified cases {failures}')


if __name__ == '__main__':
    main()
