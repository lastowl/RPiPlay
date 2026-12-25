"""DACP discovery parsing and two session-bound HTTP commands, on loopback."""
from pathlib import Path
import socket
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class Dacp(unittest.TestCase):
    def test_sender(self):
        self.commands(socket.AF_INET, '127.0.0.1', '127.0.0.1')

    def test_ipv6_sender(self):
        self.commands(socket.AF_INET6, '::1', '[::1]')

    def commands(self, family, address, host):
        with tempfile.TemporaryDirectory() as tmp, socket.socket(family) as listener:
            exe = Path(tmp) / 'dacp'
            subprocess.run(['cc', '-Wall', '-Wextra', '-Werror', '-std=gnu11', '-pthread',
                            '-Ilib', 'tests/airplay/music_dacp.c', '-o', exe], cwd=ROOT, check=True)
            listener.bind((address, 0))
            listener.listen()
            listener.settimeout(2)
            port = listener.getsockname()[1]
            with subprocess.Popen([exe, str(port)] + ([address] if family == socket.AF_INET6 else [])) as proc:
                for action, status in [('pause', 204), ('play', 403),
                                       ('setproperty?dmcp.device-volume=-24.375000', 204),
                                       ('setproperty?dacp.playingtime=83250', 204)]:
                    with listener.accept()[0] as conn:
                        conn.settimeout(1)
                        data = b''
                        while not data.endswith(b'\r\n\r\n'):
                            buf = conn.recv(1024)
                            self.assertTrue(buf)
                            data += buf
                        self.assertEqual(data, (
                            f'GET /ctrl-int/1/{action} HTTP/1.1\r\nHost: {host}:{port}\r\n'
                            'Active-Remote: 1234567890\r\nConnection: close\r\n\r\n').encode())
                        conn.sendall(b'HTTP/1.')
                        conn.sendall(f'1 {status} Response\r\n\r\n'.encode())
                self.assertEqual(proc.wait(timeout=2), 0)
