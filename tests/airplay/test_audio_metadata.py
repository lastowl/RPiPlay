"""Exercise the standalone C parser with synthetic AirPlay metadata."""
import ctypes as c
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]


class Metadata(c.Structure):
    _fields_ = [('title', c.c_char * 256), ('artist', c.c_char * 256),
                ('album', c.c_char * 256), ('duration_ms', c.c_uint32),
                ('fields', c.c_uint), ('truncated', c.c_uint)]


class Track(c.Structure):
    _fields_ = [('metadata', Metadata), ('elapsed_ms', c.c_uint32), ('length_ms', c.c_uint32)]


def tag(name, data):
    return name.encode('ascii') + struct.pack('>I', len(data)) + data


class AudioMetadata(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        folder = tempfile.TemporaryDirectory()
        cls.addClassCleanup(folder.cleanup)
        library = Path(folder.name) / 'metadata.so'
        subprocess.run(['cc', '-std=c99', '-Wall', '-Wextra', '-Werror', '-fPIC',
                        '-dynamiclib' if sys.platform == 'darwin' else '-shared',
                        'lib/audio_metadata.c', '-o', library], cwd=ROOT, check=True)
        cls.lib = c.CDLL(str(library))
        cls.lib.audio_track_metadata.argtypes = [c.POINTER(Track), c.c_void_p, c.c_size_t]
        cls.lib.audio_track_progress.argtypes = [c.POINTER(Track), c.c_uint, c.POINTER(c.c_uint32)]
        cls.lib.audio_track_progress.restype = None
        cls.lib.audio_track_snapshot.argtypes = [c.POINTER(Track), c.POINTER(Metadata), c.POINTER(c.c_int32)]
        cls.lib.audio_track_snapshot.restype = None
        cls.parse = cls.lib.audio_metadata_parse
        cls.parse.argtypes = [c.c_void_p, c.c_size_t, c.POINTER(Metadata)]
        cls.parse.restype = c.c_int
        cls.parse_state = cls.lib.audio_metadata_parse_state
        cls.parse_state.argtypes = [c.c_void_p, c.c_size_t, c.POINTER(Metadata), c.POINTER(c.c_int)]
        cls.parse_state.restype = c.c_int

    def decode(self, wire, valid=True):
        out = Metadata()
        c.memset(c.byref(out), 0x55, c.sizeof(out))
        self.assertEqual(self.parse(wire, len(wire), c.byref(out)), int(valid))
        if not valid:
            self.assertEqual(bytes(out), bytes(c.sizeof(out)))
        return out

    def test_tag_diagnostics(self):
        tags = self.lib.audio_metadata_tags
        tags.argtypes = [c.c_void_p, c.c_size_t, c.c_void_p]
        buf = c.create_string_buffer(161)
        wire = tag('mlit', tag('minm', b'private') + tag('x% z', b'opaque'))
        self.assertTrue(tags(wire, len(wire), buf))
        self.assertEqual(buf.value, b'mlit minm x??z')
        wire = tag('test', b'') * 33
        self.assertTrue(tags(wire, len(wire), buf))
        self.assertEqual(buf.value, b'test ' * 31 + b'test+')
        self.assertFalse(tags(wire, len(wire)-1, buf))
        self.assertEqual(buf.value, b'')

    def test_track_snapshot(self):
        state, out, position = Track(), Metadata(), c.c_int32()

        def snapshot():
            self.lib.audio_track_snapshot(state, out, position)
            return out.title, out.duration_ms, position.value

        self.assertEqual(snapshot(), (b'', 0, -1))
        ticks = (c.c_uint32 * 3)(0xffffffff, 47999, 95999)
        self.lib.audio_track_progress(state, 48000, ticks)
        title = tag('minm', b'First')
        self.assertTrue(self.lib.audio_track_metadata(state, title, len(title)))
        self.assertFalse(self.lib.audio_track_metadata(state, title, len(title)-1))
        self.assertEqual(snapshot(), (b'First', 2000, 1000))
        self.lib.audio_track_progress(state, 48000, None)
        self.assertEqual(snapshot(), (b'First', 0, -1))
        title = tag('minm', b'Second') + tag('astm', struct.pack('>I', 900))
        self.assertTrue(self.lib.audio_track_metadata(state, title, len(title)))
        self.lib.audio_track_progress(state, 48000, ticks)
        self.assertEqual(snapshot(), (b'Second', 900, -1))
        ticks[1] = 0xffffffff
        self.lib.audio_track_progress(state, 48000, ticks)
        self.assertEqual(snapshot(), (b'Second', 900, 0))

    def test_nested_track(self):
        contents = (tag('minm', 'Soleil ☀️'.encode()) + tag('asar', '秦 🎻'.encode()) +
                    tag('asal', 'Été'.encode()) + tag('astm', struct.pack('>I', 208503)))
        track = self.decode(tag('adbs', tag('mlcl', tag('mlit', contents))))
        self.assertEqual(track.fields, 15)
        self.assertEqual(track.truncated, 0)
        self.assertEqual(track.title.decode(), 'Soleil ☀️')
        self.assertEqual(track.artist.decode(), '秦 🎻')
        self.assertEqual(track.album.decode(), 'Été')
        self.assertEqual(track.duration_ms, 208503)

    def test_unknown_empty_and_explicit_reset(self):
        self.assertEqual(self.decode(b'').fields, 0)
        self.assertEqual(self.decode(tag('xxxx', tag('minm', b'ignored') + b'\xff')).fields, 0)
        track = self.decode(tag('asar', b'') + tag('astm', bytes(4)))
        self.assertEqual(track.fields, 2 | 8)
        self.assertEqual((track.artist, track.duration_ms), (b'', 0))

    def test_player_state_is_independent_of_track_fields(self):
        for value, expected in [(b'\2',2), (b'\3',3), (b'\4',4), (b'',0), (b'\3\0',0), (b'\xff',0)]:
            packet = tag('mlit', tag('minm', b'Song') + tag('caps', value))
            meta, state = Metadata(), c.c_int(-1)
            self.assertTrue(self.parse_state(packet,len(packet),c.byref(meta),c.byref(state)))
            self.assertEqual((meta.fields,meta.title,state.value),(1,b'Song',expected))
        bad = tag('caps',b'\3') + b'broken'
        self.assertFalse(self.parse_state(bad,len(bad),c.byref(meta),c.byref(state)))
        self.assertEqual((meta.fields,state.value),(0,0))

    def test_truncation_and_repeated_fields(self):
        note = '🎵'.encode()
        wire = tag('minm', b'a' * 252 + note + b'b') + tag('asal', b'b' * 251 + note)
        track = self.decode(wire)
        self.assertEqual(track.title, b'a' * 252)
        self.assertEqual(track.album, b'b' * 251 + note)
        self.assertEqual(track.truncated, 1)
        track = self.decode(wire + tag('minm', b'Short'))
        self.assertEqual((track.title, track.truncated), (b'Short', 0))

    def test_bad_utf8_including_truncated_tail(self):
        for data in [b'a\0b', b'\x80', b'\xc0\x80', b'\xe0\x9f\x80', b'\xed\xa0\x80',
                     b'\xf0\x8f\xbf\xbf', b'\xf4\x90\x80\x80', b'\xf5\x80\x80\x80',
                     b'\xe2\x82', b'\xc2a', b'z' * 500 + b'\xff']:
            with self.subTest(data=data):
                self.decode(tag('minm', data), valid=False)

    def test_malformed_records_clear_all_fields(self):
        name = tag('minm', b'title')
        for suffix in [b'x', b'astm' + b'\xff' * 4, tag('astm', b'123'),
                       tag('astm', b'12345'), tag('mlit', name[:-1]) + name]:
            self.decode(name + suffix, valid=False)
        whole = tag('mlit', name + tag('asar', b'artist'))
        for end in range(1, len(whole)):
            self.decode(whole[:end], valid=False)

    def test_limits_and_nulls(self):
        nested = tag('minm', b'OK')
        for _ in range(8):
            nested = tag('mdcl', nested)
        self.assertEqual(self.decode(nested).title, b'OK')
        self.decode(tag('mlit', nested), valid=False)
        self.decode(tag('xxxx', bytes(65536-8)))
        self.decode(tag('xxxx', bytes(65536-7)), valid=False)
        self.assertEqual(self.parse(None, 0, None), 0)
        out = Metadata()
        self.assertEqual(self.parse(None, 1, c.byref(out)), 0)
        self.assertEqual(self.parse(None, 0, c.byref(out)), 1)


if __name__ == '__main__':
    unittest.main()
