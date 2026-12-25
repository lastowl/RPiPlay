"""Decode and optionally send the C receiver's generated RTP packets."""
import argparse
import ipaddress
import json
from pathlib import Path
import socket
import struct
import subprocess as sp
import tempfile
import time

import mirror_pattern as pattern
import run


PROFILES = {'wide59':(3200,1474), 'hevc51':(3456,1590), 'full42':(3840,1768)}


def fixture(folder, fps, seconds, profile=None, fast=None):
    if fast and (profile or fast not in ('avc', 'hevc')):
        raise ValueError('Fast transport and HEVC timing profiles are separate trials')
    avc = fast == 'avc'
    name_video = 'video.h264' if avc else 'video.hevc'
    mux = folder/'mux'
    sp.run(['cc','-std=c99','-Wall','-Wextra','-Werror','-O2',Path(__file__).with_suffix('.c'),'-o',mux],check=True)
    box = 'drawbox=x=iw/3:y=ih/3:w=iw/3:h=ih/3:t=fill:color='
    width = '3840x2160' if seconds>2 else '320x180'
    if avc:
        width = '1920x1080' if seconds>2 else '320x180'
    if profile:
        from mirror_boundary import encode
        w,h = PROFILES[profile]
        source = encode(h, fps, w)
        sp.run(['ffmpeg','-v','error','-i','pipe:0','-c:v','copy','-f','hevc','video.hevc'],
               cwd=folder, input=source, check=True)
    else:
        sp.run(['ffmpeg','-v','error','-f','lavfi','-i',f'testsrc2=size={width}:rate={fps}',
                '-vf',box+'red,'+box+"blue:enable='gte(mod(t,5),2.5)'",
                '-t',str(seconds),'-c:v','libx264' if avc else 'libx265','-preset','ultrafast','-tune','zerolatency',
                '-g',str(fps),'-bf','0',
                *(['-x264-params','repeat-headers=1'] if avc else
                  ['-x265-params',f'log-level=error:keyint={fps}:repeat-headers=1']),'-b:v','6M',
                '-f','h264' if avc else 'hevc',name_video],cwd=folder,check=True)
    sp.run(['ffmpeg','-v','error','-f','lavfi','-i','anullsrc=r=48000:cl=stereo',
            '-t',str(seconds),'-c:a','aac','-f','adts','audio.aac'],cwd=folder,check=True)
    inputs=[]
    for audio,name in enumerate([name_video,'audio.aac']):
        packets=json.loads(sp.check_output(['ffprobe','-v','error','-show_entries',
            'packet=pos,size,flags','-of','json',folder/name]))['packets']
        data=(folder/name).read_bytes()
        for i,p in enumerate(packets):
            pos,n=int(p['pos']),int(p['size'])
            pts=round(i*90000*(1024/48000 if audio else 1/fps))
            inputs.append((pts,audio,int('K' in p['flags']),data[pos:pos+n]))
    with (folder/'frames').open('wb') as f:
        for pts,audio,key,data in sorted(inputs):
            f.write(f'{audio} {key} {len(data)} {pts}\n'.encode()+data)
    with (folder/'frames').open('rb') as f:
        mode = fast+'-fast' if fast else profile
        rtp=sp.check_output([mux, mode] if mode else [mux],stdin=f)
    packets=[]
    with (folder/'test.ts').open('wb') as f:
        offset=0
        while offset<len(rtp):
            n=struct.unpack_from('>H',rtp,offset)[0]
            pkt=rtp[offset+2:offset+2+n]
            seq,tick=struct.unpack_from('>HI',pkt,2)
            assert seq==len(packets)%65536 and len(pkt)==n and pkt[12]==71
            packets.append((tick/90000,pkt))
            f.write(pkt[12:])
            offset+=n+2
    sp.run(['ffmpeg','-v','error','-xerror','-i',folder/'test.ts','-map','0:v','-map','0:a',
            '-f','null','-'],check=True)
    if profile:
        def slices(path):
            return sp.check_output(['ffmpeg','-v','error','-i',path,'-map','0:v','-c','copy',
                                    '-bsf:v','filter_units=pass_types=0-31','-f','hevc','-'])
        assert slices(folder/'video.hevc') == slices(folder/'test.ts')
        ticks = json.loads(sp.check_output(['ffprobe','-v','error','-select_streams','v:0',
            '-show_entries','packet=pts','-of','json',folder/'test.ts']))['packets']
        assert len(ticks)==840 and all(t['pts']-ticks[0]['pts']==i*1500 for i,t in enumerate(ticks))
        print('PASS 840 unchanged HEVC pictures with 60 fps timestamps')
    print('PASS',name_video,'and AAC decode',len(packets),'RTP packets')
    return packets


if __name__=='__main__':
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument('--tv',type=ipaddress.IPv4Address)
    group=cli.add_mutually_exclusive_group()
    for mode in PROFILES:
        group.add_argument('--'+mode,action='store_const',dest='profile',const=mode,
                           help='Exercise the receiver timing rewrite with silent AAC')
    group.add_argument('--fast', choices=('avc','hevc'), help='Use bounded video PES when possible')
    args=cli.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        packets=fixture(Path(tmp),60,14 if args.tv or args.profile else 2,args.profile,args.fast)
    if args.tv:
        geometry = '%dx%d' % PROFILES[args.profile] if args.profile else None
        tv=str(args.tv)
        with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as sock:
            sock.connect((tv,5035))
            host=sock.getsockname()[0]
            run.require_idle(tv,host)
            if run.ssh(tv,"grep -i ':13AB ' /proc/net/udp || true"):
                raise RuntimeError('LG test port in use')
            avc = args.fast == 'avc'
            pattern.app(tv,'launch',udpPort=5035,width=1920 if avc else 3840,
                        height=1080 if avc else 2160,framerate=60,
                        mirrorCodec='H264' if avc else 'H265',audioCodec='AAC')
            try:
                import concurrent.futures
                time.sleep(2)
                with concurrent.futures.ThreadPoolExecutor(max_workers=1) as worker:
                    samples=[]
                    start=time.monotonic()
                    for tick,pkt in packets:
                        pause=start+tick-time.monotonic()
                        if pause>0:
                            time.sleep(pause)
                        sock.send(pkt)
                        if len(samples)<5 and tick>=2+2.5*len(samples):
                            samples.append(worker.submit(pattern.sample,tv,geometry))
                    colors=[s.result() for s in samples]
                    print(colors)
                    assert {'red','blue'}.issubset(colors)
                    if args.profile:
                        assert 'misaligned' not in colors
            finally:
                run.require_idle(tv,host)
                pattern.app(tv,'closeByAppId')
