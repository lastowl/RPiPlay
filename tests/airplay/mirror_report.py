"""Read clocks from saved LG samples and check mirror restarts and input cadence from logs."""
import argparse
from collections import defaultdict
from pathlib import Path
import re
import statistics
import subprocess
import sys


def windows(lines):
    rates=defaultdict(list)
    for line in lines:
        match=re.search(r'\[mirror-input\] (\d+x\d+) frames=(\d+) us=(\d+)',line)
        if match:
            size,frames,us=match.groups()
            if int(us)>0:
                rates[size].append((int(frames),int(us)))
    for size,items in rates.items():
        duration=sum(t for _,t in items)/1e6
        count=sum(n for n,_ in items)
        print(size,count,'frames',round(duration,3),'seconds',round(count/duration,2),'fps')


def rotation(lines):
    """Check a single HEVC session through the post-cache rotation."""
    size = target = None
    expired = restarted = picture = False
    for line in lines:
        if 'old pipeline gone' in line:
            size = target = None
            expired = restarted = picture = False
        if 'GOP cache full' in line:
            expired = True
        config = re.search(r'HEVC (\d+x\d+) profile=', line)
        if config and config[1] != size:
            target = config[1] if size and expired else None
            size = config[1]
            expired = restarted = picture = False
        if not target:
            continue
        if 'restarting TV pipeline' in line:
            restarted = True
            picture = False
        if restarted and re.search(r'picture \d+ ms after replay', line):
            picture = True
        if picture and f'[mirror-input] {target} frames=' in line:
            return target
    raise ValueError('Missing post-cache HEVC rotation, decoder restart or subsequent frames')


def digits(path,roi,pattern):
    # OCR only the clock, excluding phone UI. Reject ambiguous results.
    png=subprocess.check_output(['ffmpeg','-loglevel','error','-i',str(path),
        '-vf',f'crop={roi},negate,scale=640:-1','-frames:v','1','-f','image2pipe','-vcodec','png','-'])
    for mode in ('7','8','13'):
        raw=subprocess.check_output(['tesseract','stdin','stdout','--psm',mode,
            '-c','tessedit_char_whitelist=0123456789.'],input=png,stderr=subprocess.DEVNULL).decode().strip()
        if re.fullmatch(pattern,raw):
            return raw
    raise ValueError(f'Please verify {path.name} manually, uncertain clock at {roi}')


def difference(tv,phone):
    # Both readouts wrap at 1000 seconds. Keep negative samples visible.
    return (tv-phone+500000)%1000000-500000


def clocks(folder,rois):
    samples=[]
    previous=None
    for path in sorted(folder.glob('*.jpg')):
        local=int(digits(path,'400:145:0:0',r'\d{3}\.\d{3}').replace('.',''))
        remote=int(''.join(digits(path,r,r'\d{3}') for r in rois))
        if remote==previous:
            raise ValueError('Repeated sender timestamp. Check for a frozen picture before measuring latency.')
        previous=remote
        delta=difference(local,remote)
        if abs(delta)>2000:
            raise ValueError('Clocks differ by over two seconds. Verify motion, sync and OCR.')
        print(path.name,local,remote,delta,'ms')
        samples.append(delta)
    if samples:
        print('Median',statistics.median(samples),'ms, range',min(samples),max(samples))


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory',type=Path,nargs='?')
    parser.add_argument('--regions',nargs=2,default=['320:140:800:270','350:150:785:425'],
                        help='ffmpeg crop rectangles for phone seconds and milliseconds')
    parser.add_argument('--rotation',action='store_true',help='Check restart after GOP cache fills in stdin log')
    args=parser.parse_args()
    if args.rotation:
        print('Decoder restarted at',rotation(sys.stdin),'- verify motion with clock captures')
        sys.exit(0)
    if args.directory:
        clocks(args.directory,args.regions)
    else:
        windows(sys.stdin)
