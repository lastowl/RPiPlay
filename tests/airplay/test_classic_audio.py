"""Run the classic FairPlay v2 audio route in memory with a synthetic sender."""
from pathlib import Path
import shlex
import subprocess as sp
import sys
import tempfile
import unittest


class ClassicAudio(unittest.TestCase):
    def test_announce_to_audio(self):
        root = Path(__file__).resolve().parents[2]
        flags = shlex.split(sp.check_output(
            ['pkg-config', '--cflags', '--libs', 'openssl', 'libplist-2.0'], text=True))
        if sys.platform == 'darwin':
            flags += ['-D_DARWIN_C_SOURCE', '-DSOL_TCP=IPPROTO_TCP', '-DTCP_KEEPIDLE=TCP_KEEPALIVE']
        else:
            flags += ['-ldns_sd', '-lm']
        sources = [src for folder in ('lib', 'lib/llhttp', 'lib/playfair')
                   for src in sorted((root / folder).glob('*.c')) if src.name not in ('raop.c', 'fairplay_v2.c')]
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'classic'
            sp.run(['cc', '-std=gnu11', '-Ilib', '-Ilib/llhttp', '-Ilib/playfair',
                    '-pthread', '-Wno-deprecated-declarations', '-fsanitize=address,undefined',
                    '-fno-sanitize-recover=all', 'tests/airplay/classic_audio.c',
                    *sources, *flags, '-o', exe], cwd=root, check=True)
            sp.run([exe], cwd=tmp, check=True, timeout=30)
