import json
import plistlib
import shlex
import uuid
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class MusicStatus(unittest.TestCase):
    def test_sender_command(self):
        flags = shlex.split(subprocess.check_output(
            ['pkg-config', '--cflags', '--libs', 'libplist-2.0', 'openssl'], text=True))
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'remote'
            subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Ilib',
                            'tests/airplay/music_remote.c', *flags, '-pthread', '-o', exe],
                           cwd=ROOT, check=True)
            wire = subprocess.check_output([exe])
            another = subprocess.check_output([exe])
            for db, slider in [('0', 1), ('-15', .5), ('-28.125', .0625), ('-30', 0), ('-144', 0), ('3', 1)]:
                volume = plistlib.loads(subprocess.check_output([exe, db]).split(b'\r\n\r\n', 1)[1])
                state = dict(volume=slider, isMuted=slider == 0)
                self.assertEqual(volume, dict(type='sendMediaRemoteCommand', value='dvlc',
                                              params=state, **state))
                self.assertIsInstance(volume['volume'], float)
            seek = plistlib.loads(subprocess.check_output([exe, 'seek']).split(b'\r\n\r\n', 1)[1])
            self.assertEqual(seek['modernMediaRemoteCommand'], '24')
            self.assertEqual(seek['params']['kMRMediaRemoteOptionPlaybackPosition'], 83.25)
            key = subprocess.check_output([exe, 'key'])
            self.assertTrue(key.startswith(b'POST /command RTSP/1.0\r\n'))
            self.assertEqual(plistlib.loads(key.split(b'\r\n\r\n', 1)[1]), dict(type='forceKeyFrame'))
        header, body = wire.split(b'\r\n\r\n', 1)
        self.assertEqual(header.splitlines(), [b'POST /command RTSP/1.0',
                         b'Content-Length: %d' % len(body),
                         b'Content-Type: application/x-apple-binary-plist'])
        cmd = plistlib.loads(body)
        self.assertEqual(cmd['type'], 'sendMediaRemoteCommand')
        self.assertEqual(cmd['modernMediaRemoteCommand'], '1')
        opts = cmd['params']
        self.assertNotIn('kMRMediaRemoteOptionPlaybackPosition', opts)
        ident = opts['kMRMediaRemoteOptionCommandID']
        self.assertEqual(uuid.UUID(ident).version, 4)
        self.assertNotIn(ident.encode(), another)
        self.assertIs(opts['kMRMediaRemoteOptionIsRedirectingCommand'], True)
        self.assertEqual(opts['kMRMediaRemoteOptionSendOptionsNumber'], 0)
        archive = plistlib.loads(opts['kMRMediaRemoteOptionDestinationDeviceUIDs'])
        self.assertEqual(archive['$archiver'], 'NSKeyedArchiver')
        objects = archive['$objects']
        array = objects[archive['$top']['root'].data]
        self.assertEqual(objects[array['$class'].data]['$classname'], 'NSMutableArray')
        self.assertEqual([objects[uid.data] for uid in array['NS.objects']],
                         ['12345678-1234-4ABC-A000-000000000001'])

    def test_endpoint(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "music-status"
            subprocess.run([
                "cc", "-std=c99", "-Wall", "-Wextra", "-Werror", "-Ilib",
                "-Iwebos-build", "tests/airplay/music_status.c",
                "webos-build/music_status.c", "-o", exe,
            ], cwd=ROOT, check=True)
            rows = subprocess.check_output([exe]).splitlines()
        track = dict(title='a"b\\c', artist="音楽\n\t\1", album="🪩", durationMs=4294967295)
        long_text = "\1" * 255
        self.assertEqual([json.loads(row) for row in rows], [
            dict(playing=False),
            dict(playing=True, positionMs=0, **track),
            dict(playing=False, positionMs=1234, **track),
            dict(playing=False),
            dict(playing=True, title=long_text, artist=long_text,
                 album=long_text, durationMs=4294967295, positionMs=2147483647),
            dict(playing=True, durationMs=0),
        ])


if __name__ == "__main__":
    unittest.main()
