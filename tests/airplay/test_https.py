"""Public HTTPS streams: redirects, several servers, odd names, and what must be refused."""
import json
import os
import secrets
import shutil
import subprocess
import tempfile
import unittest
from array import array
from pathlib import Path
from urllib.request import urlopen

HERE = Path(__file__).resolve().parent
SCRIPT = HERE.parents[1]/'webos-build/hls-ts.js'
PUBLIC = {'a.example.com': ['93.184.215.1'], 'b.example.net': ['93.184.215.2'], 'c.example.org': ['93.184.215.3']}
MASTER = ('#EXTM3U\n#EXT-X-STREAM-INF:CODECS="avc1.64001e,mp4a.40.2",BANDWIDTH=500000,RESOLUTION=320x180\n%s\n')


class Https(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        root = cls.root = Path(cls.tmp.name)
        (root/'ffmpeg').symlink_to(shutil.which('ffmpeg'))
        subprocess.run(['ffmpeg', '-nostdin', '-v', 'error', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=25',
                        '-f', 'lavfi', '-i', 'sine', '-t', '4', '-g', '50', '-c:v', 'libx264', '-c:a', 'aac',
                        '-hls_time', '2', '-hls_playlist_type', 'vod', 'v.m3u8'], cwd=root, check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def play(self, url, pages, dns=PUBLIC, segment=None):
        """The helper's plan for a link, the requests it made, and a segment of a sound track if wanted."""
        (self.root/'web.json').write_text(json.dumps({'dns': dns, 'pages': pages}))
        log = self.root/'log'
        log.write_text('')
        env = dict(os.environ, FAKE_WEB=str(self.root/'web.json'), FAKE_LOG=str(log))
        with subprocess.Popen(['node', '--no-deprecation', '-r', str(HERE/'https_stub.js'), str(SCRIPT), 'https'], cwd=self.root,
                              env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as proc:
            try:
                token = secrets.token_hex(16)
                print(token, url, file=proc.stdin, flush=True)
                base = f'http://127.0.0.1:{int(proc.stdout.readline())}/{token}/'
                plan = json.loads(urlopen(base+'plan', timeout=9).read())
                data = urlopen(base+f'a{segment}v0s1.ts', timeout=9).read() if segment is not None else None
            finally:
                proc.stdin.close()
                proc.terminate()
        return plan, log.read_text().splitlines(), data

    def pages(self, at):
        """The clip on one server"""
        text = (self.root/'v.m3u8').read_text()
        return {at+'v.m3u8': {'body': text}, **{at+p.name: {'file': str(p)} for p in self.root.glob('v*.ts')}}

    def test_redirect_to_another_server(self):
        web = {'https://a.example.com/x/m.m3u8': {'code': 302, 'to': 'https://b.example.net/y/m.m3u8'},
               'https://b.example.net/y/m.m3u8': {'body': MASTER % 'v.m3u8'}, **self.pages('https://b.example.net/y/')}
        plan, log, data = self.play('https://a.example.com/x/m.m3u8', web, segment=0)
        self.assertAlmostEqual(plan['duration'], 4, delta=.2)
        self.assertEqual(data[0], 0x47)
        # every request goes to the address that was checked for its own server
        for line in log:
            if line.startswith('get '):
                _, url, pin = line.split()
                host = url.split('/')[2]
                self.assertEqual(pin, f'{host}:443:{PUBLIC[host][0]}')

    def test_segments_on_another_server(self):
        media = (self.root/'v.m3u8').read_text().replace('\nv', '\nhttps://c.example.org/s/v')
        web = {'https://a.example.com/m.m3u8': {'body': MASTER % 'https://b.example.net/v.m3u8'},
               'https://b.example.net/v.m3u8': {'body': media}, **self.pages('https://c.example.org/s/')}
        plan, _, data = self.play('https://a.example.com/m.m3u8', web, segment=0)
        self.assertEqual(plan['audio'], [])
        self.assertEqual(data[0], 0x47)

    def test_sound_inside_the_video(self):
        """A track without an address is the video's own, here 440 Hz; the other is 880 Hz."""
        run = lambda *a: subprocess.run(['ffmpeg', '-nostdin', '-v', 'error', *a], cwd=self.root, check=True)
        run('-f', 'lavfi', '-i', 'sine=880', '-t', '4', '-c:a', 'aac', '-f', 'segment', '-segment_time', '2',
            '-segment_format', 'adts', '-segment_list', 'other.m3u8', 'other%d.aac')
        at = 'https://a.example.com/'
        web = {**self.pages(at), at+'other.m3u8': {'body': (self.root/'other.m3u8').read_text()},
               **{at+p.name: {'file': str(p)} for p in self.root.glob('other*.aac')}}
        own = '#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="a",NAME="Own",LANGUAGE="es",DEFAULT=YES\n'
        other = '#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="a",NAME="Other",LANGUAGE="en",URI="other.m3u8"\n'
        stream = MASTER.replace('BANDWIDTH', 'AUDIO="a",BANDWIDTH', 1) % 'v.m3u8'
        for tracks, names in ((own, ['Own']), (other+own, ['Own', 'Other'])):
            web[at+'m.m3u8'] = {'body': stream.replace('#EXTM3U\n', '#EXTM3U\n'+tracks)}
            for n, hz in zip(range(len(names)), (440, 880)):
                with self.subTest(names=names, track=n):
                    plan, _, data = self.play(at+'m.m3u8', web, segment=n)
                    self.assertEqual(plan['audio'], names)
                    pcm = array('h', subprocess.run(['ffmpeg', '-v', 'error', '-i', 'pipe:0', '-map', '0:a:0', '-ac', '1', '-ar',
                                                     '48000', '-f', 's16le', 'pipe:1'], input=data, capture_output=True, check=True).stdout)
                    self.assertAlmostEqual(sum(a < 0 <= b for a, b in zip(pcm, pcm[1:]))*48000/len(pcm), hz, delta=5)

    def test_name_without_m3u8(self):
        web = {'https://a.example.com/play?id=1': {'body': MASTER % '/v.m3u8'}, **self.pages('https://a.example.com/')}
        self.assertAlmostEqual(self.play('https://a.example.com/play?id=1', web)[0]['duration'], 4, delta=.2)

    def test_not_a_playlist(self):
        web = {'https://a.example.com/play': {'body': '<html>'}}
        self.assertEqual(self.play('https://a.example.com/play', web)[0], {'ts': False, 'duration': 0, 'hls': False})

    def test_playlist_left_to_the_tv(self):
        """Live streams are not adapted, but the player must know what they are."""
        web = {'https://a.example.com/live': {'body': '#EXTM3U\n#EXT-X-TARGETDURATION:2\n#EXTINF:2,\n1.ts\n'}}
        self.assertEqual(self.play('https://a.example.com/live', web)[0], {'ts': False, 'duration': 0, 'hls': True})

    def refused(self, to, dns=PUBLIC):
        web = {'https://a.example.com/m.m3u8': {'code': 302, 'to': to}, to: {'body': MASTER % 'v.m3u8'}}
        plan, log, _ = self.play('https://a.example.com/m.m3u8', web, dns)
        self.assertFalse(plan['ts'] or plan.get('audio'))
        self.assertEqual(len([x for x in log if x.startswith('get ')]), 1, log)

    def test_redirect_into_the_home_network(self):
        self.refused('https://b.example.net/m.m3u8', dict(PUBLIC, **{'b.example.net': ['192.168.1.1']}))
        self.refused('https://b.example.net/m.m3u8', dict(PUBLIC, **{'b.example.net': ['93.184.215.2', '127.0.0.1']}))
        for to in ('http://b.example.net/m.m3u8', 'https://192.168.1.1/m.m3u8', 'https://b.example.net:8443/m.m3u8',
                   'https://u:p@b.example.net/m.m3u8', 'file:///etc/passwd', 'https://localhost/m.m3u8'):
            with self.subTest(to):
                self.refused(to)

    def test_endless_redirect(self):
        web = {'https://a.example.com/m.m3u8': {'code': 302, 'to': 'https://a.example.com/m.m3u8'}}
        plan, log, _ = self.play('https://a.example.com/m.m3u8', web)
        self.assertFalse(plan['hls'])
        self.assertEqual(len([x for x in log if x.startswith('get ')]), 5)

    def test_too_many_servers(self):
        names = [f's{n}.example.com' for n in range(5)]
        web = {f'https://{a}/m': {'code': 302, 'to': f'https://{b}/m'} for a, b in zip(names, names[1:])}
        plan, log, _ = self.play(f'https://{names[0]}/m', web, {n: ['93.184.215.9'] for n in names})
        self.assertFalse(plan['hls'])
        self.assertEqual(len([x for x in log if x.startswith('dns ')]), 4)


if __name__ == '__main__':
    unittest.main()
