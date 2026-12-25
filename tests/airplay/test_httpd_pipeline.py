"""Dispatch coalesced and fragmented RTSP controls, checking encrypted replies."""
from pathlib import Path
import shlex
import subprocess as sp
import tempfile
import unittest


class HTTPPipeline(unittest.TestCase):
    def test_buffered_music_controls(self):
        root = Path(__file__).resolve().parents[2]
        flags = shlex.split(sp.check_output(['pkg-config', '--cflags', '--libs',
                                             'openssl'], text=True))
        sources = ['http_request', 'http_response', 'logger', 'netutils', 'crypto', 'utils']
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'pipeline'
            sp.run(['cc', '-std=gnu11', '-Ilib', '-Ilib/llhttp', '-pthread',
                    '-Wno-deprecated-declarations', 'tests/airplay/httpd_pipeline.c',
                    *(f'lib/{s}.c' for s in sources), *sorted((root/'lib/llhttp').glob('*.c')),
                    *flags, '-o', exe], cwd=root, check=True)
            sp.run([exe], cwd=tmp, check=True, timeout=10)
