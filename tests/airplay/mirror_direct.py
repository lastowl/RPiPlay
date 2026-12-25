"""Generate a short, silent Annex B fixture for mirror-direct. No TV access."""
import argparse
import json
from pathlib import Path
import struct
import subprocess
import tempfile


def fixture(codec, fps, size, path):
    encoder = (['libx265', '-x265-params', 'log-level=error:pools=4:repeat-headers=1']
               if codec == 'hevc' else ['libx264', '-x264-params', 'repeat-headers=1'])
    with tempfile.TemporaryDirectory() as work:
        raw = Path(work) / ('pattern.' + codec)
        frames = 3 * fps
        guides = ('drawbox=x=0:y=ih*0.4:w=iw:h=ih*0.2:t=fill:color=black,'
                  'drawbox=x=iw*0.08:y=ih*0.4:w=iw*0.04:h=ih*0.2:t=fill:color=lime,'
                  'drawbox=x=iw*0.88:y=ih*0.4:w=iw*0.04:h=ih*0.2:t=fill:color=magenta,'
                  'drawbox=x=iw/3:y=ih/3:w=iw/3:h=ih/3:t=fill:color=red,'
                  "drawbox=x=iw/3:y=ih/3:w=iw/3:h=ih/3:t=fill:color=blue:enable='gte(t,1.5)'")
        subprocess.run(['ffmpeg', '-nostdin', '-v', 'error', '-f', 'lavfi',
                        '-i', f'testsrc2=size={size}:rate={fps}', '-frames:v', str(frames), '-vf', guides,
                        '-c:v', *encoder, '-tune', 'zerolatency', '-preset', 'ultrafast',
                        '-bf', '0', '-g', str(fps), '-b:v', '6M', '-f', codec, raw], check=True)
        packets = json.loads(subprocess.check_output([
            'ffprobe', '-v', 'error', '-show_entries', 'packet=pos,size,flags',
            '-of', 'json', raw]))['packets']
        if len(packets) != frames or 'K' not in packets[0]['flags']:
            raise ValueError('Need a complete fixture starting on a keyframe')
        data = raw.read_bytes()
        output = bytearray()
        offset = 0
        for pkt in packets:
            n = int(pkt['size'])
            if int(pkt['pos']) != offset or not 4 <= n <= 4 * 1024 * 1024:
                raise ValueError('Invalid access unit')
            output.extend(struct.pack('>I', n))
            output.extend(data[offset:offset+n])
            offset += n
        if offset != len(data):
            raise ValueError('Incomplete access units')
        with path.open('xb') as f:
            f.write(output)


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('codec', choices=['h264', 'hevc'])
    cli.add_argument('fps', type=int, choices=[30, 60])
    cli.add_argument('size', choices=['320x180', '1920x1080', '3072x1414', '3200x1472',
                                     '3200x1474', '3456x1590', '3840x1768', '3840x2160'])
    cli.add_argument('output', type=Path)
    args = cli.parse_args()
    fixture(args.codec, args.fps, args.size, args.output)
