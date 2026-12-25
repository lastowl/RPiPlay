"""Isolate LG Miracast from the phone and receiver using a moving RTP test pattern."""
import argparse
import ipaddress
import json
import secrets
import socket
import subprocess
import tempfile
import time

import run
from mirror_clock import SSH


def marker_positions(rgb):
    # Expected centres are 10% and 90% across a 480-pixel sample.
    def locate(want):
        hits=[]
        for x in range(480):
            pixels=[rgb[3*(480*y+x):3*(480*y+x+1)] for y in range(8)]
            if sum(want(*v) for v in pixels)>=6:
                hits.append(x)
        return (min(hits)+max(hits))/2 if hits else None
    left=locate(lambda r,g,b: g>180 and max(r,b)<75)
    right=locate(lambda r,g,b: min(r,b)>180 and g<75)
    return left,right


def expected_markers(size):
    width,height = map(int,size.split('x'))
    # Narrower sources are centred with side bars on the 16:9 panel.
    span = min(480,270*width/height)
    return 240-span*.4,240+span*.4


def active_rows(gray):
    if len(gray) != 480 * 270:
        raise ValueError('Expected 480x270 luma sample')
    rows = [y for y in range(270) if sum(gray[y*480:(y+1)*480]) > 32*480]
    return (rows[0], rows[-1]) if rows else (None, None)


def sample(tv, geometry=None, *, managed=False, check_rows=False):
    path='/tmp/rpiplay-test-'+secrets.token_hex(12)+'.jpg'
    command=f"""set -e
luna-send -n 1 -w 3000 luna://com.webos.applicationManager/getForegroundAppInfo '{{}}' </dev/null |grep -Fq '"appId":"com.rpiplay.airplay"'
{'! ' if managed else ''}grep -iq ':13AB ' /proc/net/udp
test ! -e {path}
trap 'rm -f {path}' EXIT
luna-send -n 1 -w 5000 luna://com.webos.service.tv.capture/executeOneShot '{{"method":"SCREEN","format":"JPEG","width":1920,"height":1080,"path":"{path}"}}' </dev/null >/dev/null
sleep 1
cat {path}"""
    jpg=subprocess.check_output(SSH+['root@'+tv,command],timeout=10)
    row_mismatch = False
    if check_rows:
        gray = subprocess.check_output(['ffmpeg', '-v', 'error', '-i', 'pipe:0',
                    '-vf', 'scale=480:270', '-pix_fmt', 'gray', '-f', 'rawvideo', '-'], input=jpg)
        first, last = active_rows(gray)
        print('Active rows', first, last, 'of 270', flush=True)
        width, height = map(int, geometry.split('x'))
        margin = max(0, (270 - 480 * height / width) / 2)
        if first is None or abs(first - margin) > 3 or abs(last - (269 - margin)) > 3:
            row_mismatch = True
    if geometry:
        strip=subprocess.check_output(['ffmpeg','-v','error','-i','pipe:0','-vf','crop=1920:32,scale=480:8',
                                      '-pix_fmt','rgb24','-f','rawvideo','-'],input=jpg)
        left,right=marker_positions(strip)
        a,b=expected_markers(geometry)
        print('Marker centres',left,right,'expected',a,b)
        if row_mismatch or left is None or right is None or abs(left-a)>6 or abs(right-b)>6:
            return 'misaligned'
    rgb=subprocess.check_output(['ffmpeg','-v','error','-i','pipe:0','-vf','crop=64:64,scale=1:1','-pix_fmt','rgb24','-f','rawvideo','-'],input=jpg)
    r,g,b = rgb
    return 'red' if r>180 and max(g,b)<60 else 'blue' if b>180 and max(r,g)<60 else 'other'


def app(tv, method, **params):
    payload = dict(id='com.rpiplay.airplay')
    if params:
        payload['params'] = params
    reply = run.ssh(tv, "luna-send -n 1 -w 4000 luna://com.webos.applicationManager/"
                    + method + " '" + json.dumps(payload) + "' </dev/null")
    if not json.loads(reply).get('returnValue'):
        raise RuntimeError(reply)


def pattern(tv, fps, audio, level52, tick_rate, hevc, uhd, dimensions, exact, hevc51=False):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as route:
        route.connect((tv, 5035))
        host = route.getsockname()[0]
    run.require_idle(tv, host)
    queue = "grep -i ':13AB ' /proc/net/udp || true"
    # Closing the previous LG player can take a few seconds to release its socket.
    for attempt in range(6):
        if not run.ssh(tv, queue):
            break
        time.sleep(1)
    else:
        raise RuntimeError('UDP 5035 already in use')
    sound = (['-f', 'lavfi', '-i', 'anullsrc=r=48000:cl=stereo', '-c:a', 'aac']
             if audio else ['-an'])
    box = 'drawbox=x=iw/3:y=ih/3:w=iw/3:h=ih/3:t=fill:color='
    guides = ('drawbox=x=0:y=ih*0.4:w=iw:h=ih*0.2:t=fill:color=black,'
              'drawbox=x=iw*0.08:y=ih*0.4:w=iw*0.04:h=ih*0.2:t=fill:color=lime,'
              'drawbox=x=iw*0.88:y=ih*0.4:w=iw*0.04:h=ih*0.2:t=fill:color=magenta,')
    metadata = ['level=5.2'] if level52 else []
    if tick_rate:
        metadata.append(f'tick_rate={tick_rate}')
    if hevc51:
        metadata.append('level=5.1')
    filter_name = 'hevc_metadata=' if hevc else 'h264_metadata='
    encoder = (['-c:v', 'libx265', '-preset', 'ultrafast', '-x265-params', 'log-level=error']
               if hevc else ['-c:v', 'libx264', '-preset', 'veryfast', '-profile:v', 'high'])
    size = '3840x2160' if uhd else dimensions
    cmd = ['ffmpeg', '-nostdin', '-v', 'error', '-f', 'lavfi',
           '-i', f'testsrc2=size={size}:rate={fps}', *sound, '-t', '14',
           '-vf', guides + box + 'red,' + box + "blue:enable='gte(mod(t,5),2.5)'",
           *encoder, '-tune', 'zerolatency', '-b:v', '6M', '-maxrate', '7M', '-bufsize', '4M',
           '-g', str(fps),
           *(['-bsf:v', filter_name + ':'.join(metadata)] if metadata else []),
           '-f', 'mpegts', 'pipe:1']
    # Encode before launch so host encoding speed cannot throttle the 60 fps test.
    with tempfile.TemporaryFile() as fixture:
        subprocess.run(cmd, stdout=fixture, check=True)
        fixture.seek(0)
        info = json.loads(subprocess.check_output(['ffprobe', '-v', 'error', '-select_streams', 'v:0',
                    '-show_entries', 'stream=codec_name,width,height,r_frame_rate,level',
                    '-of', 'json', 'pipe:0'], stdin=fixture))['streams'][0]
        print('Encoded stream', info)
        if hevc51 and info.get('level') != 153:
            raise RuntimeError('Expected HEVC level 5.1')
        fixture.seek(0)
        stream(tv, host, queue, fps, hevc, audio, fixture, size if exact else '3840x2160', size)


def stream(tv, host, queue, fps, hevc, audio, fixture, size, source_size, *, check_rows=False):
    run.require_idle(tv, host)
    if run.ssh(tv, queue):
        raise RuntimeError('UDP 5035 already in use')
    cmd = ['ffmpeg', '-nostdin', '-v', 'error', '-re', '-f', 'mpegts', '-i', 'pipe:0',
           '-c', 'copy', '-f', 'rtp_mpegts', f'rtp://{tv}:5035?pkt_size=1328']
    colors = []
    app(tv, 'launch', udpPort=5035, width=int(size.split("x")[0]), height=int(size.split("x")[1]), framerate=fps,
        mirrorCodec='H265' if hevc else 'H264', audioCodec='AAC' if audio else 'none')
    try:
        time.sleep(2)
        if not run.ssh(tv, queue):
            raise RuntimeError('Missing LG RTP socket')
        with subprocess.Popen(cmd, stdin=fixture) as proc:
            for _ in range(5):
                time.sleep(1.15)
                colors.append(sample(tv, geometry=source_size, check_rows=check_rows))
                print(colors[-1], run.ssh(tv, queue))
            if proc.wait():
                raise RuntimeError('ffmpeg failed')
    finally:
        run.require_idle(tv, host)
        app(tv, 'closeByAppId')
    if 'misaligned' in colors[1:]:
        raise SystemExit('Horizontal scaling unverified')
    if not {'red', 'blue'}.issubset(colors):
        raise SystemExit('Motion unverified')
    print('PASS observed both pattern colors', colors)


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--tv', required=True, type=ipaddress.IPv4Address)
    cli.add_argument('--fps', type=int, choices=(30, 60), default=30)
    cli.add_argument('--aac', action='store_true')
    cli.add_argument('--level52', action='store_true', help='Signal H.264 level 5.2 at 30 fps')
    cli.add_argument('--tick-rate', type=int, choices=(60,120), help='Override AVC VUI clock only')
    cli.add_argument('--hevc', action='store_true', help='Send HEVC in the transport stream')
    cli.add_argument('--uhd', action='store_true', help='Use full 3840x2160')
    cli.add_argument('--exact', action='store_true', help='Match launch dimensions to stream')
    cli.add_argument('--size', default='3456x1590', choices=['1920x1080','3456x1590','3456x1944','3456x2160','3840x1766','3072x1414','3200x1472','3200x1474','2880x1326','2304x1060'])
    cli.add_argument('--hevc51', action='store_true', help='Signal HEVC level 5.1 without changing the coded pictures')
    args = cli.parse_args()
    if args.hevc51 and not args.hevc:
        cli.error('--hevc51 requires --hevc')
    if args.hevc and (args.tick_rate or args.level52):
        cli.error('AVC timing overrides require H.264')
    pattern(str(args.tv), args.fps, args.aac, args.level52, args.tick_rate, args.hevc, args.uhd, args.size, args.exact, args.hevc51)
