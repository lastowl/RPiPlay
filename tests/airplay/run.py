#!/usr/bin/env python3
"""Repeatable RPiPlay receiver and webOS playback checks."""
import argparse
import contextlib
import http.client
import http.server
import ipaddress
import json
import os
from pathlib import Path
import plistlib
import re
import secrets
import socket
import struct
import subprocess as sp
import sys
import tempfile
import threading
import time
from urllib.parse import urlsplit

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
CASES = {"mp4": "clip.mp4", "ts": "ts/index.m3u8", "remux": "remux/index.m3u8",
         "fmp4": "fmp4/index.m3u8"}
BINARY = "/media/developer/apps/usr/palm/services/com.rpiplay.airplay.service/rpiplay"


WEBM = {"vp9": None, "opus": "opus", "vorbis": "vorbis"}
CASES.update({name: name + ".webm" for name in WEBM})


LIVE = ("stream", "chunked", "sized", "timed")
CASES.update({name: name + ".webm" for name in LIVE})
MUX = ["-f", "webm", "-live", "1", "-cluster_time_limit", "500",
       "-flush_packets", "1"]


def webm_args(codec, realtime=False):
    audio = ["-map", "1:a", "-c:a", "libopus" if codec == "opus" else "vorbis",
             "-strict", "experimental"] if codec else ["-an"]
    pace = ["-re"] if realtime else []
    protocols = ["-protocol_whitelist", "file,http,tcp"]
    return [*pace, *protocols, "-i", "video/index.m3u8", *protocols, "-i", "audio/index.m3u8",
            "-map", "0:v", "-c:v", "copy", *audio]


def timed_header(header, seconds):
    """Add Duration to our FFmpeg WebM fixture without moving any seek offsets."""
    # FFmpeg uses a 1 ms TimestampScale. Shorten WritingApp to make
    # room for a float32 duration (7 bytes) inside the existing Info.
    if bytes.fromhex("2ad7b1830f4240") not in header:
        raise ValueError("Unexpected WebM timestamp scale")
    match = re.search(rb"WA([\x8b-\xfe])Lavf", header)
    if not match:
        raise ValueError("Expected FFmpeg WritingApp in WebM header")
    n = match[1][0] - 128
    start = match.start()
    end = start + 3 + n
    if end > len(header):
        raise ValueError("Truncated WritingApp")
    field = b"WA" + bytes([128 + n - 7]) + b"Lavf".ljust(n - 7)
    field += bytes.fromhex("448984") + struct.pack(">f", seconds * 1000)
    return header[:start] + field + header[end:]


def duration(folder):
    lengths = []
    for track in ("video", "audio"):
        text = (folder / track / "index.m3u8").read_text()
        lengths.append(sum(float(x) for x in re.findall(r"#EXTINF:([0-9.]+)", text)))
    if min(lengths) <= 0:
        raise ValueError("Both fixture playlists must have segment durations")
    return max(lengths)


def fixtures(folder, cases, height=360):
    def ff(*args):
        sp.run(["ffmpeg", "-nostdin", "-v", "error", *args], cwd=folder, check=True)
    ff("-f", "lavfi", "-i", "testsrc2=size=640x360:rate=25:duration=6",
       "-f", "lavfi", "-i", "sine=frequency=440:duration=6:sample_rate=48000",
       "-af", "volume=0.1", "-ac", "2", "-c:a", "aac", "-c:v", "libx264",
       "-preset", "veryfast", "-g", "50", "-sc_threshold", "0",
       "-pix_fmt", "yuv420p", "-movflags", "+faststart", "clip.mp4")
    for name in ("ts", "fmp4", "remux"):
        (folder / name).mkdir()
        source = CASES["fmp4"] if name == "remux" else CASES["mp4"]
        ff("-i", source, "-c", "copy", "-f", "hls", "-hls_time", "2",
           "-hls_playlist_type", "vod", "-hls_segment_type",
           "fmp4" if name == "fmp4" else "mpegts", CASES[name])
    expected = {path: {"h264", "aac"} for name, path in CASES.items() if name not in WEBM and name not in LIVE}
    selected = WEBM.keys() & set(cases)
    if set(LIVE).intersection(cases):
        selected.add("opus")
    if selected:
        scale = ["-vf", f"scale=-2:{height}"] if height != 360 else []
        bitrate = {360: "1M", 1080: "5M", 2160: "14M"}[height]
        for track, options in (("video", [*scale, "-an", "-c:v", "libvpx-vp9", "-deadline", "realtime",
                                          "-cpu-used", "6", "-row-mt", "1", "-tile-columns", "2", "-b:v", bitrate, "-g", "50"]),
                               ("audio", ["-vn", "-c:a", "copy"])):
            (folder / track).mkdir()
            ff("-i", "clip.mp4", *options, "-f", "hls", "-hls_time", "2",
               "-hls_playlist_type", "vod", "-hls_segment_type", "fmp4", track + "/index.m3u8")
        for name in sorted(selected):
            codec = WEBM[name]
            ff(*webm_args(codec), CASES[name])
            expected[CASES[name]] = {"vp9", codec} if codec else {"vp9"}
    if set(cases).intersection(LIVE):
        with (folder / "sized.webm").open("wb") as output:
            sp.run(["ffmpeg", "-nostdin", "-v", "error", *webm_args("opus"), *MUX, "pipe:1"],
                   cwd=folder, stdout=output, check=True)
        expected["sized.webm"] = {"vp9", "opus"}
        if "timed" in cases:
            data = (folder / "sized.webm").read_bytes()
            seconds = duration(folder)
            tagged = timed_header(data[:1024], seconds) + data[1024:]
            (folder / "timed.webm").write_bytes(tagged)
            probe = sp.check_output(["ffprobe", "-v", "error", "-show_entries",
                                     "format=duration", "-of", "json", "timed.webm"], cwd=folder)
            if abs(float(json.loads(probe)["format"]["duration"]) - seconds) > 0.001:
                raise ValueError("Unexpected WebM duration")
            expected["timed.webm"] = {"vp9", "opus"}
    for path, codecs in expected.items():
        streams = sp.check_output(["ffprobe", "-v", "error", "-show_entries",
                                   "stream=codec_name", "-of", "json", path], cwd=folder)
        if {s["codec_name"] for s in json.loads(streams)["streams"]} != codecs:
            raise ValueError("Unexpected codecs in " + path)
        ff("-i", path, "-xerror", "-f", "null", "-")
    print("PASS ", len(expected), "fixtures decoded locally", flush=True)


def byte_range(header, length):
    if not header:
        return 0, length
    match = re.fullmatch(r"bytes=(\d*)-(\d*)", header)
    if not match:
        raise ValueError
    a, b = match.groups()
    start = int(a) if a else max(0, length - int(b))
    end = min(length, int(b) + 1) if a and b else length
    if start >= end:
        raise ValueError
    return start, end


class Media(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_HEAD(self):
        self.do_GET()

    def stream(self, folder):
        # There is no final byte count or seek index when serving a live mux.
        mode = self.server.mode
        if mode == "chunked":
            self.protocol_version = "HTTP/1.1"
        self.send_response(200)
        if mode == "chunked":
            self.send_header("Transfer-Encoding", "chunked")
        if mode == "sized":
            self.send_header("Content-Length", str((folder / "sized.webm").stat().st_size))
        self.send_header("Content-Type", "video/webm")
        self.send_header("Accept-Ranges", "none")
        self.send_header("Connection", "close")
        self.end_headers()
        if self.command == "HEAD":
            return
        if mode == "sized":
            # Pace the exact bytes whose length was announced.
            with (folder / "sized.webm").open("rb") as src:
                try:
                    size = (folder / "sized.webm").stat().st_size
                    while chunk := src.read((size + 23) // 24):
                        self.wfile.write(chunk)
                        self.server.bytes_sent += len(chunk)
                        time.sleep(0.25)
                except (BrokenPipeError, ConnectionResetError):
                    return
            self.server.finished = time.monotonic()
            self.server.fetches.append(CASES[mode])
            return
        command = ["ffmpeg", "-nostdin", "-v", "error", *webm_args("opus", True),
                   *MUX, "pipe:1"]
        if hasattr(self.server, "limit"):
            command[-1:-1] = ["-t", str(self.server.limit)]
        with sp.Popen(command, cwd=folder, stdout=sp.PIPE) as mux:
            try:
                if mode == "timed":
                    header = timed_header(mux.stdout.read(1024), self.server.duration)
                    self.wfile.write(header)
                    self.server.bytes_sent += len(header)
                while chunk := mux.stdout.read1(65536):
                    if mode == "chunked":
                        self.wfile.write(b"%x\r\n" % len(chunk) + chunk + b"\r\n")
                    else:
                        self.wfile.write(chunk)
                    self.server.bytes_sent += len(chunk)
                if mode == "chunked":
                    self.wfile.write(b"0\r\n\r\n")
            except (BrokenPipeError, ConnectionResetError):
                mux.terminate()
                return
            if mux.wait() == 0 and self.server.bytes_sent:
                self.server.fetches.append(CASES[mode])
                self.server.finished = time.monotonic()

    def do_GET(self):
        path = urlsplit(self.path).path
        f = self.server.files.get(path)
        if self.client_address[0] != self.server.tv or not f:
            self.send_error(404)
            return
        if f.is_dir():
            return self.stream(f)
        size = f.stat().st_size
        header = self.headers.get("Range")
        try:
            start, end = byte_range(header, size)
        except ValueError:
            self.send_response(416)
            self.send_header("Content-Range", f"bytes */{size}")
            self.end_headers()
            return
        self.send_response(206 if header else 200)
        if header:
            self.send_header("Content-Range", f"bytes {start}-{end-1}/{size}")
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Type", {".webm": "video/webm", ".ts": "video/mp2t", ".mp4": "video/mp4",
                         ".aac": "audio/aac", ".vtt": "text/vtt",
                         ".m4s": "video/iso.segment", ".m3u8": "application/vnd.apple.mpegurl"}[f.suffix])
        self.send_header("Content-Length", str(end-start))
        self.end_headers()
        if self.command == "GET":
            self.server.fetches.append(f.name)
            try:
                # A UHD range request needs one fragment from a large file.
                with f.open("rb") as src:
                    src.seek(start)
                    left = end-start
                    while left:
                        pace = getattr(self.server, 'pace', None)
                        chunk = src.read(min(left, 32*1024 if pace else 256*1024))
                        if not chunk:
                            raise IOError("Media file ended before advertised range")
                        if pace:
                            pace(len(chunk))
                        self.wfile.write(chunk)
                        left -= len(chunk)
            except (BrokenPipeError, ConnectionResetError):
                pass


def ssh(tv, command, timeout=10):
    return sp.check_output(["ssh", "-oBatchMode=yes", "-oConnectTimeout=5",
                            "-oStrictHostKeyChecking=yes", "-oHostKeyAlgorithms=+ssh-rsa",
                            "-oPubkeyAcceptedAlgorithms=+ssh-rsa", "root@" + tv, command],
                           text=True, timeout=timeout, errors="replace").strip()


def require_idle(tv, host):
    connections = ssh(tv, 'netstat -nt | grep ":700[01] .*ESTABLISHED" || true')
    if not connections:
        return
    # Safari can keep one idle RTSP connection after releasing the pipeline.
    # Only accept the same Mac and a trailing close sequence, never a new command.
    if len(connections.splitlines()) != 1 or connections.split()[4].split(':')[0] != host:
        raise RuntimeError('Receiver in use')
    recent = ssh(tv, 'grep -v "^Request: POST /feedback (RTSP)$" /tmp/rpiplay.log | tail -n 30')
    _, closed, tail = recent.rpartition('[webos-video] old pipeline gone')
    # The phone can disconnect while a previous Mac Safari session stays idle.
    tail = re.sub(r'\nEVENT: sender disconnected\nConnection closed for socket \d+\nDestroying connection\Z',
                  '', tail)
    cleanup = re.compile(r'\[webos-app\] \+\d+ ms: (?:pause|decoder .*?)|'
                         r'Request: TEARDOWN rtsp://' + re.escape(tv) + r'/\d+ \(RTSP\)|'
                         r'Direct teardown stream=(\d+) owner=\1 type=130')
    if not closed or any(line and not cleanup.fullmatch(line) for line in tail.splitlines()[1:]):
        raise RuntimeError('Receiver in use')


def play_body(url):
    return plistlib.dumps({"Content-Location": url, "Start-Position-Seconds": 0.0,
                           "clientProcName": "Safari"}, fmt=plistlib.FMT_BINARY)


def run_player_log(tv):
    # Frequent playbackInfo traffic can push the launch marker out of a raw tail.
    return ssh(tv, "grep -E 'launching URL player:|\\[webos-app\\]' /tmp/rpiplay.log | tail -n 500")


def events(log, url):
    marker = "[webos-video] launching URL player: " + url
    if marker not in log:
        return []
    part = log.rsplit(marker, 1)[1]
    if "launching URL player:" in part:
        return ["interrupted"]
    return re.findall(r"\[webos-app\] [^\n]*?ms: (playing|ended|waiting|stalled|loadedmetadata|canplay|error|pause)\b", part)


def verdict(trace, files, case):
    if "error" in trace or "interrupted" in trace:
        return "FAIL"
    if "playing" in trace and "ended" in trace[trace.index("playing")+1:]:
        if not CASES[case].endswith(".m3u8"):
            return "PASS" if CASES[case] in files else "FAIL"
        return "PASS" if any(x.endswith((".ts", ".m4s")) for x in files) else "FAIL"
    return "TIMEOUT"


def playback(args, folder, case, port, host):
    token = "/" + secrets.token_hex(10) + "/"
    with http.server.ThreadingHTTPServer((host, 0), Media) as server:
        server.files = {token + f.relative_to(folder).as_posix(): f
                        for f in folder.rglob("*") if f.is_file()}
        if case in LIVE:
            server.files = {token + CASES[case]: folder}
            server.mode = case
            if case == "timed":
                server.duration = duration(folder)
                if getattr(args, "preview", 0) and args.preview < server.duration:
                    server.duration = args.preview
                    server.limit = args.preview
            server.bytes_sent = 0
            server.finished = None
        server.tv = args.tv
        server.fetches = []
        url = f"http://{host}:{server.server_port}{token}{CASES[case]}"
        threading.Thread(target=server.serve_forever, daemon=True).start()
        started = time.monotonic()
        try:
            # The renderer closes when the last control connection drops.
            with contextlib.closing(http.client.HTTPConnection(args.tv, port, timeout=8)) as conn:
                conn.request("POST", "/play", play_body(url),
                             {"Content-Type": "application/x-apple-binary-plist"})
                response = conn.getresponse()
                if response.status != 200:
                    raise RuntimeError(f"POST /play returned {response.status}")
                response.read()
                observed = {}
                while True:
                    log = run_player_log(args.tv)
                    trace = events(log, url)
                    result = verdict(trace, server.fetches, case)
                    elapsed = time.monotonic() - started
                    if "playing" in trace and "playing_by" not in observed:
                        observed["playing_by"] = round(elapsed, 2)
                    if case in LIVE:
                        observed["bytes_sent"] = server.bytes_sent
                        if server.finished:
                            observed["mux_finished"] = round(server.finished - started, 2)
                    if result != "TIMEOUT" or elapsed >= args.timeout:
                        return dict(case=case, status=result, events=trace,
                                    fetches=list(server.fetches), seconds=round(elapsed, 2), **observed)
                    time.sleep(1)
        finally:
            server.shutdown()


def hardware(args, folder, report):
    tv = args.tv
    meta = ssh(tv, f"set -e; pidof rpiplay; md5sum {BINARY}; "
               "grep -E 'AirPlay HTTP listener on|no separate _airplay port' /tmp/rpiplay.log | tail -1")
    lines = meta.splitlines()
    pid = lines[0]
    build = lines[1].split()[0]
    match = re.search(r"(?:listener on|sharing) (\d+)", meta)
    port = args.port or (int(match[1]) if match else 7001)
    with socket.create_connection((tv, port), timeout=5) as sock:
        host = sock.getsockname()[0]
    report.update(tv=tv, port=port, receiver_md5=build, host=host)
    print(f"Receiver {tv}:{port}  build {build}  media host {host}", flush=True)
    for case in args.cases:
        row = playback(args, folder, case, port, host)
        report["results"].append(row)
        if ssh(tv, "pidof rpiplay") != pid:
            row["status"] = "RESTARTED"
            raise RuntimeError("Receiver restarted during " + case)
        print(row["status"], case, row["seconds"], "s", row["events"], row["fetches"], flush=True)
        time.sleep(1)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tv", type=lambda s: str(ipaddress.IPv4Address(s)),
                        help="Run on the specified test TV. Otherwise run offline only.")
    parser.add_argument("--port", type=int, help="Override advertised HTTP listener")
    parser.add_argument("--timeout", default=24, type=int)
    parser.add_argument("--cases", nargs="+", choices=CASES, default=["mp4", "ts", "remux"])
    parser.add_argument("--vp9-height", type=int, choices=[360, 1080, 2160], default=360)
    parser.add_argument("--repeat", type=int, default=1)
    args = parser.parse_args()
    if args.repeat < 1 or args.timeout < 1:
        parser.error("repeat and timeout must be positive")
    out = ROOT / "webos-build/output/tests"
    out.mkdir(parents=True, exist_ok=True)
    path = out / (time.strftime("%Y%m%d-%H%M%S") + f"-{os.getpid()}.json")
    report = dict(results=[], checks="transport and player events only", vp9_height=args.vp9_height, mode="hardware" if args.tv else "offline", status="ERROR")
    try:
        report["revision"] = sp.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip()
        report["dirty"] = bool(sp.check_output(["git", "status", "--porcelain"], cwd=ROOT))
        sp.run([HERE / "parser.sh"], check=True)
        sp.run([sys.executable, "-B", "-m", "unittest", "discover", "-s", HERE], check=True)
        with tempfile.TemporaryDirectory() as tmp:
            fixtures(Path(tmp), args.cases, args.vp9_height)
            report["offline"] = "PASS"
            if args.tv:
                for _ in range(args.repeat):
                    hardware(args, Path(tmp), report)
        report["status"] = "PASS" if all(r["status"] == "PASS" for r in report["results"]) else "FAIL"
    except (OSError, sp.SubprocessError, RuntimeError, ValueError, http.client.HTTPException) as exc:
        report["error"] = str(exc)
        print("ERROR", exc, file=sys.stderr)
    finally:
        path.write_text(json.dumps(report, indent=2) + "\n")
        if args.tv:
            print("Player events only. Picture and sound are unverified.")
        print(report["mode"], report["status"], path)
    return {"PASS": 0, "FAIL": 1, "ERROR": 2}[report["status"]]


if __name__ == "__main__":
    sys.exit(main())
