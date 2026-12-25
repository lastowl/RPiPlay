"""Decode the receiver's two alternate tracks, including unequal AAC/TS boundaries."""
import http.server
import json
import secrets
import shutil
import subprocess
import tempfile
import threading
import unittest
from pathlib import Path
from urllib.request import urlopen
from array import array


def fixture(root, duration=4):
    master = ['#EXTM3U']
    for track,hz in enumerate([440,880]):
        master.append(f'#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="a",NAME="{hz}",URI="{track}.m3u8"')
        subprocess.run(['ffmpeg','-v','error','-f','lavfi','-i',
                        f'sine=frequency={hz}:sample_rate=48000','-t',str(duration),'-af','volume=0.08','-c:a','aac',
                        '-f','segment','-segment_time','1.5','-segment_format','adts',
                        '-segment_list',f'{track}.m3u8',f'{track}-%d.aac'],cwd=root,check=True)
    subprocess.run(['ffmpeg','-v','error','-f','lavfi','-i','testsrc2=size=320x180:rate=25',
                    '-t',str(duration),'-g','50','-sc_threshold','0','-c:v','libx264','-hls_time','2','-hls_playlist_type','vod',
                    'video.m3u8'],cwd=root,check=True)
    master.extend(['#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID="s",NAME="English",DEFAULT=YES,URI="sub.m3u8"',
                   '#EXT-X-STREAM-INF:CODECS="avc1.64001e,mp4a.40.2",BANDWIDTH=500000,RESOLUTION=320x180,AUDIO="a",SUBTITLES="s"',
                   'video.m3u8'])
    (root/'master.m3u8').write_text('\n'.join(master))
    (root/'sub.m3u8').write_text(f'#EXTM3U\n#EXTINF:{duration},\none.vtt\n#EXT-X-ENDLIST\n')
    (root/'one.vtt').write_text(f'WEBVTT\n\n00:00.000 --> 00:{duration:02d}.000\nHello\n')


class Master(unittest.TestCase):
    def test_tracks(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root/'ffmpeg').symlink_to(shutil.which('ffmpeg'))
            fixture(root)
            class Files(http.server.SimpleHTTPRequestHandler):
                def __init__(self,*args,**kwargs):
                    super().__init__(*args,directory=tmp,**kwargs)
                def log_message(self,*args):
                    pass
            script = Path(__file__).resolve().parents[2]/'webos-build/hls-ts.js'
            with http.server.ThreadingHTTPServer(('127.0.0.1',0),Files) as server, subprocess.Popen(
                ['node',script,'127.0.0.1'],cwd=root,stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True) as proc:
                threading.Thread(target=server.serve_forever,daemon=True).start()
                try:
                    token=secrets.token_hex(16)
                    print(token,f'http://127.0.0.1:{server.server_port}/master.m3u8',file=proc.stdin,flush=True)
                    base=f'http://127.0.0.1:{int(proc.stdout.readline())}/{token}/'
                    def get(path):
                        with urlopen(base+path,timeout=8) as r:
                            return r.read()
                    plan=json.loads(get('plan'))
                    self.assertEqual(plan['audio'],['440','880'])
                    self.assertEqual(plan['subs'],['English'])
                    self.assertIn('Hello',json.loads(get('sub0/1500'))['text'])
                    for track,hz in enumerate([440,880]):
                        self.assertIn(f'a{track}v0.m3u8'.encode(),get(f'audio{track}.m3u8'))
                        data=get(f'a{track}v0s1.ts')
                        pcm=array('h',subprocess.check_output(['ffmpeg','-v','error','-i','pipe:0',
                            '-map','0:a:0','-ac','1','-ar','48000','-f','s16le','pipe:1'],input=data))
                        self.assertAlmostEqual(len(pcm)/48000,2,delta=.04)
                        freq=sum(a<0<=b for a,b in zip(pcm,pcm[1:]))*48000/len(pcm)
                        self.assertAlmostEqual(freq,hz,delta=5)
                finally:
                    proc.stdin.close()
                    server.shutdown()
                    if proc.poll() is None:
                        proc.terminate()

    def test_sender_fed(self):
        """The same tracks when only the sender can read the video (FCUP)."""
        scripts = Path(__file__).resolve().parents[2]/'webos-build'
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root/'ffmpeg').symlink_to(shutil.which('ffmpeg'))
            fixture(root)
            origin = 'http://127.0.0.1:54321/'
            asked = []
            pipes = dict(stdin=subprocess.PIPE,stdout=subprocess.PIPE)
            with subprocess.Popen(['node',scripts/'fcup.js'],bufsize=0,**pipes) as relay, subprocess.Popen(
                ['node',scripts/'hls-ts.js','127.0.0.1'],cwd=root,text=True,**pipes) as helper:
                try:
                    data=(root/'master.m3u8').read_bytes()
                    relay.stdin.write(f'{len(data)} {origin}master.m3u8\n'.encode()+data)
                    url=relay.stdout.readline().decode().strip()
                    def sender():
                        for line in relay.stdout:
                            name=line.decode().strip().replace(origin,'')
                            asked.append(name)
                            data=(root/name).read_bytes()
                            relay.stdin.write(f'{len(data)}\n'.encode()+data)
                    threading.Thread(target=sender,daemon=True).start()
                    token=secrets.token_hex(16)
                    print(token,url,file=helper.stdin,flush=True)
                    base=f'http://127.0.0.1:{int(helper.stdout.readline())}/{token}/'
                    def get(path):
                        with urlopen(base+path,timeout=10) as r:
                            return r.read()
                    plan=json.loads(get('plan'))
                    self.assertEqual(plan['audio'],['440','880'])
                    self.assertIn('Hello',json.loads(get('sub0/1500'))['text'])
                    for track,hz in enumerate([440,880]):
                        pcm=array('h',subprocess.check_output(['ffmpeg','-v','error','-i','pipe:0',
                            '-map','0:a:0','-ac','1','-ar','48000','-f','s16le','pipe:1'],
                            input=get(f'a{track}v0s1.ts')))
                        freq=sum(a<0<=b for a,b in zip(pcm,pcm[1:]))*48000/len(pcm)
                        self.assertAlmostEqual(freq,hz,delta=5)
                    self.assertNotIn('master.m3u8',asked)
                    # The TV's own player can still read the master itself.
                    with urlopen(url,timeout=5) as r:
                        self.assertIn(b'STREAM-INF',r.read())
                finally:
                    helper.stdin.close()
                    relay.stdin.close()
