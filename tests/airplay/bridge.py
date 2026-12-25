#!/usr/bin/env python3
"""Play one finite, clear VP9/AAC HLS item through the Mac on a webOS test TV."""
import argparse
import contextlib
import http.client
import http.server
import ipaddress
import json
import re
import secrets
import subprocess as sp
import sys
import tempfile
import threading
import time
from pathlib import Path
from urllib.parse import urljoin, urlsplit

sys.dont_write_bytecode = True
import run


def attrs(line):
    return {k: v.strip('"') for k, v in re.findall(r'([A-Z0-9-]+)=("[^"]*"|[^,]+)', line)}


def tracks(master):
    lines = [line.strip() for line in master.splitlines() if line.strip()]
    if not lines or lines[0] != "#EXTM3U" or "#EXT-X-SESSION-KEY" in master:
        raise ValueError("Expected clear HLS master")
    audio = [attrs(line) for line in lines if line.startswith("#EXT-X-MEDIA:")]
    audio = [track for track in audio if track.get("TYPE") == "AUDIO"]
    choices = []
    for i, line in enumerate(lines[:-1]):
        if not line.startswith("#EXT-X-STREAM-INF:"):
            continue
        tags = attrs(line)
        codecs = tags.get("CODECS", "").lower()
        if not ("vp09" in codecs or "vp9" in codecs) or "mp4a" not in codecs:
            continue
        for track in audio:
            if track.get("GROUP-ID") == tags.get("AUDIO") and track.get("URI"):
                choices.append((track.get("DEFAULT") == "YES", int(tags.get("BANDWIDTH", 0)),
                                lines[i+1], track["URI"], tags.get("RESOLUTION", "unknown")))
    if not choices:
        raise ValueError("No VP9 rendition with a separate AAC group")
    return max(choices)[2:]


def checked(base, uri, segment=False):
    origin = urlsplit(base)
    url = urlsplit(urljoin(base, uri))
    cdn = (segment and url.scheme == "https" and
           re.fullmatch(r"[a-zA-Z0-9-]+\.googlevideo\.com", url.netloc)
           and url.path.startswith("/videoplayback"))
    if ((not cdn and (url.scheme != "http" or url.netloc != origin.netloc)) or url.username is not None
            or url.fragment or not url.path or any(c in uri for c in '\r\n\\"')):
        raise ValueError("Unexpected media origin or URI")
    return url.geturl()


@contextlib.contextmanager
def fetch(url, span=None):
    u = urlsplit(url)
    client = http.client.HTTPSConnection if u.scheme == "https" else http.client.HTTPConnection
    headers = {"Accept-Encoding": "identity"}
    if span:
        headers["Range"] = f"bytes={span[0]}-{span[1]}"
    with contextlib.closing(client(u.hostname, u.port, timeout=10)) as conn:
        conn.request("GET", u.path + ("?" + u.query if u.query else ""),
                     headers=headers)
        with conn.getresponse() as reply:
            if span and reply.status == 206:
                if reply.length is not None and reply.length != span[1] - span[0] + 1:
                    raise ValueError("Unexpected byte count for media range")
                if not reply.getheader("Content-Range", "").startswith(f"bytes {span[0]}-{span[1]}/"):
                    raise ValueError("Mismatched media range")
            elif reply.status != 200 or span:
                raise ValueError(f"Source returned HTTP {reply.status}")
            yield reply


def playlist(url):
    with fetch(url) as reply:
        data = reply.read(2_000_001)
    if len(data) > 2_000_000:
        raise ValueError("Playlist exceeds test limit")
    return data.decode("utf-8-sig")


def byte_span(value):
    if value is None:
        return None
    if not re.fullmatch(r"[0-9]+@[0-9]+", value):
        raise ValueError("Expected an explicit byte range")
    size, start = map(int, value.split("@"))
    if not 0 < size <= 64 * 1024 * 1024:
        raise ValueError("Invalid range size")
    return start, start + size - 1


def media(text, base, register):
    lines = [s.strip() for s in text.splitlines() if s.strip()]
    if not lines or lines[0] != "#EXTM3U" or "#EXT-X-ENDLIST" not in lines:
        raise ValueError("Expected a finite HLS playlist")
    if any(tag in text for tag in ("#EXT-X-KEY", "#EXT-X-DISCONTINUITY",
                                    "#EXT-X-GAP", "#EXT-X-DEFINE")):
        raise ValueError("Unsupported encrypted, discontinuous or variable playlist")
    # Construct a new local manifest. FFmpeg only sees our generated segment URLs.
    result = ["#EXTM3U", "#EXT-X-VERSION:7"]
    count = 0
    pending = False
    init = False
    span = None
    for line in lines:
        if line.startswith("#EXT-X-MAP:"):
            fields = attrs(line)
            if init or not fields.get("URI"):
                raise ValueError("Expected one complete initialization segment")
            uri = register(checked(base, fields["URI"], True), "mp4", byte_span(fields.get("BYTERANGE")))
            result.append(f'#EXT-X-MAP:URI="{uri}"')
            init = True
        elif re.fullmatch(r"#EXT-X-(TARGETDURATION|MEDIA-SEQUENCE):[0-9]+", line):
            result.append(line)
        elif line.startswith("#EXT-X-BYTERANGE:"):
            span = byte_span(line.partition(":")[2])
        elif line.startswith("#EXTINF:"):
            length = line[8:].partition(",")[0]
            if pending or not re.fullmatch(r"[0-9]+(?:\.[0-9]+)?", length) or not 0 < float(length) <= 120:
                raise ValueError("Invalid HLS segment duration")
            result.append("#EXTINF:" + length + ",")
            pending = True
        elif not line.startswith("#"):
            if not pending or not init:
                raise ValueError("Expected split fMP4 media")
            result.append(register(checked(base, line, True), "m4s", span))
            span = None
            count += 1
            pending = False
    if not count or pending or span:
        raise ValueError("Incomplete media playlist")
    return "\n".join(result + ["#EXT-X-ENDLIST", ""])


class Segment(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        url = self.server.mapping.get(self.path)
        if not url:
            self.send_error(404)
            return
        sent = False
        try:
            with fetch(*url) as reply:
                self.send_response(200)
                self.send_header("Content-Type", "video/mp4")
                if reply.length is not None:
                    self.send_header("Content-Length", str(reply.length))
                self.end_headers()
                sent = True
                while data := reply.read(65536):
                    self.wfile.write(data)
        except (ValueError, OSError, http.client.HTTPException) as exc:
            if not sent:
                print("Segment fetch failed:", type(exc).__name__, flush=True)
                self.send_error(502)


@contextlib.contextmanager
def prepare(folder, master, sender):
    parsed = urlsplit(master)
    if parsed.hostname != sender or parsed.port is None or parsed.port < 1024:
        raise ValueError("Expected the configured sender and a high HTTP port")
    video, audio, resolution = tracks(playlist(checked(master, master)))
    with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Segment) as relay:
        relay.mapping = {}
        prefix = "/" + secrets.token_hex(16) + "/"

        def register(url, suffix, span):
            path = f"{prefix}{len(relay.mapping)}.{suffix}"
            relay.mapping[path] = (url, span)
            return f"http://127.0.0.1:{relay.server_port}{path}"

        for name, uri in (("video", video), ("audio", audio)):
            url = checked(master, uri)
            text = media(playlist(url), url, register)
            (folder / name).mkdir()
            (folder / name / "index.m3u8").write_text(text)
        seconds = run.duration(folder)
        print(f"VP9 {resolution}, separate AAC, {seconds:.2f} s, {len(relay.mapping)} objects", flush=True)
        threading.Thread(target=relay.serve_forever, daemon=True).start()
        try:
            yield seconds
        finally:
            relay.shutdown()


def watch(tv, sender, wait):
    log = "/tmp/rpiplay.log"
    offset = int(run.ssh(tv, f"wc -c < {log}"))
    print(f"READY for one new AirPlay item from {sender} ({wait}s)", flush=True)
    deadline = time.monotonic() + wait
    previous = None
    while time.monotonic() < deadline:
        data = run.ssh(tv, f"tail -c +{offset+1} {log} | grep 'PLAYQUEUE: url=' | tail -1")
        match = re.search(r"PLAYQUEUE: url=(\S+) uuid=", data)
        if match and data != previous:
            previous = data
            url = match[1]
            host = urlsplit(url).hostname
            if host == sender:
                return url
            reason = "phone loopback" if host in ("127.0.0.1", "::1", "localhost") else "different host"
            print(f"Skipped {reason} item, waiting for another selection", flush=True)
        time.sleep(0.8)
    raise TimeoutError("No reachable play queue item from the configured sender")


@contextlib.contextmanager
def demo(height):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        run.fixtures(root, ["opus"], height)
        (root / "master.m3u8").write_text(
            '#EXTM3U\n#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="aud",DEFAULT=YES,URI="audio/index.m3u8"\n'
            '#EXT-X-STREAM-INF:BANDWIDTH=14000000,CODECS="vp09.00.50.08,mp4a.40.2",'
            f'RESOLUTION={height*16//9}x{height},AUDIO="aud"\nvideo/index.m3u8\n')
        with http.server.ThreadingHTTPServer(("127.0.0.1", 0), run.Media) as server:
            server.tv = "127.0.0.1"
            server.files = {"/" + p.relative_to(root).as_posix(): p for p in root.rglob("*") if p.is_file()}
            server.fetches = []
            threading.Thread(target=server.serve_forever, daemon=True).start()
            try:
                yield f"http://127.0.0.1:{server.server_port}/master.m3u8"
            finally:
                server.shutdown()


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--tv", type=ipaddress.IPv4Address, required=True)
    source = cli.add_mutually_exclusive_group(required=True)
    source.add_argument("--sender", type=ipaddress.IPv4Address)
    source.add_argument("--demo", type=int, choices=[360, 1080, 2160])
    cli.add_argument("--current", action="store_true", help="Use the most recent queued item")
    cli.add_argument("--preview", type=int, default=30)
    cli.add_argument("--wait", type=int, default=120)
    args = cli.parse_args()
    if args.preview < 1 or args.wait < 1 or (args.demo and args.current):
        cli.error("use positive intervals and --current only with --sender")
    args.tv = str(args.tv)
    args.port = None
    args.cases = ["timed"]
    with contextlib.ExitStack() as stack:
        if args.demo:
            url = stack.enter_context(demo(args.demo))
            sender = "127.0.0.1"
        else:
            sender = str(args.sender)
            if args.current:
                data = run.ssh(args.tv, "grep 'PLAYQUEUE: url=' /tmp/rpiplay.log | tail -1")
                match = re.search(r"PLAYQUEUE: url=(\S+) uuid=", data)
                if not match:
                    raise ValueError("No queued item")
                url = match[1]
            else:
                url = watch(args.tv, sender, args.wait)
        folder = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        seconds = stack.enter_context(prepare(folder, url, sender))
        args.timeout = min(args.preview, seconds) + 20
        report = {"results": [], "mode": "demo" if args.demo else "sender",
                  "source_seconds": seconds, "preview_seconds": min(args.preview, seconds),
                  "revision": sp.check_output(["git", "rev-parse", "HEAD"], cwd=run.ROOT, text=True).strip(),
                  "dirty": bool(sp.check_output(["git", "status", "--porcelain"], cwd=run.ROOT))}
        out = run.ROOT / "webos-build/output/tests"
        out.mkdir(parents=True, exist_ok=True)
        path = out / (time.strftime("%Y%m%d-%H%M%S") + "-bridge.json")
        try:
            run.hardware(args, folder, report)
        finally:
            path.write_text(json.dumps(report, indent=2) + "\n")
            print("Report", path)
        return int(report["results"][0]["status"] != "PASS")


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, http.client.HTTPException, sp.SubprocessError) as exc:
        sys.exit(str(exc))
