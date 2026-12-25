// One Perch VOD item, for the webOS 2 Node 0.10 runtime.
// Start in a private temporary directory containing ffmpeg and this script.
'use strict';
var fs = require('fs'), http = require('http'), net = require('net');
var urls = require('url'), spawn = require('child_process').spawn;
var log = '/tmp/rpiplay.log', sender = process.argv[2], mode = process.argv[3];
var limit = Number(process.argv[4] || 20), port = Number(process.argv[5] || 7001);
var maxHeight = Number(process.argv[6] || 1080), codec = process.argv[7] || 'opus';
if ([720,1080,2160].indexOf(maxHeight) < 0 || ['vorbis','opus','aac'].indexOf(codec) < 0)
    throw Error('Unsupported conversion profile');
var passthrough = codec === 'aac', clipDir;
if (passthrough && limit > 60) throw Error('AAC trial limit is 60 seconds');
var token = '/' + require('crypto').randomBytes(16).toString('hex') + '/';
var files = {}, serial = 0, root, duration, player, mux, timer, checking, stopped;
var position = fs.statSync(log).size, partial = '', started = Date.now(), launched = false;
var children = [], fetched = 0, bytes = 0, playing = false, delivered = false;
if (!(limit > 0 && limit <= 7200) || !(port > 0 && port < 65536) ||
    (mode !== 'fixture' && !net.isIPv4(sender))) throw Error('Bad trial arguments');

function finish(code, reason) {
    if (stopped) return;
    stopped = true;
    console.log(reason, 'segments', fetched, 'bytes', bytes);
    clearTimeout(timer);
    clearInterval(checking);
    if (player) player.destroy();
    children.forEach(function (c) { if (c.pid && c.exitCode == null) c.kill(); });
    server.close();
    if (clipDir && fs.existsSync(clipDir)) {
        fs.readdirSync(clipDir).forEach(function (file) {
            if (/^preview(?:[0-9]+\.ts|\.m3u8)(?:\.tmp)?$/.test(file))
                fs.unlinkSync(clipDir + '/' + file);
        });
        fs.rmdirSync(clipDir);
    }
    setTimeout(function () { process.exit(code); }, 150);
}
function fail(reason) { finish(1, reason); }
function guard(fn) {
    return function () {
        if (stopped) return;
        try { fn.apply(null, arguments); } catch (e) { fail(e.message); }
    };
}
function child(binary, args) {
    var c = spawn(binary, args, {stdio: ['pipe', 'pipe', 2]});
    children.push(c);
    c.on('error', function () { fail('Cannot run ' + binary); });
    c.on('close', function () {
        var i = children.indexOf(c);
        if (i >= 0) children.splice(i, 1);
    });
    return c;
}
function resolve(base, uri, media) {
    if (!uri || /[\x00-\x20"\\#]/.test(uri)) throw Error('Invalid media URI');
    var value = urls.resolve(base, uri), u = urls.parse(value);
    if (u.auth) throw Error('Unexpected credentials');
    if (u.protocol === 'http:' && u.host === urls.parse(base).host) return value;
    if (media && /^https:\/\/[a-z0-9-]+\.googlevideo\.com\/videoplayback[/?]/i.test(value)) return value;
    throw Error('Unexpected media origin');
}
function download(url, range, output, done) {
    var args = ['-q', '-fsS', '--connect-timeout', '6', '--max-time', '25', '--config', '-'];
    if (range) args.push('--range', range);
    if (url.indexOf('https:') === 0) args.push('--cacert', './ca.pem');
    var c = child('/usr/bin/curl', args), chunks = [], count = 0;
    c.stdin.on('error', function () {});
    c.stdin.end('url = "' + url + '"\n');
    var expected = range ? Number(range.split('-')[1]) - Number(range.split('-')[0]) + 1 : 0;
    c.stdout.on('data', function (b) {
        count += b.length;
        if (count > (expected || (output ? 67108864 : 2000000))) return fail('Oversize source');
        if (!output) chunks.push(b);
        else if (!output.write(b)) c.stdout.pause();
    });
    if (output) {
        output.on('drain', function () { c.stdout.resume(); });
        output.on('close', function () { if (c.exitCode == null) c.kill(); });
    }
    c.on('close', guard(function (code) {
        if (code !== 0 || !count || (expected && expected !== count)) {
            if (output) output.destroy();
            return fail('Source fetch failed (' + code + ', bytes ' + count + ')');
        }
        if (output) { fetched++; output.end(); }
        else done(Buffer.concat(chunks).toString('utf8'));
    }));
}
function attrs(line) {
    var a = {}, re = /([A-Z0-9-]+)=("[^"]*"|[^,]+)/g, match;
    while ((match = re.exec(line))) a[match[1]] = match[2].replace(/^"|"$/g, '');
    return a;
}
function register(base, uri, range, ext) {
    var path = token + (++serial) + ext, span = null;
    if (range) {
        var parts = /^(\d+)@(\d+)$/.exec(range);
        if (!parts || !Number(parts[1]) || Number(parts[1]) > 67108864) throw Error('Invalid range');
        span = parts[2] + '-' + (Number(parts[2]) + Number(parts[1]) - 1);
    }
    files[path] = {url: resolve(base, uri, true), range: span};
    return root + path;
}
function track(text, base, name) {
    if (!/^#EXTM3U/.test(text) || !/#EXT-X-ENDLIST/.test(text) ||
        /#EXT-X-(KEY|DISCONTINUITY|GAP|DEFINE)/.test(text)) throw Error('Expected clear continuous VOD');
    var out = ['#EXTM3U', '#EXT-X-VERSION:7'], seconds = 0, init = false, span, pending;
    text.split(/\r?\n/).forEach(function (s) {
        if (/^#EXT-X-MAP:/.test(s)) {
            if (init) throw Error('Multiple initialization segments');
            var a = attrs(s);
            out.push('#EXT-X-MAP:URI="' + register(base, a.URI, a.BYTERANGE, '.mp4') + '"');
            init = true;
        } else if (/^#EXT-X-(TARGETDURATION|MEDIA-SEQUENCE):\d+$/.test(s)) out.push(s);
        else if (/^#EXT-X-BYTERANGE:/.test(s)) span = s.split(':')[1];
        else if (/^#EXTINF:/.test(s)) {
            var n = Number(s.slice(8).split(',')[0]);
            if (!(n > 0 && n <= 120) || pending) throw Error('Invalid duration');
            out.push('#EXTINF:' + n + ',');
            seconds += n;
            pending = true;
        } else if (s && s[0] !== '#') {
            if (!init || !pending) throw Error('Expected fMP4 media');
            out.push(register(base, s, span, '.m4s'));
            span = null;
            pending = false;
        }
    });
    if (!seconds || pending || span) throw Error('Incomplete playlist');
    files[token + name] = {data: out.join('\n') + '\n#EXT-X-ENDLIST\n'};
    return seconds;
}
function load(master) {
    var u = urls.parse(master);
    if (u.hostname !== sender || u.protocol !== 'http:' || u.auth || !(Number(u.port) >= 1024) ||
        !/^\/v\/[a-zA-Z0-9_-]+\/master(-\d+)?\.m3u8$/.test(u.pathname)) throw Error('Unexpected Perch URL');
    // Perch serves master.m3u8 for all available renditions, even if
    // the queue item points at a single pinned resolution.
    if (mode === 'watch' || mode === 'current')
        master = resolve(master, 'master.m3u8');
    download(resolve(master, master), null, null, function (text) {
        if (!/^#EXTM3U/.test(text) || /#EXT-X-SESSION-KEY/.test(text)) throw Error('Unsupported master');
        var lines = text.split(/\r?\n/), audio = {}, video, group, rate = -1, selected;
        lines.forEach(function (s, i) {
            var a = attrs(s);
            if (/^#EXT-X-MEDIA:/.test(s) && a.TYPE === 'AUDIO' && a.URI &&
                (!audio[a['GROUP-ID']] || a.DEFAULT === 'YES')) audio[a['GROUP-ID']] = a.URI;
            var height = Number((a.RESOLUTION || '').split('x')[1]);
            if (/^#EXT-X-STREAM-INF:/.test(s) && (passthrough ? /avc[13]/ : /vp0?9/).test(a.CODECS) && /mp4a/.test(a.CODECS)
                    && height > 0 && height <= maxHeight && a['VIDEO-RANGE'] !== 'PQ' &&
                    a['VIDEO-RANGE'] !== 'HLG' && Number(a.BANDWIDTH) > rate) {
                selected = a.RESOLUTION; group = a.AUDIO; video = lines[i+1]; rate = Number(a.BANDWIDTH);
            }
        });
        if (!video || !audio[group]) throw Error(passthrough ? 'No H.264/AAC option. Disable VP9 and AV1 in Perch Quality.' : 'No paired VP9 and AAC tracks');
        console.log('Track', selected, passthrough ? 'H.264 + original' : 'VP9 +', codec);
        var v = resolve(master, video), a = resolve(master, audio[group]);
        download(v, null, null, function (vtext) {
            var vd = track(vtext, v, 'video.m3u8');
            download(a, null, null, function (atext) {
                launch(Math.max(vd, track(atext, a, 'audio.m3u8')));
            });
        });
    });
}
function timed(b) {
    var h = b.toString('binary'), m = /WA([\x8b-\xfe])Lavf/.exec(h);
    if (!m || h.indexOf('\x2a\xd7\xb1\x83\x0f\x42\x40') < 0) throw Error('Unknown WebM header');
    var size = m[1].charCodeAt(0) - 128, end = m.index + 3 + size;
    if (end > b.length) throw Error('Incomplete WebM header');
    b[m.index + 2] -= 7;
    b.write('448984', end - 7, 3, 'hex');
    b.writeFloatBE(duration * 1000, end - 4);
}
function stream(out) {
    var input = mode === 'fixture' ? ['video/index.m3u8', 'audio/index.m3u8'] :
        [root + token + 'video.m3u8', root + token + 'audio.m3u8'];
    var args = ['-nostdin', '-v', 'error', '-re', '-i', input[0], '-i', input[1],
        '-map', '0:v', '-c:v', 'copy', '-map', '1:a', '-ac', '2', '-c:a', codec === 'opus' ? 'libopus' : 'vorbis',
        '-strict', 'experimental', '-b:a', '96k', '-t', String(duration), '-f', 'webm', '-live', '1',
        '-cluster_time_limit', '500', '-flush_packets', '1', 'pipe:1'];
    if (codec === 'opus') args.splice(args.indexOf('-t'), 0, '-compression_level', '2');
    mux = child('./ffmpeg', args);
    mux.stdin.end();
    var header = new Buffer(0);
    mux.stdout.on('data', guard(function (b) {
        if (header) {
            header = Buffer.concat([header, b]);
            if (header.length < 1024) return;
            timed(header); b = header; header = null;
        }
        bytes += b.length;
        if (!out.write(b)) mux.stdout.pause();
    }));
    out.on('drain', function () { mux.stdout.resume(); });
    out.on('close', function () { if (!delivered) fail('Player disconnected'); });
    mux.on('close', guard(function (code) {
        if (code || header) return fail('Mux failed');
        delivered = true;
        out.end();
        console.log('Sent WebM in', Date.now() - started, 'ms');
    }));
}
// Check the finished transport stream before sending it to webOS. Only
// aggregate levels leave this process. Silence can be part of the source.
function inspectAudio(playlist) {
    var samples = 0, sum = 0, peak = 0, carry = null;
    var probe = child('./ffmpeg', ['-nostdin', '-v', 'error', '-protocol_whitelist', 'file',
        '-i', playlist, '-map', '0:a:0', '-t', '6', '-ac', '1', '-ar', '8000',
        '-c:a', 'pcm_s16le', '-f', 's16le', 'pipe:1']);
    probe.stdin.end();
    probe.stdout.on('data', function (b) {
        if (carry) b = Buffer.concat([carry, b]);
        carry = b.length % 2 ? b.slice(-1) : null;
        for (var i = 0; i + 1 < b.length; i += 2) {
            var x = b.readInt16LE(i);
            sum += x * x;
            peak = Math.max(peak, Math.abs(x));
            samples++;
        }
    });
    probe.on('close', guard(function (code) {
        if (code !== 0 || !samples) return fail('Cannot decode output AAC');
        console.log('AAC signal', samples / 8000, 's, peak', peak, 'RMS',
                    Math.round(Math.sqrt(sum / samples)));
        startPlayer('preview.m3u8');
    }));
}

// A short VOD trial. Buffer finite TS segments in the private trial directory
// and publish only after the playlist is complete, including its end marker.
function remuxAAC() {
    clipDir = 'clip-' + token.slice(1, -1);
    fs.mkdirSync(clipDir, 448);
    var args = ['-nostdin', '-v', 'error', '-i', root + token + 'video.m3u8',
        '-i', root + token + 'audio.m3u8', '-map', '0:v', '-map', '1:a',
        '-c', 'copy', '-bsf:v', 'h264_mp4toannexb', '-t', String(duration),
        '-f', 'hls', '-hls_time', '2', '-hls_playlist_type', 'vod', clipDir + '/preview.m3u8'];
    mux = child('./ffmpeg', args);
    mux.stdin.end();
    mux.on('close', guard(function (code) {
        if (code !== 0) return fail('AAC remux failed');
        var text = fs.readFileSync(clipDir + '/preview.m3u8', 'utf8');
        if (!/#EXT-X-ENDLIST/.test(text)) return fail('Incomplete output playlist');
        text.split(/\r?\n/).forEach(function (name) {
            if (/^preview[0-9]+\.ts$/.test(name))
                files[token + name] = {segment: clipDir + '/' + name};
        });
        files[token + 'preview.m3u8'] = {data: text};
        console.log('MPEG-TS prepared in', Date.now() - started, 'ms');
        inspectAudio(clipDir + '/preview.m3u8');
    }));
}
var server = http.createServer(function (req, res) {
    var f = files[req.url];
    if (req.url === token + 'preview.webm' && !mux) {
        res.writeHead(200, {'Content-Type':'video/webm', 'Accept-Ranges':'none', Connection:'close'});
        if (req.method === 'HEAD') res.end();
        else stream(res);
    } else if (f && f.segment) {
        var size = fs.statSync(f.segment).size;
        res.writeHead(200, {'Content-Type':'video/mp2t', 'Content-Length':size});
        if (req.method === 'HEAD') return res.end();
        res.on('finish', function () { bytes += size; delivered = true; });
        fs.createReadStream(f.segment).on('error', function () { fail('TS read failed'); }).pipe(res);
    } else if (f && f.data) {
        res.writeHead(200, {'Content-Type':'application/vnd.apple.mpegurl', 'Content-Length':f.data.length});
        res.end(f.data);
    } else if (f && f.url) download(f.url, f.range, res);
    else { res.writeHead(404); res.end(); }
});
function launch(length) {
    duration = Math.min(length, limit);
    clearTimeout(timer);
    timer = setTimeout(function () { fail('Playback timeout'); }, (duration + 22) * 1000);
    started = Date.now();
    if (passthrough) return remuxAAC();
    startPlayer('preview.webm');
}
function startPlayer(filename) {
    var target = root + token + filename;
    console.log('Launching', duration, 's');
    var body = 'Content-Location: ' + target + '\r\n\0';
    player = net.connect(port, '127.0.0.1', function () {
        player.write('POST /play HTTP/1.1\r\nHost: localhost\r\nContent-Type: text/parameters\r\nContent-Length: ' +
                     body.length + '\r\n\r\n' + body);
    });
    player.on('data', function (b) { if (!/^HTTP\/1.1 200/.test(b.toString())) fail('Player rejected preview'); });
    player.on('error', function () { fail('Receiver unavailable'); });
    launched = true;
}
function readLog() {
    var length = fs.statSync(log).size;
    if (length < position) throw Error('Receiver log rotated');
    if (length === position) return;
    var b = new Buffer(Math.min(length - position, 131072)), fd = fs.openSync(log, 'r');
    var n = fs.readSync(fd, b, 0, b.length, position);
    fs.closeSync(fd); position += n;
    var lines = (partial + b.toString('utf8', 0, n)).split('\n');
    partial = lines.pop();
    lines.forEach(function (line) {
        if (!launched && !serial && mode === 'watch') {
            var match = /PLAYQUEUE: url=(\S+) uuid=/.exec(line);
            if (match && urls.parse(match[1]).hostname === '127.0.0.1')
                console.log('Waiting for Perch Wi-Fi item after phone-local entry');
            if (match && urls.parse(match[1]).hostname === sender) {
                serial++; load(match[1]);
            }
        }
        if (!launched) return;
        if (mode === 'watch' && /<string>(stop|removePlayQueueItem)<\/string>/.test(line))
            return finish(3, 'Sender stopped');
        if (line.indexOf('launching URL player: ' + root + token) >= 0) launched = 'ours';
        else if (launched === 'ours' && line.indexOf('launching URL player:') >= 0) fail('Player changed');
        if (launched !== 'ours') return;
        if (line.indexOf('ms: decoder ') >= 0) console.log(line);
        var ev = /\[webos-app\] .*ms: (playing|ended|error|stalled)\b/.exec(line);
        if (!ev) return;
        console.log(ev[1], Date.now() - started, 'ms');
        if (ev[1] === 'playing') playing = true;
        if (ev[1] === 'error') fail('Player error');
        if (ev[1] === 'ended' && playing && delivered) finish(0, 'EVENTS_COMPLETE');
    });
}
server.listen(0, '127.0.0.1', guard(function () {
    root = 'http://127.0.0.1:' + server.address().port;
    checking = setInterval(guard(readLog), 250);
    timer = setTimeout(function () { finish(4, 'No matching item'); }, 150000);
    if (mode === 'fixture') launch(6.04);
    else if (mode === 'watch') console.log('READY', sender);
    else if (mode === 'current') {
        var last = fs.readFileSync(log, 'utf8').split('PLAYQUEUE: url=').pop().split(' uuid=')[0];
        load(last);
    } else load(mode);
}));
process.on('SIGTERM', function () { fail('Stopped'); });
process.on('SIGINT', function () { fail('Stopped'); });
