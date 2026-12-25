"""Local codec smoke tests and HEVC timing experiment. No TV access."""
import argparse
import datetime
import hashlib
import json
from pathlib import Path
import subprocess
import time

SIZES = [(896,1944), (1920,1080), (2304,1060), (2560,1440), (2732,2048),
         (2880,1800), (3072,1414), (3200,1472), (3200,1474), (3456,1590),
         (3456,1944), (3840,1768), (3840,2160)]
CODECS = {'hevc': ['libx265','-preset','ultrafast','-x265-params','log-level=error:pools=4'],
          'h264': ['libx264','-preset','ultrafast'],
          'vp9': ['libvpx-vp9','-deadline','realtime','-cpu-used','8','-row-mt','1']}


def timing(width, height, fps):
    # Estimated default progressive MVOP timing for wide, zero-offset sources.
    # Excludes rotation, fixed vertical totals and special output modes.
    if width <= 720 or height < 576 or fps <= 0:
        raise ValueError('Outside the default wide-frame model')
    total = (((width+15)//16)*16+300)*(height+45)
    return dict(estimated_hz=total*fps, max_integer_fps_below_switch=320000000//total)


def launch(cmd, data=None):
    remaining = deadline - time.time()
    if remaining <= 0:
        raise TimeoutError('Time limit reached')
    return subprocess.check_output(cmd, input=data, timeout=min(remaining, 240))


def ff(*args, data=None):
    return launch(['ffmpeg','-nostdin','-v','error','-xerror',*args], data)


def probe(data):
    return json.loads(launch(['ffprobe','-v','error','-select_streams','v:0',
        '-show_entries','stream=codec_name,width,height,coded_width,coded_height:packet=pts,dts',
        '-of','json','pipe:0'], data))


def metadata_test(out):
    from mirror_boundary import encode, check
    source = encode(1474,60)
    digest = check(source,1474,1488,60)
    changed = ff('-i','pipe:0','-c:v','copy','-bsf:v',
                 'hevc_metadata=tick_rate=59/1:num_ticks_poc_diff_one=1',
                 '-f','mpegts','pipe:1',data=source)
    raw = ff('-i','pipe:0','-c:v','copy','-f','hevc','pipe:1',data=changed)
    rate = launch(['ffprobe','-v','error','-f','hevc','-show_entries','stream=r_frame_rate',
                   '-of','csv=p=0','pipe:0'],raw).strip()
    slices = ff('-i','pipe:0','-c:v','copy','-bsf:v','filter_units=pass_types=0-31',
                '-f','hevc','pipe:1',data=changed)
    if hashlib.sha256(slices).hexdigest()!=digest or rate!=b'59/1':
        raise ValueError(f'Unexpected picture change or elementary rate {rate!r}')
    for data in (source,changed):
        packets=probe(data)['packets']
        for key in ('pts','dts'):
            if len(packets)!=840 or any(p[key]-packets[0][key]!=1500*i for i,p in enumerate(packets)):
                raise ValueError(f'Unexpected {key} cadence')
    ff('-i','pipe:0','-f','null','-',data=changed)
    (out/'original60.ts').write_bytes(source)
    (out/'hint59-cadence60.ts').write_bytes(changed)
    return dict(slice_sha256=digest, elementary_fps=59, transport_fps=60, pictures=840)


def sample(codec,w,h,fps):
    frames=fps*2
    data=ff('-f','lavfi','-i',f'testsrc2=size={w}x{h}:rate={fps}','-frames:v',str(frames),
            '-c:v',*CODECS[codec],'-threads','4','-b:v','6M','-g',str(fps),
            '-f','webm' if codec=='vp9' else 'mpegts','pipe:1')
    info=probe(data)['streams'][0]
    if (info['codec_name'],info['width'],info['height'])!=(codec,w,h):
        raise ValueError(info)
    hashes=ff('-i','pipe:0','-threads','4','-fps_mode','passthrough','-f','framemd5','-',data=data)
    rows=[r for r in hashes.splitlines() if r and not r.startswith(b'#')]
    if len(rows)!=frames or len({r.split(b',')[-1] for r in rows})<2:
        raise ValueError(f'Expected {frames} moving frames, got {len(rows)}')
    result=dict(info,frames=frames,bytes=len(data))
    if codec=='hevc':
        result.update(timing(info['coded_width'],info['coded_height'],fps))
    return result


if __name__=='__main__':
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument('out',type=Path)
    cli.add_argument('--until',type=datetime.datetime.fromisoformat)
    cli.add_argument('--matrix-only',action='store_true')
    args=cli.parse_args()
    deadline=args.until.timestamp() if args.until else time.time()+7200
    args.out.mkdir(parents=True,exist_ok=False)
    failures=[]
    def record(name,fn,*params):
        try:
            row=dict(case=name,ok=True,**fn(*params))
        except Exception as exc:
            failures.append(name)
            row=dict(case=name,ok=False,error=str(exc))
        print(row,flush=True)
        with (args.out/'results.jsonl').open('a') as f:
            print(json.dumps(row),file=f)
    if not args.matrix_only:
        record('timing',metadata_test,args.out)
    for w,h in SIZES:
        for fps in (60,30):
            for codec in CODECS:
                if time.time()>=deadline:
                    raise SystemExit('Time limit reached, see partial results')
                record(f'{codec}-{w}x{h}-{fps}',sample,codec,w,h,fps)
    (args.out/'summary.json').write_text(json.dumps(dict(matrix_cases=len(SIZES)*6,
        failures=failures,finished=datetime.datetime.now().isoformat()),indent=2))
    raise SystemExit(int(bool(failures)))
