"""Fragmented MP4 streams must reach the TV as transport streams, whole and in step."""
import contextlib
import http.server
import json
import re
import secrets
import shutil
import subprocess
import tempfile
import threading
import unittest
from pathlib import Path
from urllib.request import Request, urlopen

SCRIPT = Path(__file__).resolve().parents[2]/'webos-build/hls-ts.js'
FF = ['ffmpeg','-v','error']
# x265 gives two pictures one time where its open groups of pictures meet
CLOSED = ['-x265-params','open-gop=0:log-level=none']


class Files(http.server.SimpleHTTPRequestHandler):
    """Serves byte ranges, as media servers do."""
    def log_message(self,*args):
        pass
    def do_GET(self):
        span = re.match(r'bytes=(\d*)-(\d+)$',self.headers.get('Range',''))
        path = Path(self.directory)/self.path.lstrip('/')
        if not span or not path.is_file():
            return super().do_GET()
        data = path.read_bytes()
        data = data[int(span[1]):int(span[2])+1] if span[1] else data[-int(span[2]):]
        self.send_response(206)
        self.send_header('Content-Length',str(len(data)))
        self.end_headers()
        self.wfile.write(data)


class FragmentedMP4(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        (self.root/'ffmpeg').symlink_to(shutil.which('ffmpeg'))

    def make(self,name,*args,flags='independent_segments'):
        subprocess.run([*FF,*args,'-t','6','-hls_time','2','-hls_playlist_type','vod','-hls_segment_type','fmp4',
                        '-hls_flags',flags,'-hls_fmp4_init_filename',name+'-init.mp4',
                        '-hls_segment_filename',name+'-%d.m4s',name+'.m3u8'],cwd=self.root,check=True)

    def muxed(self,codec='libx264',**kw):
        self.make('video','-f','lavfi','-i','testsrc2=size=320x180:rate=25','-f','lavfi','-i','sine=sample_rate=48000',
                  '-c:v',codec,'-g','50','-bf','2',*CLOSED,'-c:a','aac',**kw)

    @contextlib.contextmanager
    def helper(self,name):
        def handler(*args):
            return Files(*args,directory=str(self.root))
        with http.server.ThreadingHTTPServer(('127.0.0.1',0),handler) as server, subprocess.Popen(
            ['node',SCRIPT,'127.0.0.1'],cwd=self.root,stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True) as proc:
            threading.Thread(target=server.serve_forever,daemon=True).start()
            try:
                token = secrets.token_hex(16)
                print(token,f'http://127.0.0.1:{server.server_port}/{name if "." in name else name+".m3u8"}',file=proc.stdin,flush=True)
                base = f'http://127.0.0.1:{int(proc.stdout.readline())}/{token}/'
                def get(path):
                    with urlopen(base+path,timeout=8) as r:
                        return r.read()
                get.base = base
                yield get, json.loads(get('plan'))
            finally:
                proc.stdin.close()
                server.shutdown()

    def times(self,data,kind):
        out = subprocess.check_output(['ffprobe','-v','error','-select_streams',kind,'-show_entries','packet=pts_time',
                                       '-of','csv=p=0','-'],input=data).decode()
        return sorted(float(x.strip(',')) for x in out.split() if x.strip(','))

    def whole(self,get,track='a0v0'):
        """Every segment in playlist order, as the TV reads it."""
        listing = get(track+'.m3u8').decode()
        names = re.findall(track+r's\d+\.ts',listing)
        parts = [get(n) for n in names]
        for p in parts:
            self.assertEqual(p[0],0x47)
        video, audio = [sum((self.times(p,k) for p in parts),[]) for k in ('v','a')]
        self.assertEqual(len(video),150)
        for a,b in zip(video,video[1:]):
            self.assertAlmostEqual(b-a,.04,delta=.002)
        for a,b in zip(audio,audio[1:]):
            self.assertAlmostEqual(b-a,1024/48000,delta=.004)
        self.assertAlmostEqual(audio[0],video[0],delta=.06)
        self.assertAlmostEqual(audio[-1],video[-1],delta=.08)
        # Decode every piece without an error, then the playlist as a player reads it.
        for p in parts:
            subprocess.run([*FF,'-xerror','-i','pipe:0','-f','null','-'],input=p,check=True)
        out = subprocess.run([*FF,'-i',get.base+track+'.m3u8','-f','null','-'],check=True,
                             capture_output=True,timeout=20).stderr.decode()
        self.assertEqual(out,'')

    def test_playlist(self):
        self.muxed()
        with self.helper('video') as (get,plan):
            self.assertAlmostEqual(plan['duration'],6,delta=.1)
            self.whole(get)

    def test_byte_ranges(self):
        self.muxed(flags='single_file')
        self.assertIn('BYTERANGE',(self.root/'video.m3u8').read_text())
        with self.helper('video') as (get,plan):
            self.whole(get)

    def test_separate_sound(self):
        self.make('video','-f','lavfi','-i','testsrc2=size=320x180:rate=25','-c:v','libx264','-g','50','-bf','2')
        self.make('sound','-f','lavfi','-i','sine=sample_rate=48000','-c:a','aac')
        (self.root/'master.m3u8').write_text('#EXTM3U\n'
            '#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="a",NAME="One",DEFAULT=YES,URI="sound.m3u8"\n'
            '#EXT-X-STREAM-INF:CODECS="avc1.64000d,mp4a.40.2",BANDWIDTH=500000,RESOLUTION=320x180,AUDIO="a"\nvideo.m3u8\n')
        with self.helper('master') as (get,plan):
            self.assertEqual(plan['audio'],['One'])
            self.whole(get)
        # with a film's subtitles in one long piece
        path = self.root/'master.m3u8'
        path.write_text(path.read_text().replace(',AUDIO="a"\n',',AUDIO="a",SUBTITLES="s"\n').replace('#EXT-X-STREAM',
            '#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID="s",NAME="French",URI="text.m3u8"\n#EXT-X-STREAM'))
        (self.root/'text.m3u8').write_text('#EXTM3U\n#EXTINF:7200,\ntext.vtt\n#EXT-X-ENDLIST\n')
        with self.helper('master') as (get,plan):
            self.assertEqual(plan['subs'],['French'])

    def file(self,name,flags,*args,codec='libx264',bf='0'):
        subprocess.run([*FF,'-nostdin','-y','-f','lavfi','-i','testsrc2=size=320x180:rate=25','-f','lavfi','-i','sine=sample_rate=48000','-t','6',
                        '-c:v',codec,'-g','25','-bf',bf,*CLOSED,'-c:a','aac','-movflags',flags,*args,name],cwd=self.root,check=True)

    def test_one_fragmented_file(self):
        """An index in front, one at the end, places counted from the start of the file, one index per fragment."""
        for flags in ('+frag_keyframe+empty_moov+default_base_moof+global_sidx','+frag_keyframe+empty_moov+default_base_moof',
                      '+frag_keyframe+empty_moov','+dash+frag_keyframe+empty_moov'):
            with self.subTest(flags):
                self.file('one.mp4',flags)
                with self.helper('one.mp4') as (get,plan):
                    self.assertAlmostEqual(plan['duration'],6,delta=.1)
                    names = re.findall(r'a0v0s\d+\.ts',get('a0v0.m3u8').decode())
                    parts = [get(n) for n in names]
                    self.assertEqual(len(parts),3)
                    for kind in 'va':       # every packet at the time it has in the file
                        was = self.times((self.root/'one.mp4').read_bytes(),kind)
                        now = sum((self.times(p,kind) for p in parts),[])
                        self.assertEqual(len(now),len(was))
                        for a,b in zip(was,now):
                            self.assertAlmostEqual(b-a,1,delta=.012)
                    for part in parts:
                        subprocess.run([*FF,'-xerror','-i','pipe:0','-f','null','-'],input=part,check=True)

    def test_one_fragmented_hevc_file(self):
        self.file('one.mp4','+frag_keyframe+empty_moov+default_base_moof+global_sidx','-tag:v','hvc1',codec='libx265',bf='2')
        with self.helper('one.mp4') as (get,plan):
            self.assertTrue(plan['ts'])
            data = get('video.ts')
        self.assertEqual(len(self.times(data,'v')),150)
        subprocess.run([*FF,'-i','pipe:0','-f','null','-'],input=data,check=True)

    def test_files_left_to_the_tv(self):
        """Ordinary files, a damaged index, no index, and something that is no film."""
        alone = {'ts':False,'duration':0,'hls':False}
        self.file('plain.mp4','+faststart')
        self.file('late.mp4','+write_colr')
        self.file('mixed.mp4','+frag_keyframe')     # the first part is not a fragment
        self.file('cut.mp4','+frag_keyframe+empty_moov+default_base_moof')
        data = (self.root/'cut.mp4').read_bytes()
        (self.root/'cut.mp4').write_bytes(data[:-200])
        at = data.index(b'tfra')+20       # the picture's
        (self.root/'bad.mp4').write_bytes(data[:at]+b'\xff'*24+data[at+24:])
        (self.root/'text.mp4').write_text('#EXTM3U\n#EXTINF:2,\nx.ts\n#EXT-X-ENDLIST\n')
        (self.root/'empty.mp4').write_bytes(b'')
        for name in ('plain','late','mixed','cut','bad','text','empty','missing'):
            with self.subTest(name), self.helper(name+'.mp4') as (get,plan):
                self.assertEqual(plan,alone)

    def test_transport_byte_ranges(self):
        subprocess.run([*FF,'-f','lavfi','-i','testsrc2=size=320x180:rate=25','-f','lavfi','-i','sine=sample_rate=48000',
                        '-t','6','-c:v','libx264','-g','50','-c:a','aac','-hls_time','2','-hls_playlist_type','vod',
                        '-hls_flags','single_file','ts.m3u8'],cwd=self.root,check=True)
        text = (self.root/'ts.m3u8').read_text()
        self.assertIn('BYTERANGE',text)
        with self.helper('ts') as (get,plan):
            names = re.findall(r'a0v0s\d+\.ts',get('a0v0.m3u8').decode())
            whole = b''.join(get(n) for n in names)
        self.assertEqual(whole,(self.root/'ts.ts').read_bytes())

    def test_plain_transport_stream_stays_native(self):
        subprocess.run([*FF,'-f','lavfi','-i','testsrc2=size=320x180:rate=25','-t','4','-c:v','libx264',
                        '-hls_time','2','-hls_playlist_type','vod','ts.m3u8'],cwd=self.root,check=True)
        with self.helper('ts') as (get,plan):
            self.assertEqual(plan,{'ts':False,'duration':0,'hls':True})

    def test_master_without_codecs(self):
        self.muxed()
        (self.root/'master.m3u8').write_text('#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=500000\nvideo.m3u8\n')
        with self.helper('master') as (get,plan):
            self.whole(get)

    def one_file(self,name,frames=150):
        """HEVC plays as one seekable file: whole, in step, and the same from any place."""
        with self.helper(name) as (get,plan):
            self.assertTrue(plan['ts'])
            self.assertAlmostEqual(plan['duration'],6,delta=.1)
            data = get('video.ts')
            self.assertEqual(len(data)%188,0)
            self.assertTrue(all(data[i]==0x47 for i in range(0,len(data),188)))
            video, audio = self.times(data,'v'), self.times(data,'a')
            self.assertEqual(len(video),frames)
            for a,b in zip(video,video[1:]):
                self.assertAlmostEqual(b-a,.04,delta=.002)
            for a,b in zip(audio,audio[1:]):
                self.assertAlmostEqual(b-a,1024/48000,delta=.004)
            self.assertAlmostEqual(audio[0],video[0],delta=.06)
            self.assertAlmostEqual(audio[-1],video[-1],delta=.08)
            subprocess.run([*FF,'-xerror','-i','pipe:0','-f','null','-'],input=data,check=True)
            for span in ((0,1),(1000,200000),(len(data)//2+77,len(data)//2+5000),(len(data)-500,len(data)-1)):
                with urlopen(Request(get.base+'video.ts',headers={'Range':'bytes=%d-%d'%span}),timeout=8) as r:
                    self.assertEqual(r.status,206)
                    self.assertEqual(r.headers['Content-Range'],'bytes %d-%d/%d'%(*span,len(data)))
                    self.assertEqual(r.read(),data[span[0]:span[1]+1])
            # half of the file is half of the time
            half = self.times(data[len(data)//2//188*188:],'v')
            self.assertAlmostEqual(half[0]-video[0],3,delta=.7)

    def hevc_master(self,codecs='hvc1.1.6.L60.B0,mp4a.40.2',extra='',uri='video.m3u8'):
        size = max(p.stat().st_size for p in self.root.glob('video*[0-9].*'))
        (self.root/'master.m3u8').write_text(f'#EXTM3U\n{extra}#EXT-X-STREAM-INF:BANDWIDTH={size*4+130000},'
            f'RESOLUTION=320x180,CODECS="{codecs}"'+(',AUDIO="a"' if extra else '')+f'\n{uri}\n')

    def test_hevc(self):
        self.muxed(codec='libx265')
        self.one_file('video')

    def test_hevc_byte_ranges(self):
        self.muxed(codec='libx265',flags='single_file')
        self.one_file('video')

    def test_hevc_master(self):
        self.muxed(codec='libx265')
        self.hevc_master()
        self.one_file('master')

    def test_hevc_separate_sound(self):
        self.make('video','-f','lavfi','-i','testsrc2=size=320x180:rate=25','-c:v','libx265','-g','50','-bf','2',*CLOSED)
        self.make('sound','-f','lavfi','-i','sine=sample_rate=48000','-c:a','aac')
        self.hevc_master(extra='#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="a",NAME="One",DEFAULT=YES,URI="sound.m3u8"\n')
        self.one_file('master')
        # Sums of durations rarely meet to the last digit.
        path = self.root/'sound.m3u8'
        path.write_text(re.sub(r'#EXTINF:[\d.]+','#EXTINF:1.9999995',path.read_text(),count=1))
        with self.helper('master') as (get,plan):
            self.assertEqual(len(self.times(get('video.ts'),'v')),150)

    def test_hevc_tracks(self):
        """Every sound track and the subtitles, less the ones that are broken or of another length."""
        self.make('video','-f','lavfi','-i','testsrc2=size=320x180:rate=25','-c:v','libx265','-g','50','-bf','2',*CLOSED)
        for name, args in (('one',['-ac','2']),('two',['-ac','1'])):
            self.make(name,'-f','lavfi','-i','sine=sample_rate=48000','-c:a','aac',*args)
        (self.root/'short.m3u8').write_text('#EXTM3U\n#EXTINF:2,\ntwo-0.m4s\n#EXT-X-ENDLIST\n')
        (self.root/'text.m3u8').write_text('#EXTM3U\n#EXTINF:6,\ntext.vtt\n#EXT-X-ENDLIST\n')
        (self.root/'text.vtt').write_text('WEBVTT\n\n00:01.000 --> 00:02.000\nBonjour\n')
        def track(kind,name,uri,more=''):
            return f'#EXT-X-MEDIA:TYPE={kind},GROUP-ID="{"a" if kind=="AUDIO" else "s"}",NAME="{name}"{more},URI="{uri}.m3u8"\n'
        self.hevc_master(extra=track('AUDIO','Un','two',',LANGUAGE="fr"')+track('AUDIO','Gone','gone')+
                         track('AUDIO','Short','short')+track('AUDIO','One','one',',LANGUAGE="en",DEFAULT=YES')+
                         track('SUBTITLES','Lost','lost')+track('SUBTITLES','French','text',',LANGUAGE="fr"'))
        path = self.root/'master.m3u8'
        path.write_text(path.read_text().replace(',AUDIO="a"',',AUDIO="a",SUBTITLES="s"'))
        self.one_file('master')
        with self.helper('master') as (get,plan):
            self.assertEqual([plan[k] for k in ('audio','audioLangs','audioIds','subs','subLangs','subIds','subtitle')],
                             [['One','Un'],['en','fr'],[3,0],['French'],['fr'],[5],-1])
            self.assertIn('Bonjour',json.loads(get('sub0/1500'))['text'])
        # A film's subtitles in one long piece
        (self.root/'text.m3u8').write_text('#EXTM3U\n#EXTINF:7200,\ntext.vtt\n#EXT-X-ENDLIST\n')
        (self.root/'text.vtt').write_text('WEBVTT\n\n00:01.000 --> 00:02.000\nBonjour\n\n'+'NOTE long\n\n'*40000)
        with self.helper('master') as (get,plan):
            self.assertEqual(plan['subs'],['French'])
            self.assertIn('Bonjour',json.loads(get('sub0/1500'))['text'])
            files = [get('video.ts'),get('video1.ts')]
            self.assertEqual(files[0],get('video0.ts'))
            self.assertAlmostEqual(json.loads(get('sub0/1500'))['lead'],.74,delta=.05)     # FFmpeg's, and a B picture
            self.assertEqual(len(files[0]),len(files[1]))       # a place is the same time in both
            self.assertEqual(self.times(files[0],'v'),self.times(files[1],'v'))
            for data, channels in zip(files,(b'2',b'1')):
                out = subprocess.check_output(['ffprobe','-v','error','-select_streams','a','-show_entries','stream=channels',
                                               '-of','csv=p=0','-'],input=data)
                self.assertEqual(out.split()[0].strip(b','),channels)
                subprocess.run([*FF,'-xerror','-i','pipe:0','-f','null','-'],input=data,check=True)
            with self.assertRaises(Exception):
                get('video2.ts')

    def test_hevc_transport_master(self):
        subprocess.run([*FF,'-f','lavfi','-i','testsrc2=size=320x180:rate=25','-f','lavfi','-i','sine=sample_rate=48000',
                        '-t','6','-c:v','libx265','-g','50',*CLOSED,'-c:a','aac','-hls_time','2','-hls_playlist_type','vod',
                        '-hls_segment_filename','video-%d.ts','video.m3u8'],cwd=self.root,check=True)
        self.hevc_master()
        self.one_file('master')

    def test_other_codec_is_left_alone(self):
        self.muxed()
        self.hevc_master(codecs='av01.0.04M.08,mp4a.40.2')
        with self.helper('master') as (get,plan):
            self.assertEqual(plan,{'ts':False,'duration':0,'hls':True})


if __name__ == '__main__':
    unittest.main()
