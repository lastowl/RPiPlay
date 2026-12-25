import unittest
from unittest.mock import patch
import bridge

BASE = "http://192.0.2.5:52000/v/01/master-313.m3u8"
MASTER = """#EXTM3U
#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="aud",DEFAULT=YES,URI="a0.m3u8"
#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID="subs",URI="sub.m3u8"
#EXT-X-STREAM-INF:BANDWIDTH=12000000,CODECS="vp09.00.50.08,mp4a.40.2",RESOLUTION=3840x2160,AUDIO="aud"
313.m3u8
"""
TRACK = """#EXTM3U
#EXT-X-TARGETDURATION:6
#EXT-X-MAP:URI="w313-init.mp4"
#EXTINF:5.99,
w313-0.m4s?token=test
#EXT-X-ENDLIST
"""


class Bridge(unittest.TestCase):
    def test_select_tracks(self):
        self.assertEqual(bridge.tracks(MASTER), ("313.m3u8", "a0.m3u8", "3840x2160"))
        for invalid in (MASTER.replace("vp09", "avc1"), MASTER.replace("aud", "other", 1),
                        MASTER + "#EXT-X-SESSION-KEY:METHOD=AES-128"):
            with self.assertRaises(ValueError):
                bridge.tracks(invalid)

    def test_media(self):
        seen = []
        def register(url, extension, span):
            seen.append(url)
            return f"local/{len(seen)}.{extension}"
        result = bridge.media(TRACK, BASE, register)
        self.assertEqual(seen, [BASE.replace("master-313.m3u8", name) for name in
                                ("w313-init.mp4", "w313-0.m4s?token=test")])
        self.assertIn('URI="local/1.mp4"', result)
        self.assertIn('local/2.m4s', result)
        self.assertNotIn("token", result)

    def test_audio_ranges(self):
        cdn = "https://rr3---test.googlevideo.com/videoplayback?token=example"
        text = TRACK.replace('URI="w313-init.mp4"', f'URI="{cdn}",BYTERANGE="723@0"')
        text = text.replace("w313-0.m4s?token=test", "#EXT-X-BYTERANGE:161652@3623\n" + cdn)
        ranges = []
        def register(url, extension, span):
            self.assertEqual(url, cdn)
            ranges.append(span)
            return "local." + extension
        manifest = bridge.media(text, BASE, register)
        self.assertNotIn("token", manifest)
        self.assertNotIn("BYTERANGE", manifest)
        self.assertEqual(ranges, [(0, 722), (3623, 165274)])
        for value in ("0@0", "12", "5@-1", "70000000@1"):
            with self.assertRaises(ValueError):
                bridge.byte_span(value)
        for url in (cdn.replace("https:", "http:"), cdn.replace(".com/", ".com.invalid/"),
                    cdn.replace("videoplayback", "anything")):
            with self.assertRaises(ValueError):
                bridge.checked(BASE, url, True)

    @patch("bridge.http.client.HTTPSConnection")
    def test_range_request(self, connection):
        conn = connection.return_value
        response = conn.getresponse.return_value.__enter__.return_value
        response.status = 206
        response.length = 3
        response.getheader.return_value = "bytes 4-6/10"
        url = "https://test.googlevideo.com/videoplayback"
        with bridge.fetch(url, (4, 6)):
            self.assertEqual(conn.request.call_args.kwargs["headers"]["Range"], "bytes=4-6")
        response.status = 200
        with self.assertRaises(ValueError), bridge.fetch(url, (4, 6)):
            pass
        response.status = 206
        response.getheader.return_value = "bytes 5-7/10"
        with self.assertRaises(ValueError), bridge.fetch(url, (4, 6)):
            pass

    def test_reject_unexpected_sources(self):
        for uri in ("file:///tmp/x", "//example.invalid/track", "https://192.0.2.5:52000/foo",
                    "http://192.0.2.5:52001/x", "http://user@192.0.2.5:52000/x", "x\r\ny"):
            with self.assertRaises(ValueError):
                bridge.checked(BASE, uri)

    def test_reject_unsupported_playlists(self):
        for tag in ("", "#EXT-X-KEY:METHOD=AES-128", "#EXT-X-BYTERANGE:1024"):
            text = TRACK.replace("#EXT-X-ENDLIST", tag + ("\n#EXT-X-ENDLIST" if tag else ""))
            with self.assertRaises(ValueError):
                bridge.media(text, BASE, lambda *_: "x")

    @patch("bridge.time.sleep")
    @patch("bridge.run.ssh")
    def test_loopback_then_lan(self, ssh, sleep):
        line = "PLAYQUEUE: url=" + BASE + " uuid=abc"
        ssh.side_effect = ["42", line.replace("192.0.2.5", "127.0.0.1"), line]
        with patch("builtins.print"):
            self.assertEqual(bridge.watch("tv", "192.0.2.5", 1), BASE)
        sleep.assert_called_once()

    @patch("bridge.run.ssh")
    def test_watch(self, ssh):
        ssh.side_effect = ["42", "PLAYQUEUE: url=" + BASE + " uuid=abc"]
        with patch("builtins.print"):
            self.assertEqual(bridge.watch("tv", "192.0.2.5", 1), BASE)
        self.assertIn("tail -c +43", ssh.call_args.args[1])


if __name__ == "__main__":
    unittest.main()
