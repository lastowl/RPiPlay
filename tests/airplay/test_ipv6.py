"""IPv6 senders on ::1: servers, media sockets, clocks and address handling.

Remote buttons and mDNS over IPv6 are in test_dacp and test_mdns_network.
"""
from pathlib import Path
import shlex
import subprocess as sp
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
CHECK = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']


class IPv6(unittest.TestCase):
    def test_receiver(self):
        flags = shlex.split(sp.check_output(
            ['pkg-config', '--cflags', '--libs', 'openssl', 'libplist-2.0'], text=True))
        if sys.platform == 'darwin':
            flags += ['-D_DARWIN_C_SOURCE', '-DSOL_TCP=IPPROTO_TCP', '-DTCP_KEEPIDLE=TCP_KEEPALIVE']
        else:
            flags += ['-D_GNU_SOURCE', '-ldns_sd', '-lm']
        sources = [s for d in ('lib', 'lib/llhttp', 'lib/playfair') for s in sorted((ROOT / d).glob('*.c'))
                   if s.name not in ('raop.c', 'httpd.c', 'hap_pairing.c')]
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'ipv6'
            sp.run(['cc', '-std=gnu11', '-Ilib', '-Ilib/llhttp', '-Ilib/playfair', '-pthread',
                    '-Wno-deprecated-declarations', *CHECK, 'tests/airplay/ipv6_receiver.c',
                    *sources, *flags, '-o', exe], cwd=ROOT, check=True)
            sp.run([exe], cwd=tmp, check=True, timeout=45)

    def test_clock(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'ptp'
            sp.run(['cc', '-std=gnu99', '-pthread', '-Ilib', '-Wall', '-Wextra', *CHECK,
                    'tests/airplay/ipv6_ptp.c', 'lib/logger.c', 'lib/buffered_clock.c',
                    '-o', exe], cwd=ROOT, check=True)
            sp.run([exe], check=True, timeout=10)


if __name__ == '__main__':
    unittest.main()
