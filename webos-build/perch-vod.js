// One clear Perch VOD per receiver connection. ES5 for webOS 2.
'use strict';
var http = require('http'), urls = require('url'), spawn = require('child_process').spawn;
var sender = process.argv[2], token = '/' + require('crypto').randomBytes(16).toString('hex') + '/';
var children = [], stopped = false, manifest, video, audio, pending = [], queue = [], busy;
var rate = 1, seek = 0, serial = 0, duration = 0, cache = [], cached = 0;
function finish() {
    if (stopped) return;
    stopped = true;
    children.forEach(function(c) { if (c.pid && c.exitCode == null) c.kill(); });
    process.exit(0);
}
function fail(message) {
    if (recover(message)) return;
    console.error('Perch: ' + message);
    finish();
}
process.on('SIGTERM', finish);
process.stdin.on('end', finish);
process.stdin.on('error',finish);
process.stdout.on('error', finish);
function guard(fn) {
    return function () {
        if (stopped) return;
        try { fn.apply(null, arguments); } catch (e) { fail(e.message); }
    };
}
function child(binary, args) {
    var c = spawn(binary, args, {stdio: ['pipe', 'pipe', 2, 'pipe']});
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
    if (u.auth || /[\[\]{}]/.test(value)) throw Error('Unexpected credentials');
    if (u.protocol === 'http:' && u.host === urls.parse(base).host) return value;
    if (media && /^https:\/\/[a-z0-9-]+\.googlevideo\.com\/videoplayback[/?]/i.test(value)) return value;
    throw Error('Unexpected media origin');
}

function download(url, range, done, retries, consume, epoch, pipe, saveInit, mediaKind, retried, nativePart) {
    if (epoch == null) epoch = generation;
    var args = ['-q', '-fgs', '--connect-timeout', '6', '--max-time', '25', '--config', '-'];
    if (nativePart) args.push('-H','X-Perch-Capabilities: ' + profile);
    if (range) args.push('--range', range);
    if (url.indexOf('https:') === 0) args.push('--cacert', './ca.pem');
    var c = child('/usr/bin/curl', args), chunks = [], count = 0;
    c.stdin.on('error', function () {});
    function resume() {
        if (epoch === generation) c.stdout.resume();
    }
    // Native WebM init is buffered for EBML editing. Like the streamed
    // media, it belongs to a single seek and must stop with that mux.
    if (pipe || nativePart) {
        c.streaming = true;
        c.stdout.on('error',function(){});
    }
    c.stdin.end('url = "' + url + '"\n');
    var expected = range ? Number(range.split('-')[1]) - Number(range.split('-')[0]) + 1 : (nativePart && nativePart.expected || 0);
    c.stdout.on('data', guard(function (b) {
        if (epoch !== generation) return;
        count += b.length;
        if (count > (expected || (consume || pipe ? 33554432 : 8388608))) {
            c.kill('SIGKILL');
            return fail(consume ? 'Oversize playlist' : 'Oversize source');
        }
        if (pipe) {
            // Preserve streaming and backpressure even for large maps.
            if (saveInit) {
                if (count <= 65536) chunks.push(b);
                else { chunks = []; saveInit = null; }
            }
            if (!pipe.write(b)) {
                c.stdout.pause();
                pipe.once('drain',resume);
            }
        } else if (consume) consume(b);
        else chunks.push(b);
    }));
    c.on('close', guard(function(code) {
        if (pipe) pipe.removeListener('drain',resume);
        if (epoch !== generation) return;
        // During route changes the sender can queue the master before
        // its Wi-Fi listener is accepting connections. Retry that URL only.
        if (code === 7 && !count && retries > 0) {
            console.error('Perch: waiting for sender listener');
            return setTimeout(guard(function() {
                download(url, range, done, retries - 1, consume);
            }), 250 * Math.pow(2, 3 - retries));
        }
        // No bytes have reached the mux on an empty response. Never
        // replay a partial fragment into a pipe or revive an old seek.
        if (mediaKind && code === 0 && !count && !retried) {
            console.error('Perch empty ' + mediaKind + ' response, retrying once');
            return setTimeout(guard(function() {
                if (generation !== epoch) return;
                download(url, range, done, 0, null, epoch, pipe, saveInit, mediaKind, true, nativePart);
            }), 250);
        }
        if (code || !count || (expected && expected !== count))
            return fail('Fetch failed ' + code + ' kind=' + (mediaKind || 'playlist') +
                ' received=' + count + ' expected=' + (expected || 'unknown'));
        // Cache only a complete, validated map from the active generation.
        if (saveInit) saveInit(Buffer.concat(chunks));
        // A short fragment can close before the FFmpeg pipe drains.
        // Start the next download only once prior bytes have flushed.
        if (pipe) return pipe.write(new Buffer(0), done);
        done(consume ? null : Buffer.concat(chunks));
    }));
    return c;
}
function playlist(url, cb, retries) {
    download(url, null, function(b) { cb(b.toString('utf8')); }, retries);
}
function attrs(line) {
    var a = {}, re = /([A-Z0-9-]+)=("[^"]*"|[^,]+)/g, match;
    while ((match = re.exec(line))) a[match[1]] = match[2].replace(/^"|"$/g, '');
    return a;
}

// Perch repeats the same long signed URL for thousands of byte ranges.
// Consume complete lines as they arrive and retain a single copy of each
// consecutive URL. Do not pass a partially parsed playlist to the player.
function readTrack(base, done, largeFragments) {
    var decoder = new (require('string_decoder').StringDecoder)('utf8');
    var partial = '', header = false, ended = false, lastURI, lastURL;
    var out = [], seconds = 0, span, pending;
    function part(uri, range) {
        if (!uri) throw Error('Missing track URI');
        if (uri !== lastURI) {
            lastURL = resolve(base, uri, true);
            lastURI = uri;
        }
        var bytes = null;
        if (range) {
            var m = /^(\d+)@(\d+)$/.exec(range);
            if (!m || !Number(m[1]) || Number(m[1]) > (largeFragments ? 33554432 : 8388608)) throw Error('Invalid range');
            bytes = m[2] + '-' + (Number(m[2]) + Number(m[1]) - 1);
        }
        return {url:lastURL, range:bytes};
    }
    function line(s) {
        if (s.length > 32768) throw Error('Oversize playlist line');
        if (!header) {
            if (s !== '#EXTM3U') throw Error('Missing playlist header');
            header = true;
            return;
        }
        if (!s) return;
        if (ended || /^#EXT-X-(KEY|DISCONTINUITY|GAP|DEFINE)/.test(s))
            throw Error('Expected clear continuous VOD');
        if (s === '#EXT-X-ENDLIST') ended = true;
        else if (/^#EXT-X-MAP:/.test(s)) {
            if (out.init) throw Error('Multiple initialization segments');
            var a = attrs(s);
            out.init = part(a.URI, a.BYTERANGE);
        } else if (/^#EXT-X-BYTERANGE:/.test(s)) span = s.split(':')[1];
        else if (/^#EXTINF:/.test(s)) {
            var n = Number(s.slice(8).split(',')[0]);
            if (!(n > 0 && n <= 120) || pending) throw Error('Invalid duration');
            pending = n;
        } else if (s[0] !== '#') {
            if (!out.init || !pending || out.length >= 50000) throw Error('Invalid fMP4 track');
            out.push({start:seconds, end:seconds + pending, part:part(s,span)});
            seconds += pending;
            span = pending = null;
        }
    }
    download(base, null, function() {
        line((partial + decoder.end()).replace(/\r$/, ''));
        if (!ended || !seconds || pending || span) throw Error('Incomplete playlist');
        done(out);
    }, 0, function(b) {
        var lines = (partial + decoder.write(b)).split(/\r?\n/);
        partial = lines.pop();
        if (partial.length > 32768) throw Error('Oversize playlist line');
        lines.forEach(line);
    });
}
// Detect on the receiver, never infer decoder support from a sender's master.
var caps, selection, planWaiters = [], fallback, mux, generation = 0;
function detect() {
    var omx = '';
    try { omx = require('fs').readFileSync('/etc/xdg/gstomx.conf','utf8'); } catch (e) {}
    function complete(info) {
        caps = {uhd:info.UHD === true || info.UHD === 'true',
            vp9:/^\[omxvp9dec\]/m.test(omx), vorbis:/^\[omxvorbisdec\]/m.test(omx),
            avc:/^\[omxh264dec\]/m.test(omx), aac:/^\[omxaacdec\]/m.test(omx),
            hevc:/^\[omxhevcdec\]/m.test(omx), opus:/^\[omxopusdec\]/m.test(omx)};
        console.error('Perch hardware ' + JSON.stringify(caps));
        selectWhenReady();
    }
    if (sender === '127.0.0.1' && process.argv[3] === '--fixture-uhd') {
        omx = '[omxvp9dec]\n[omxvorbisdec]';
        return complete({UHD:true});
    }
    if (!omx) return complete({});
    require('child_process').execFile('/usr/bin/luna-send-pub',['-n','1','-w','1000',
        'luna://com.webos.service.tv.systemproperty/getSystemInfo', '{"keys":["UHD"]}'],
        {timeout:1500,maxBuffer:4096},guard(function(err,text) {
            var info;
            try { info = JSON.parse(text); } catch (e) {}
            complete(!err && info && info.returnValue ? info : {});
        }));
}
// A pinned Perch master is a quality request. Only Auto or explicit
// permission may substitute another rendition. The UI uses plain text.
var substituted = false, allowSubstitution = false, requestedLabel = '', chosenLabel = '', strictPin = false;
function formatLabel(a) {
    var codec = /^vp09/i.test(a.CODECS) ? 'VP9' : /^av01/i.test(a.CODECS) ? 'AV1' :
        /^avc/i.test(a.CODECS) ? 'H.264' : /^(hev1|hvc1)/i.test(a.CODECS) ? 'HEVC' : '';
    var fps = Number(a['FRAME-RATE']);
    return Number(a.RESOLUTION.split('x')[1]) + 'p' +
        (fps > 0 && fps <= 240 ? Math.round(fps) : '') + (codec ? ' ' + codec : '');
}
function sendPlan() {
    planWaiters.splice(0).forEach(function(out) { reply(out,JSON.stringify(selection)); });
}
function blockQuality(reason) {
    if (selection && selection.mode === 'blocked') return true;
    fallback = null;
    cancelMux();
    selection = {mode:'blocked',requested:requestedLabel,reason:reason};
    console.error('Perch quality stopped: ' + reason);
    progress(0,0,false,false);
    sendPlan();
    pending.splice(0).forEach(function(out) {
        if (!out.perchClosed) { out.writeHead(409); out.end(); }
    });
    return true;
}
function announce(mode) {
    selection = {mode:mode,nativeWebm:!!video.nativeWebm,normalPreroll:mode === 'vp9' && video.normalPreroll,duration:duration,seek:seek,serial:serial,rate:rate,
        start:mode === 'vp9' ? video[videoFragmentAt(seek)].start : 0};
    selection.requested = requestedLabel;
    selection.quality = chosenLabel;
    selection.strictPin = strictPin;
    selection.substituted = substituted;
    sendPlan();
}
function cancelMux() {
    generation++;
    children.forEach(function(c) {
        if (c.streaming && c.exitCode == null) c.kill('SIGKILL');
    });
    if (mux) {
        var last = mux;
        mux = null;
        if (last.exitCode == null) last.kill('SIGKILL');
        // Its stale close callback cannot end the previous response.
        // Release the player connection even if it is still waiting on init.
        var previous = last.perchOutput;
        if (previous && !previous.perchClosed && !previous.finished) previous.end();
    }
}
function recover(reason) {
    if (strictPin) return blockQuality('The requested track could not play.');
    if (!fallback) return false;
    substituted = true;
    if (!requestedLabel) requestedLabel = chosenLabel;
    console.error('Perch fallback to AVC: ' + reason);
    cancelMux();
    var resume = fallback;
    fallback = null;
    selection = null;
    resume();
    return true;
}
// Only touch the known FFmpeg VP9 TrackEntry for the opt-in rendition.
// Replace DefaultDuration with equal-length EBML Void. Keep packet PTS,
// audio timing, segment duration and offsets intact.
function omitQhdDuration(b) {
    var prefix = 'V_VP9\x83\x81\x01\x23\xe3\x83\x83';
    var at = b.toString('binary').indexOf(prefix);
    if (at < 0 || at+prefix.length+3 > b.length) throw Error('VP9 timing header');
    var pos = at + prefix.length;
    var ns = b[pos]*65536 + b[pos+1]*256 + b[pos+2];
    // FFmpeg reported 16,664,000 ns (~60.01 fps) for a live 60 fps
    // Perch 1080p track. This optional field is estimated from samples.
    if (ns < 16664000 || ns > 16684000) throw Error('Unexpected VP9 timing ns=' + ns);
    b.write('ec850000000000',pos-4,7,'hex');
}
function timedHeader(b, seconds) {
    // Preserve the Info element's length and offsets, using seven bytes of
    // FFmpeg's WritingApp tag for a float32 Duration in milliseconds.
    var h = b.toString('binary'), m = /WA([\x8b-\xfe])Lavf/.exec(h);
    if (!m || h.indexOf('\x2a\xd7\xb1\x83\x0f\x42\x40') < 0) throw Error('WebM header');
    var end = m.index + 3 + m[1].charCodeAt(0) - 128;
    if (end > b.length) throw Error('WebM header length');
    b[m.index+2] -= 7;
    b.write('448984',end-7,3,'hex');
    b.writeFloatBE(seconds*1000,end-4);
}
function fragmentAt(track,seconds) {
    // Both index parsers produce continuous, ordered half-open intervals.
    // Keep the final fragment for an exact end-of-title seek.
    var lo = 0, hi = track.length - 1;
    while (lo < hi) {
        var mid = (lo + hi) >> 1;
        if (track[mid].end <= seconds) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}
// A sender can return the saved keyframe one millisecond early on
// reconnect. Allow for that and rounding of the millisecond URL.
function videoFragmentAt(seconds) {
    return fragmentAt(video,seconds + 0.002);
}
// A seek sends a subset of the original file without its cue table.
// Mark the EBML Segment size unknown, retaining the original field width.
function liveWebmInit(bytes) {
    function sizeAt(pos) {
        var flag = 128, width = 1;
        while (flag && !(bytes[pos] & flag)) { flag >>= 1; width++; }
        if (!flag || pos+width > bytes.length) throw Error('WebM size field');
        return {flag:flag,width:width};
    }
    if (bytes.length < 12 || bytes.readUInt32BE(0) !== 0x1a45dfa3) throw Error('WebM init');
    var ebml = sizeAt(4), n = bytes[4] & (ebml.flag-1);
    for (var i=1; i<ebml.width; i++) n = n*256+bytes[4+i];
    var pos = 4+ebml.width+n;
    if (pos+5 > bytes.length || bytes.readUInt32BE(pos) !== 0x18538067) throw Error('WebM Segment');
    pos += 4;
    var segment = sizeAt(pos);
    bytes[pos] = 2*segment.flag-1;
    for (i=1; i<segment.width; i++) bytes[pos+i] = 255;
    return bytes;
}
function streamVP9(out,index,skip,records) {
    cancelMux();
    var epoch = generation, start = video[index].start;
    var opened = Date.now(), firstByte = {video:-1, audio:-1};
    // Both pipes already start near the requested fragment. Rebase their
    // common timeline before encoding. An output -ss can consume the whole
    // seek interval again from AAC and block the VP9 pipe on long titles.
    // Trim audio before the new timeline origin with atrim.
    var shift = (-start).toFixed(6);
    // Compress only the muted lead-in. Keep every VP9 reference frame,
    // then align the original cadence with the trimmed audio timeline.
    var timing = skip ? ['-bsf:v','setts=ts=max(TS/2\\,TS-' + skip + '/TB)'] : [];
    var c = mux = records ? child('./smp-vod-mux', [video.nativeWebm ? 'matroska' : 'mov',
        String(video.sourceFps)]) : child('./ffmpeg', ['-nostdin','-v','error','-copyts',
        '-itsoffset',shift,'-f',video.nativeWebm ? 'matroska' : 'mov','-i','pipe:0',
        '-itsoffset',(-(start+skip)).toFixed(6),'-f','mov','-i','pipe:3',
        '-af','atrim=start=0','-map','0:v:0','-map','1:a:0','-c:v','copy'].concat(timing,[
        '-ac','2','-ar','48000','-c:a','vorbis','-strict','experimental','-b:a','128k',
        '-f','webm','-live','1','-cluster_time_limit','500','-flush_packets','1','pipe:1']));
    c.perchOutput = out;
    // Each seek opens a new stream at a video sync fragment. Do not let a
    // cancelled download feed a later seek or invalidate the replacement.
    function feed(pipe,track,i,kind) {
        var init = true, first = i;
        pipe.on('error',function(){});
        function next() {
            if (generation !== epoch || stopped || mux !== c) return;
            if (i >= track.length) return pipe.end();
            var part = init ? track.init : track[i++].part;
            // One immutable EXT-X-MAP per VOD track. Reuse it on seek
            // instead of starting two extra curl processes per WebM load.
            var save = init ? function(bytes) { part.bytes = bytes; } : null;
            init = false;
            if (part.bytes) return pipe.write(part.bytes, guard(next));
            if (track.nativeWebm && part === track.init) {
                return download(part.url,null,function(bytes) {
                    if (mux !== c) return;
                    part.bytes = liveWebmInit(bytes);
                    pipe.write(part.bytes,guard(next));
                },0,null,epoch,null,null,'video init',false,part);
            }
            var request = download(part.url,part.range,next,0,null,epoch,pipe,save,
                kind + (i === first ? ' init' : ' media'),false,track.nativeWebm ? part : null);
            // Time only the first media data, excluding the map itself.
            if (i === first+1) request.stdout.once('data',function() {
                firstByte[kind] = Date.now()-opened;
            });
        }
        next();
    }
    feed(c.stdin,video,index,'video');
    feed(c.stdio[3],audio,fragmentAt(audio,Math.max(0,start-0.05)),'audio');
    var header = records ? null : new Buffer(0);
    c.stdout.on('data',guard(function(b) {
        if (epoch !== generation) return;
        if (header) {
            header = Buffer.concat([header,b]);
            if (header.length < 1024) return;
            timedHeader(header,duration-start-skip);
            if (video.vp9At60) omitQhdDuration(header);
            console.error('Perch WebM header ready, seconds=' + (duration-start-skip) +
                ' videoMs=' + firstByte.video + ' audioMs=' + firstByte.audio +
                ' headerMs=' + (Date.now()-opened));
            b = header;
            header = null;
        }
        if (!out.write(b)) c.stdout.pause();
    }));
    out.on('drain',function() { if (mux === c) c.stdout.resume(); });
    out.on('close',function() { if (mux === c) cancelMux(); });
    c.on('close',guard(function(code) {
        if (epoch !== generation) return;
        mux = null;
        if (records && code) { out.destroy(); return; }
        if (code || header) fail('WebM mux failed');
        if (!out.perchClosed) out.end();
    }));
}

// The master download and webOS player launch run concurrently.
// The player chooses the frame-rate limit via its first playlist request.
var maxHDFrameRate, chooseTracks, allowVP9 = false, preferQhd60 = false;
function selectWhenReady() {
    if (!caps || !chooseTracks || !maxHDFrameRate) return;
    var select = chooseTracks;
    chooseTracks = null;
    select(maxHDFrameRate);
}
// Optional Perch v1. Only the already selected HLS rendition is eligible.
// Keep the sender session and every URL under the verified LAN master.
var nativeTrial = false;
var profile = JSON.stringify({version:1,preferred:'webm',hdr:[],audio:['AAC'],
    video:[{codec:'VP9',containers:['webm'],width:3840,height:2160,fps:30,
        bitrate:30000000,profiles:['vp09.00']}]});
function nativeJSON(url, limit, done) {
    var finished = false, chunks = [], count = 0;
    function complete(value) {
        if (finished) return;
        finished = true;
        clearTimeout(timer);
        if (!value) req.abort();
        done(value);
    }
    var options = urls.parse(url);
    options.headers = {'X-Perch-Capabilities':profile};
    var req = http.get(options, function(res) {
        res.on('error',function() { complete(null); });
        if (res.statusCode !== 200) return complete(null);
        res.on('data',function(b) {
            count += b.length;
            if (count > limit) return complete(null);
            chunks.push(b);
        });
        res.on('end',function() {
            var result;
            try { result = JSON.parse(Buffer.concat(chunks).toString('utf8')); } catch (e) {}
            complete(result);
        });
    });
    var timer = setTimeout(function() { complete(null); },4000);
    req.on('error',function() { complete(null); });
}
function nativeTrack(master, item, done) {
    var match = /^(\d{1,8})\.m3u8$/.exec(item.video);
    if (!match || item.vp9At60) return done(null);
    var id = Number(match[1]), prefix = 'native-' + id + '-';
    nativeJSON(resolve(master,'receiver-v1.json'),65536,function(offer) {
        if (!offer || offer.version !== 1 || !Array.isArray(offer.webm) ||
            !offer.webm.some(function(v) {
                return v && v.itag === id && v.uri === prefix+'index.json' &&
                    v.width+'x'+v.height === item.size && typeof v.fps === 'number' &&
                    Math.abs(v.fps-item.fps) < 0.001 && v.range === 'SDR' &&
                    /^vp09\.00\.\d{2}\.08(?:\.|$)/i.test(v.codecs);
            })) return done(null);
        nativeJSON(resolve(master,prefix+'index.json'),4194304,function(index) {
            function integer(n,max) { return typeof n === 'number' && n >= 0 && n <= max && n === Math.floor(n); }
            if (!index || index.version !== 1 || index.init !== prefix+'init.webm' ||
                !integer(index.scaleNS,1e9) || !index.scaleNS || !Array.isArray(index.clusters) ||
                !index.clusters.length || index.clusters.length > 40000) return done(null);
            var result = [], prev = 0, scale = index.scaleNS / 1e9;
            for (var i=0; i<index.clusters.length; i++) {
                var c = index.clusters[i];
                if (!c || c.start !== prev || !integer(c.end,9007199254740991) ||
                    c.end <= prev || (c.end-prev)*scale > 120 ||
                    !integer(c.bytes,33554432) || !c.bytes || c.uri !== prefix+i+'.webm') return done(null);
                result.push({start:prev*scale,end:c.end*scale,
                    part:{url:resolve(master,c.uri),expected:c.bytes}});
                prev = c.end;
            }
            result.init = {url:resolve(master,index.init)};
            result.nativeWebm = true;
            done(result);
        });
    });
}
function load(master) {
    detect();
    var u = urls.parse(master);
    if (u.hostname !== sender || u.protocol !== 'http:' || u.auth || !(Number(u.port) >= 1024) ||
        !/^\/v\/[a-zA-Z0-9_-]+\/master(-\d+)?\.m3u8$/.test(u.pathname)) throw Error('Unexpected Perch URL');
    // Perch pins a specific track with master-<itag>.m3u8. Retain that
    // choice while reading the full master for compatible fallbacks.
    var pin = /\/master-(\d+)\.m3u8$/.exec(u.pathname);
    var requested = pin ? pin[1] + '.m3u8' : null;
    master = resolve(master, 'master.m3u8');
    playlist(resolve(master, master), function (text) {
        if (!/^#EXTM3U/.test(text) || /#EXT-X-SESSION-KEY/.test(text)) throw Error('Unsupported master');
        chooseTracks = function(limit) {
            strictPin = !!pin && !allowSubstitution;
            var reason = 'This track is unavailable on this TV.';
            if (pin) requestedLabel = 'Requested track';
            var lines = text.split(/\r?\n/), groups = Object.create(null), best, uhd, pinnedVP9, pinnedAVC;
            // Audio declarations may follow the video variants in a master.
            lines.forEach(function (s) {
                if (!/^#EXT-X-MEDIA:/.test(s)) return;
                var a = attrs(s), group = a['GROUP-ID'];
                if (a.TYPE === 'AUDIO' && group && a.URI &&
                    (!groups[group] || a.DEFAULT === 'YES')) groups[group] = a.URI;
            });
            lines.forEach(function (s,i) {
                if (!/^#EXT-X-STREAM-INF:/.test(s)) return;
                var a = attrs(s), dimensions = /^(\d+)x(\d+)$/.exec(a.RESOLUTION);
                if (!dimensions || !groups[a.AUDIO] || !lines[i+1] || lines[i+1][0] === '#') return;
                var width = Number(dimensions[1]), height = Number(dimensions[2]);
                var fps = Number(a['FRAME-RATE'] || 0), bitrate = Number(a.BANDWIDTH);
                var pinned = requested && lines[i+1] === requested;
                if (pinned) {
                    requestedLabel = formatLabel(a);
                    if (/^av01/i.test(a.CODECS)) reason = 'AV1 playback is unavailable on this TV.';
                    else if (a['VIDEO-RANGE'] && a['VIDEO-RANGE'] !== 'SDR') reason = 'Choose an SDR track.';
                    else if (/^vp09/i.test(a.CODECS)) {
                        if (!allowVP9) reason = 'Perch VP9 is off in the TV settings.';
                        else if (height > 1440 && fps > 30 &&
                                 !(width === 3840 && height === 2160 && fps >= 59.94 && fps <= 60))
                            reason = 'Choose 4K at up to 30 fps or 3840x2160 at 59.94–60 fps.';
                        else if (height === 1440 && fps > 30 && !preferQhd60)
                            reason = 'Enable Prefer 1440p60 in the TV settings.';
                        else if (height === 1080 && fps > 30 && !preferQhd60 && limit !== 60)
                            reason = 'Enable Perch 1080p at 60 fps in the TV settings.';
                    }
                }
                if (pinned) console.error('Perch requested format ' + width + 'x' + height +
                    ' fps=' + fps + ' bandwidth=' + bitrate + ' vp9=' + allowVP9 +
                    ' prefer1440p60=' + preferQhd60 + ' native=' + nativeTrial +
                    ' sdr=' + (!a['VIDEO-RANGE'] || a['VIDEO-RANGE'] === 'SDR'));
                // Only the requested rendition can exceed Auto's bitrate budget.
                var qhd60 = preferQhd60 && width === 2560 && height === 1440 &&
                    fps >= 59.94 && fps <= 60 && (pinned || bitrate <= 18000000);
                // An explicit 1080p60 VP9 selection can use the same timing
                // workaround. Do not promote this track in Auto.
                var hd60 = pinned && (preferQhd60 || limit === 60) &&
                    width === 1920 && height === 1080 && fps >= 59.94 && fps <= 60;
                // Experimental. Never promote 4K60 in Auto or as a substitute.
                var uhd60 = pinned && width === 3840 && height === 2160 &&
                    fps >= 59.94 && fps <= 60;
                var vp9At60 = !!(qhd60 || hd60 || uhd60);
                if (allowVP9 && caps.uhd && caps.vp9 && caps.vorbis &&
                    (height > 1080 || (pinned && height > 0)) && height <= 2160 && width > 0 && width <= 3840 &&
                    fps > 0 && (fps <= 30 || vp9At60) &&
                    bitrate > 0 && isFinite(bitrate) && (pinned || bitrate <= 30000000) &&
                    (!a['VIDEO-RANGE'] || a['VIDEO-RANGE'] === 'SDR') &&
                    /^vp09\.00\.\d{2}\.08(?:\.|,)/i.test(a.CODECS) && /mp4a/i.test(a.CODECS)) {
                    var vp = {label:formatLabel(a),qhd60:qhd60,hd60:hd60,vp9At60:vp9At60,pixels:width*height,bitrate:bitrate,size:a.RESOLUTION,
                              fps:fps,video:lines[i+1],audio:groups[a.AUDIO]};
                    if (pinned) pinnedVP9 = vp;
                    if (!uhd || (qhd60 && !uhd.qhd60) || (qhd60 === uhd.qhd60 &&
                        (vp.pixels > uhd.pixels || (vp.pixels === uhd.pixels && bitrate > uhd.bitrate))))
                        uhd = vp;
                }
                if (!(width > 0 && width <= 1920 && height > 0 && height <= 1080 && bitrate > 0)) return;
                // The experimental ceiling is available to local fixture runs only.
                var lowLimit = sender === '127.0.0.1' && process.argv[3] === '--probe-120' ? 120 : 60;
                if (!(fps >= 0 && fps <= (height > 720 ? limit : lowLimit))) return;
                if (a['VIDEO-RANGE'] && a['VIDEO-RANGE'] !== 'SDR') return;
                if (!/avc[13]/i.test(a.CODECS) || !/mp4a/i.test(a.CODECS)) return;
                var pixels = width * height;
                var avc = {label:formatLabel(a),pixels:pixels, bitrate:bitrate, size:a.RESOLUTION, fps:fps,
                           video:lines[i+1], audio:groups[a.AUDIO]};
                if (pinned) pinnedAVC = avc;
                if (!best || pixels > best.pixels || (pixels === best.pixels &&
                    (fps > best.fps || (fps === best.fps && bitrate > best.bitrate)))) best = avc;
            });
            function prepare(item,isVP9) {
                chosenLabel = item.label;
                console.error('Perch ' + (isVP9 ? 'VP9/Vorbis ' : 'H.264/AAC ') +
                    item.size + ' fps=' + (item.fps || 'unknown'));
                var selected = /^(\d+)\.m3u8$/.exec(item.video);
                if (selected) console.error('Perch selected itag=' + selected[1]);
                var v = resolve(master,item.video), a = resolve(master,item.audio);
                function useVideo(vtrack) {
                    video = vtrack;
                    video.vp9At60 = !!item.vp9At60;
                    // Avoid feeding the UF850V a 4K60 burst on 4K30 seeks.
                    video.sourceFps = ({'23.976':'24000/1001','29.97':'30000/1001',
                                        '59.94':'60000/1001'})[String(item.fps)] || item.fps;
                    video.normalPreroll = !!item.hd60 || (item.size === '3840x2160' && item.fps >= 29.97);
                    readTrack(a,function(atrack) {
                        audio = atrack;
                        duration = video[video.length-1].end;
                        if (isVP9) {
                            if (Math.abs(audio[audio.length-1].end-duration)>1)
                                throw Error('Track duration mismatch');
                            announce('vp9');
                        } else {
                            publish();
                            announce('avc');
                        }
                    });
                }
                if (!nativeTrial || !isVP9) return readTrack(v,useVideo,isVP9);
                nativeTrack(master,item,function(track) {
                    if (!track) {
                        console.error('Perch native WebM unavailable, using HLS');
                        return readTrack(v,useVideo,true);
                    }
                    console.error('Perch native WebM clusters=' + track.length);
                    useVideo(track);
                });
            }
            if (pin) {
                console.error('Perch requested itag=' + pin[1] +
                    (pinnedAVC || pinnedVP9 ? ' accepted' : strictPin ? ' rejected' : ' unavailable or unsupported, using Auto'));
                if (!pinnedAVC && !pinnedVP9) {
                    if (strictPin || (!uhd && !best)) return blockQuality(reason);
                    substituted = true;
                }
                if (pinnedAVC) return prepare(pinnedAVC,false);
                if (pinnedVP9) uhd = pinnedVP9;
            }
            if (uhd) {
                if (best && !strictPin) fallback = function() { prepare(best,false); };
                prepare(uhd,true);
            } else if (best) prepare(best,false);
            else throw Error('No compatible Perch rendition');
        };
        selectWhenReady();
    }, 3);
}

function publish() {
    var longest = 0, lines = [];
    video.forEach(function(v,i) {
        var seconds = v.end - v.start;
        longest = Math.max(longest, seconds);
        lines.push('#EXTINF:' + seconds.toFixed(6) + ',', i + '.ts');
    });
    duration = video[video.length-1].end;
    manifest = '#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-PLAYLIST-TYPE:VOD\n#EXT-X-TARGETDURATION:' +
        Math.ceil(longest) + '\n#EXT-X-MEDIA-SEQUENCE:0\n' + lines.join('\n') + '\n#EXT-X-ENDLIST\n';
    pending.splice(0).forEach(function(out) { reply(out, manifest); });
}
// Cache by fragment identity, including AAC fragments shared by adjacent TS files.
function remember(item, data) {
    while (cache.length && cached + data.length > 12582912) {
        var old = cache.shift();
        cached -= old.data.length;
        delete old.data;
    }
    cached += data.length;
    item.data = data;
    cache.push(item);
}
function input(pipe, parts) {
    pipe.on('error', function() {});
    function next() {
        if (!parts.length) return pipe.end();
        var part = parts.shift();
        if (part.data) return pipe.write(part.data, next);
        download(part.url, part.range, function(b) {
            remember(part,b);
            pipe.write(b,next);
        }, 0, null, generation, null, null, 'AVC path');
    }
    next();
}
function pump() {
    if (busy || !queue.length) return;
    var job = queue.shift(), v = video[job.index];
    if (job.out.perchClosed) return pump();
    if (v.data) { reply(job.out, v.data); return pump(); }
    busy = true;
    // Keep the source timeline. Split overlapping AAC fragments at packet
    // boundaries using half-open intervals so no packet is played twice.
    var parts = [audio.init], from = v.start - 0.08, to = v.end + 0.08;
    for (var i = fragmentAt(audio,from); i < audio.length && audio[i].start < to; i++) {
        if (audio[i].end > from) parts.push(audio[i].part);
    }
    var drop = "noise=drop='lt(pts*tb," + v.start.toFixed(6) + ")+gte(pts*tb," + v.end.toFixed(6) + ")'";
    var c = child('./ffmpeg', ['-nostdin','-v','error','-copyts','-f','mov','-i','pipe:0',
        '-f','mov','-i','pipe:3','-map','0:v:0','-map','1:a:0','-c','copy','-bsf:v','h264_mp4toannexb',
        '-bsf:a',drop,'-output_ts_offset','1','-mpegts_copyts','1','-mpegts_flags','+initial_discontinuity',
        '-f','mpegts','pipe:1']);
    var chunks = [], bytes = 0;
    c.stdout.on('data',function(b) {
        bytes += b.length;
        if (bytes > 12582912) return fail('Oversize TS');
        chunks.push(b);
    });
    c.on('close',guard(function(code) {
        if (code || !bytes) return fail('Remux failed');
        remember(v,Buffer.concat(chunks));
        reply(job.out,v.data);
        busy = false;
        pump();
    }));
    input(c.stdin,[video.init,v.part]);
    input(c.stdio[3],parts);
}
function reply(out,data) {
    if (out.perchClosed) return;
    out.setHeader('Content-Length',typeof data === 'string' ? Buffer.byteLength(data, 'utf8') : data.length);
    out.end(data);
}
// A phone scrub sends many positions, even after the rate returns to 1.
// Wait for the last target before rebuilding a non-seekable WebM stream.
var lastSeekAt = 0, dispatched = 0;
var quietUntil = 0, vp9Ready = false, draining = false;
var lastReady = false, readyStart = null, advanced = false;
function progress(t, end, playing, ready) {
    if (!!ready !== lastReady) {
        lastReady = !!ready;
        readyStart = ready ? t : null;
        advanced = false;
        console.error('Perch helper ready=' + (ready ? 1 : 0) + ' position=' + t.toFixed(3));
    } else if (ready && playing && !advanced && t >= readyStart+0.5) {
        advanced = true;
        console.error('Perch helper advancing position=' + t.toFixed(3));
    }
    if (!draining)
        draining = !process.stdout.write(t.toFixed(3)+' '+duration.toFixed(3)+' '+(playing?1:0)+
            ' '+end.toFixed(3)+' '+(ready?1:0)+'\n');
}
function seekTo(value) {
    var vp = selection && selection.mode === 'vp9';
    if (vp) {
        value = Math.min(value, duration);
        var now = Date.now();
        if (serial && Math.abs(value-seek)<0.001 && now<quietUntil) return;
        // A first jump and the start of a slow scrub look identical.
        // Protect the current decoder until the entire window has elapsed.
        quietUntil = now + 320;
        lastSeekAt = now;
        if (vp9Ready) progress(value,0,false,true);
    }
    seek = value;
    serial++;
}
process.stdout.on("drain", function() { draining = false; });
var server = http.createServer(guard(function(req,out) {
    var u = urls.parse(req.url,true), path = u.pathname.slice(token.length);
    out.on('close',function() { out.perchClosed = true; });
    out.setHeader('Cache-Control','no-store');
    if (u.pathname.indexOf(token) !== 0 || ['GET','HEAD'].indexOf(req.method)<0) {
        out.writeHead(404); return out.end();
    }
    if (path === 'select' || path === 'fallback') {
        out.setHeader('Access-Control-Allow-Origin','*');
        if (!maxHDFrameRate) {
            allowSubstitution = u.query.allowFallback === '1';
            allowVP9 = u.query.uhd === '1';
            nativeTrial = allowVP9 && u.query.native === '1';
            preferQhd60 = allowVP9 && u.query.qhd60 === '1';
            maxHDFrameRate = u.query.hd === '60' ? 60 : 30;
            selectWhenReady();
        }
        if (path === 'fallback' && (strictPin || fallback)) recover('player');
        if (selection) return reply(out,JSON.stringify(selection));
        if (planWaiters.length < 6) return planWaiters.push(out);
        out.writeHead(503); return out.end();
    }
    if (selection && selection.mode === 'blocked') {
        if (path === 'state') {
            out.setHeader('Access-Control-Allow-Origin','*');
            return reply(out,JSON.stringify(selection));
        }
        out.writeHead(409); return out.end();
    }
    var movie = /^movie-(\d+)-\d+(?:-(\d+))?\.webm$/.exec(path);
    // Local fixture only. A real player must own a session before activation.
    var records = sender === '127.0.0.1' && process.argv[3] === '--fixture-uhd' &&
        process.argv[4] === '--vod-records' && /^movie-(\d+)-\d+\.smp$/.exec(path);
    if (records) movie = records;
    if (movie && selection && selection.mode === 'vp9') {
        var index = videoFragmentAt(Number(movie[1])/1000);
        console.error('Perch WebM ' + req.method + ' fragment=' + index);
        out.setHeader('Content-Type',records ? 'application/octet-stream' : 'video/webm');
        out.setHeader('Accept-Ranges','none');
        out.useChunkedEncodingByDefault = false;
        out.shouldKeepAlive = false;
        out.setHeader('Connection','close');
        if (req.method === 'HEAD') return out.end();
        var skip = Number(movie[2] || 0) / 1000;
        if (skip > 3 || 2*skip > video[index].end-video[index].start) {
            out.writeHead(400); return out.end();
        }
        return streamVP9(out,index,skip,!!records);
    }
    if (path === 'state') {
        var t = Number(u.query.t), end = Number(u.query.end);
        if (!(end >= 0 && end <= duration + 1)) end = 0;
        var vp = selection && selection.mode === 'vp9';
        var remaining = vp ? Math.max(0,quietUntil-Date.now()) : 0;
        var pendingSeek = remaining > 0;
        var stale = vp && u.query.applied !== undefined && Number(u.query.applied) !== serial;
        if (stale && !pendingSeek && dispatched !== serial) {
            dispatched = serial;
            console.error('Perch dispatch serial=' + serial + ' waitMs=' + (Date.now()-lastSeekAt));
        }
        var ready = u.query.ready === '1';
        // Ignore status from a superseded load. Keep the requested position
        // stationary until the replacement decoder reports its own clock.
        if (selection && !pendingSeek && !stale && t >= 0 && t <= duration + 1) {
            if (vp && ready) vp9Ready = true;
            if (!vp || ready || !vp9Ready)
                progress(t,end,u.query.play === '1',ready || (!vp && t > 0));
        }
        out.setHeader('Access-Control-Allow-Origin','*');
        return reply(out,JSON.stringify({rate:rate,seek:seek,serial:serial,mode:selection && selection.mode,
            normalPreroll:vp && video.normalPreroll,pending:pendingSeek,pendingMs:remaining,start:vp ? video[videoFragmentAt(seek)].start : 0}));
    }
    if ((path === 'perch.m3u8' || path === 'perch60.m3u8') && pending.length < 8) {
        if (!maxHDFrameRate) maxHDFrameRate = path === 'perch60.m3u8' ? 60 : 30;
        selectWhenReady();
        out.setHeader('Content-Type','application/vnd.apple.mpegurl');
        if (manifest) return reply(out,manifest);
        return pending.push(out);
    }
    var n = parseInt(path,10);
    if (manifest && /^\d+\.ts$/.test(path) && video[n] && queue.length < 12) {
        out.setHeader('Content-Type','video/mp2t');
        queue.push({index:n,out:out});
        return pump();
    }
    out.writeHead(404); out.end();
}));
var buffer = '', started = false;
process.stdin.on('data',guard(function(b) {
    buffer += b.toString();
    var lines = buffer.split('\n');
    buffer = lines.pop();
    lines.forEach(function(line) {
        if (!started) { started = true; return load(line); }
        var value = Number(line.slice(1));
        if (line[0] === 'r') rate = value ? 1 : 0;
        if (line[0] === 's' && value >= 0 && isFinite(value)) seekTo(value);
    });
}));
process.stdin.resume();
server.listen(0,'127.0.0.1',function() {
    process.stdout.write('http://127.0.0.1:' + server.address().port + token + 'perch.m3u8\n');
});
