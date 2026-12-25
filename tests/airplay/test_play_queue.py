from pathlib import Path
import shlex
import subprocess as sp
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class PlayQueue(unittest.TestCase):
    def test_queue_tracks_and_data_channel(self):
        flags = shlex.split(sp.check_output(
            ['pkg-config', '--cflags', '--libs', 'openssl', 'libplist-2.0'], text=True))
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'play_queue'
            sp.run(['cc', '-std=gnu11', '-Wall', '-Wno-unused-function', '-Ilib', '-fsanitize=address,undefined',
                    '-fno-sanitize-recover=all', '-Wno-deprecated-declarations', 'tests/airplay/play_queue.c',
                    'lib/crypto.c', 'lib/utils.c', *flags, '-o', exe], cwd=ROOT, check=True)
            sp.run([exe], check=True, timeout=20)


if __name__ == '__main__':
    unittest.main()
