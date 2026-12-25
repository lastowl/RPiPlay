"""Check clear 4K HEVC or VP9 via the direct AirPlay URL player, separately from Perch."""
import argparse
import ipaddress
import json
import socket
import subprocess
import tempfile
from pathlib import Path

import run


def generate(folder, fps=24, mirror_size=False):
    width,height = (3456,1590) if mirror_size else (3840,2160)
    codec = 'h264' if mirror_size else 'hevc'
    encoder = (['-c:v','libx264','-preset','veryfast','-tune','zerolatency',
                '-profile:v','high','-g',str(2*fps),'-sc_threshold','0'] if mirror_size else
               ['-c:v','libx265','-preset','ultrafast','-tag:v','hvc1',
                '-x265-params',f'log-level=error:keyint={2*fps}:min-keyint={2*fps}:scenecut=0'])

    def ffmpeg(*args):
        subprocess.run(['ffmpeg', '-v', 'error', '-nostdin', *args], cwd=folder, check=True)

    (folder/'ts').mkdir()
    ffmpeg('-f','lavfi','-i',f'testsrc2=size={width}x{height}:rate={fps}',
           '-f','lavfi','-i','sine=frequency=440:sample_rate=48000',
           '-t','8','-af','volume=0.1','-c:a','aac','-b:a','128k',
           *encoder,'-pix_fmt','yuv420p','-b:v','12M','-maxrate','16M','-bufsize','20M',
           '-movflags','+faststart','clip.mp4')
    ffmpeg('-i','clip.mp4','-c','copy','-bsf:v',codec+'_mp4toannexb',
           '-f','hls','-hls_time','2','-hls_playlist_type','vod','ts/index.m3u8')
    for case in ('mp4','ts'):
        path = folder/run.CASES[case]
        info = subprocess.check_output(['ffprobe','-v','error','-show_entries',
             'stream=codec_name,width,height,r_frame_rate','-of','json',path])
        tracks = json.loads(info)['streams']
        assert [s['codec_name'] for s in tracks] == [codec,'aac'], tracks
        assert (tracks[0]['width'],tracks[0]['height']) == (width,height)
        assert tracks[0]['r_frame_rate']==f'{fps}/1', tracks
        ffmpeg('-xerror','-i',str(path),'-f','null','-')
        print('Local decode PASS',case,tracks)


def generate_vp9(folder):
    """Copy the same VP9 pictures into MP4/AAC and WebM/Opus."""
    run.fixtures(folder, ['opus'], 2160)
    subprocess.run(['ffmpeg','-nostdin','-v','error','-i',run.CASES['opus'],
                    '-i','audio/index.m3u8','-map','0:v','-map','1:a','-c','copy',
                    '-movflags','+faststart','vp9.mp4'],cwd=folder,check=True)
    (folder/'vp9.mp4').replace(folder/run.CASES['mp4'])
    for case in ('mp4','opus'):
        path = folder/run.CASES[case]
        tracks = json.loads(subprocess.check_output(['ffprobe','-v','error','-show_entries',
            'stream=codec_name,width,height','-of','json',path]))['streams']
        assert [s['codec_name'] for s in tracks] == ['vp9','aac' if case=='mp4' else 'opus']
        assert (tracks[0]['width'],tracks[0]['height']) == (3840,2160)
        subprocess.run(['ffmpeg','-xerror','-v','error','-i',path,'-f','null','-'],check=True)
        print('Local decode PASS',case,tracks)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tv',type=ipaddress.IPv4Address)
    parser.add_argument('--vp9',action='store_true',help='Compare VP9 MP4/AAC and WebM/Opus')
    parser.add_argument('--case',choices=('mp4','ts','opus'),help='Test just this TV delivery format')
    parser.add_argument('--fps',type=int,choices=(24,30,60),default=24)
    parser.add_argument('--mirror-size',action='store_true',help='Use H.264 at iPhone landscape dimensions')
    args = parser.parse_args()
    if args.vp9 and (args.mirror_size or args.fps!=24):
        parser.error('VP9 uses its own fixed fixture')
    size = (3456,1590) if args.mirror_size else (3840,2160)
    cases = ('mp4','opus' if args.vp9 else 'ts')
    if args.case and args.case not in cases:
        parser.error('Use --vp9 with opus and omit it with ts')
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        if args.vp9:
            generate_vp9(folder)
        else:
            generate(folder,args.fps,args.mirror_size)
        if not args.tv:
            return
        args.tv, args.timeout = str(args.tv), 24
        with socket.create_connection((args.tv,7001),timeout=5) as sock:
            host = sock.getsockname()[0]
        failed = []
        for case in ([args.case] if args.case else cases):
            before = run.run_player_log(args.tv)
            result = run.playback(args,folder,case,7001,host)
            last = run.run_player_log(args.tv).rsplit('launching URL player: ',1)[-1]
            samples = [json.loads(line.split('decoder ',1)[1]) for line in last.splitlines()
                       if 'ms: decoder {' in line and last.splitlines()[0] not in before]
            uhd = [s['ms'] for s in samples if (s['width'],s['height'])==size]
            print(result, 'native size timestamps (ms)',uhd, 'last sample', samples[-1:] or 'none')
            if result['status']!='PASS' or len(uhd)<2 or max(uhd)-min(uhd)<3000:
                failed.append(case)
        if failed:
            raise SystemExit('No verified native size completion for ' + ', '.join(failed))


if __name__=='__main__':
    main()
