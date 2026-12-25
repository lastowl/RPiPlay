import io
from unittest.mock import patch
import plistlib
import tempfile
import struct
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import MagicMock
import run


class Checks(unittest.TestCase):
    def test_idle_after_safari_teardown(self):
        conn = 'tcp 0 0 192.0.2.1:7000 192.0.2.2:12345 ESTABLISHED'
        log = ('[webos-video] old pipeline gone after 632 ms\n'
               'Request: TEARDOWN rtsp://192.0.2.1/123 (RTSP)\n'
               'Direct teardown stream=3 owner=3 type=130')
        with patch.object(run, 'ssh', side_effect=[conn, log]):
            run.require_idle('192.0.2.1', '192.0.2.2')
        disconnect = '\nEVENT: sender disconnected\nConnection closed for socket 18\nDestroying connection'
        with patch.object(run, 'ssh', side_effect=[conn, log+disconnect]):
            run.require_idle('192.0.2.1', '192.0.2.2')
        for sockets, lines in [(conn, log+'\nRequest: POST /command (RTSP)'+disconnect),
                               (conn, log+'\nRequest: POST /command (RTSP)'),
                               (conn, log.replace('owner=3','owner=4')),
                               (conn.replace('192.0.2.2','192.0.2.3'), log),
                               (conn+'\n'+conn, log), (conn, '')]:
            with patch.object(run, 'ssh', side_effect=[sockets, lines]):
                with self.assertRaises(RuntimeError):
                    run.require_idle('192.0.2.1', '192.0.2.2')

    def test_plist(self):
        url = "http://example.test/clip.mp4"
        self.assertEqual(plistlib.loads(run.play_body(url))["Content-Location"], url)

    def test_trace(self):
        lines = "[webos-app] +120 ms: playing\n[webos-app] +6200 ms: ended\n"
        self.assertEqual(run.events(lines, "fresh"), [])
        log = lines + "[webos-video] launching URL player: fresh\n" + lines
        trace = run.events(log, "fresh")
        self.assertEqual(trace, ["playing", "ended"])
        self.assertEqual(run.verdict(trace, ["clip.mp4"], "mp4"), "PASS")
        self.assertEqual(run.verdict(trace, ["index.m3u8"], "ts"), "FAIL")
        self.assertEqual(run.verdict(trace, ["index0.ts"], "remux"), "PASS")
        self.assertEqual(run.verdict(trace, ["index0.m4s"], "fmp4"), "PASS")
        self.assertEqual(run.verdict(["playing", "error"], [], "mp4"), "FAIL")
        self.assertEqual(run.verdict(["ended", "playing"], [], "mp4"), "TIMEOUT")

    @patch("run.time.sleep")
    @patch("run.socket.create_connection")
    @patch("run.ssh")
    @patch("run.http.client.HTTPConnection")
    @patch("run.http.server.ThreadingHTTPServer")
    def test_playback_cycle(self, factory, http, ssh, connect, sleep):
        args = SimpleNamespace(tv="192.0.2.1", port=None, cases=["mp4"], timeout=10)
        server = factory.return_value.__enter__.return_value
        server.server_port = 1234
        connect.return_value.__enter__.return_value.getsockname.return_value = ("192.0.2.2", 0)
        conn = http.return_value
        conn.getresponse.return_value.status = 200

        def remote(tv, command):
            if command.startswith("set -e"):
                return "42\nabc  rpiplay\nAirPlay HTTP listener on 7002 (RTSP on 7001)"
            if command == "pidof rpiplay":
                return "42"
            self.assertFalse(conn.close.called)
            method, path, body, _ = conn.request.call_args.args
            self.assertEqual((method, path), ("POST", "/play"))
            url = plistlib.loads(body)["Content-Location"]
            self.assertTrue(url.startswith("http://192.0.2.2:1234/"))
            self.assertIn(run.urlsplit(url).path, server.files)
            server.fetches.append("clip.mp4")
            return ("[webos-video] launching URL player: " + url +
                    "\n[webos-app] +100 ms: playing\n[webos-app] +6200 ms: ended")

        ssh.side_effect = remote
        report = {"results": []}
        with tempfile.TemporaryDirectory() as tmp, patch("builtins.print"):
            (Path(tmp) / "clip.mp4").touch()
            run.hardware(args, Path(tmp), report)
        http.assert_called_once_with(args.tv, 7002, timeout=8)
        conn.close.assert_called_once()
        server.shutdown.assert_called_once()
        self.assertEqual(report["results"][0]["status"], "PASS")

    def test_duration_tag(self):
        scale = bytes.fromhex("2ad7b1830f4240")
        header = scale + b"WA\x8dLavf63.16.100" + b"tracks"
        timed = run.timed_header(header, 6.125)
        self.assertEqual(len(timed), len(header))
        self.assertTrue(timed.endswith(bytes.fromhex("448984") + struct.pack(">f", 6125) + b"tracks"))
        for invalid in [header[len(scale):], scale + b"WA\x8dLavf", scale]:
            with self.assertRaises(ValueError):
                run.timed_header(invalid, 6)

    def test_stream_end(self):
        self.assertEqual(run.verdict(["playing", "stalled"], ["stream.webm"], "stream"), "TIMEOUT")
        self.assertEqual(run.verdict(["playing", "ended"], ["timed.webm"], "timed"), "PASS")
        self.assertEqual(run.verdict(["playing", "ended"], ["opus.webm"], "timed"), "FAIL")

    def test_high_bitrate_modes(self):
        import vod
        base = ['vod.py','192.0.2.1','--height','2160','--high-bitrate','--silent']
        with patch('sys.argv',base):
            args = vod.options(hardware=True)
            self.assertTrue(args.continuous and args.silent)
        with patch('sys.argv',base + ['--scrub-gap-ms','290']):
            args = vod.options(hardware=True)
            self.assertTrue(args.reverse_scrub and args.boundary_seek)
            self.assertFalse(args.continuous)
        with patch('sys.argv',base + ['--long-gop']), patch('sys.stderr',io.StringIO()):
            with self.assertRaises(SystemExit):
                vod.options(hardware=True)

    def test_ranges(self):
        self.assertEqual(run.byte_range("bytes=-3", 12), (9, 12))
        self.assertEqual(run.byte_range("bytes=2-", 12), (2, 12))
        self.assertEqual(run.byte_range("bytes=0-30", 12), (0, 12))
        with self.assertRaises(ValueError):
            run.byte_range("bytes=12-", 12)

    def test_media_handler(self):
        with tempfile.TemporaryDirectory() as tmp:
            clip = Path(tmp) / "clip.mp4"
            clip.write_bytes(b"0123456789")
            server = SimpleNamespace(tv="192.0.2.1", files={"/clip.mp4": clip}, fetches=[])
            def request(method="GET", peer=server.tv, path="/clip.mp4", span="1-3"):
                sock = MagicMock()
                message = f"{method} {path} HTTP/1.0\r\nRange: bytes={span}\r\n\r\n"
                sock.makefile.return_value = io.BytesIO(message.encode())
                run.Media(sock, (peer, 1234), server)
                return b"".join(c.args[0] for c in sock.sendall.call_args_list)
            self.assertIn(b"404", request(peer="192.0.2.2"))
            self.assertIn(b"404", request(path="/other"))
            self.assertIn(b"416", request(span="14-"))
            self.assertTrue(request("HEAD").endswith(b"\r\n\r\n"))
            self.assertFalse(server.fetches)
            response = request()
            self.assertIn(b"206 Partial Content", response)
            self.assertTrue(response.endswith(b"\r\n\r\n123"))
            self.assertEqual(server.fetches, ["clip.mp4"])
            # A range spanning several reads must end exactly at its
            # advertised boundary, including a partial final chunk.
            payload = bytes(range(251))*2500
            clip.write_bytes(payload)
            response = request(span="123-540123")
            headers, body = response.split(b"\r\n\r\n",1)
            self.assertIn(b"Content-Length: 540001",headers)
            self.assertEqual(body,payload[123:540124])


if __name__ == "__main__":
    unittest.main()
