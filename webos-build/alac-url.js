// One sender-owned M4A per helper. The only URL seen by the decoder is a
// random loopback path. Remote ranges cannot redirect or change origin.
'use strict';
var parseMoov = require('./alac-info').parseMoov;
var spawn = require('child_process').spawn;

function wavHeader(info) {
    var stride = info.bits / 4, bytes = info.frames * stride;
    var h = new Buffer(44);
    h.write('RIFF',0); h.writeUInt32LE(bytes + 36,4);
    h.write('WAVEfmt ',8); h.writeUInt32LE(16,16);
    h.writeUInt16LE(1,20); h.writeUInt16LE(2,22);
    h.writeUInt32LE(info.rate,24); h.writeUInt32LE(info.rate * stride,28);
    h.writeUInt16LE(stride,32); h.writeUInt16LE(info.bits,34);
    h.write('data',36); h.writeUInt32LE(bytes,40);
    return h;
}

function interval(header, size) {
    if (!header) return [0,size];
    var m = /^bytes=(\d*)-(\d*)$/.exec(header);
    if (!m || !(m[1] || m[2])) return null;
    var lo = m[1] ? Number(m[1]) : Math.max(0,size-Number(m[2]));
    var hi = m[1] && m[2] ? Math.min(size,Number(m[2])+1) : size;
    return lo < hi ? [lo,hi] : null;
}

exports.open = function(u, request, local, ready) {
    var size = 0, info, header, cancelled = false, probing, jobs = [], sources = 0;
    var secret = require('crypto').randomBytes(16).toString('hex');
    function cancel() {
        cancelled = true;
        if (probing) probing.abort();
        jobs.slice().forEach(function(job){ job.kill('SIGKILL'); });
    }
    function fail() {
        if (!cancelled && !info) { cancel(); ready(null); }
    }
    // Probe top-level box headers only. Skip mdat even for tail-indexed files.
    function read(pos, length, cb) {
        if (cancelled || (size && pos+length>size)) return fail();
        var last = pos+length-1;
        probing = request(u,'GET',{Range:'bytes='+pos+'-'+last},function(res) {
            var m = /^bytes (\d+)-(\d+)\/(\d+)$/.exec(res.headers['content-range']);
            if (cancelled || res.statusCode !== 206 || !m || +m[1] !== pos || +m[2] !== last ||
                +m[3] <= last || +m[3] > 0xffffffff || (size && size !== +m[3]) ||
                Number(res.headers['content-length']) !== length) {
                res.destroy(); return fail();
            }
            size = +m[3];
            var buf = new Buffer(length), used = 0;
            res.on('data',function(b) {
                if (used+b.length>length) return fail();
                b.copy(buf,used); used+=b.length;
            });
            res.on('end',function(){
                if (used !== length) return fail();
                probing = null;
                if (!cancelled) cb(buf);
            });
        },fail);
    }
    function box(pos, left) {
        if (!left) return fail();
        read(pos,8,function(h){
            var n = h.readUInt32BE(0), type = h.toString('ascii',4,8);
            if (!pos && type !== 'ftyp') return fail();
            if (n === 1 && type !== 'moov') {
                return read(pos+8,8,function(ext) {
                    var length = ext.readUInt32BE(4);
                    if (ext.readUInt32BE(0) || length<16) return fail();
                    box(pos+length,left-1);
                });
            }
            if (n<8 || pos+n>size) return fail();
            if (type !== 'moov') return box(pos+n,left-1);
            if (n>4194304) return fail();
            read(pos,n,function(data){
                var parsed = parseMoov(data);
                if (!parsed || parsed.frames * (parsed.bits/4) > 0xffffffff-36) return fail();
                info = parsed;
                header = wavHeader(info);
                console.error('ALAC URL stereo '+info.bits+' bit '+info.rate+' Hz');
                ready({wav:true, bits:info.bits, rate:info.rate, duration:info.frames/info.rate},serve);
            });
        });
    }
    function serve(path, req, out) {
        if (cancelled || (path !== 'audio.wav' && path !== secret)) return false;
        var wav = path === 'audio.wav';
        var total = wav ? 44 + info.frames * (info.bits/4) : size;
        var range = interval(req.headers.range,total);
        if (!range) {
            out.writeHead(416,{'Content-Range':'bytes */'+total}); out.end(); return true;
        }
        if (wav ? jobs.length >= 3 : sources >= 6) {
            out.writeHead(503); out.end(); return true;
        }
        var lo = range[0], hi = range[1];
        out.setHeader('Content-Length',hi-lo);
        out.setHeader('Content-Type',wav ? 'audio/wav' : 'audio/mp4');
        out.setHeader('Accept-Ranges','bytes');
        if (req.headers.range) out.setHeader('Content-Range','bytes '+lo+'-'+(hi-1)+'/'+total);
        out.writeHead(req.headers.range ? 206 : 200);
        if (req.method === 'HEAD') out.end();
        else if (wav) decode(lo,hi,out);
        else relay(lo,hi,out);
        return true;
    }
    function relay(lo,hi,out) {
        var closed = false;
        sources++;
        function stop() {
            if (closed) return;
            closed = true; sources--;
            if (upstream) upstream.abort();
        }
        function error() { if (!closed) { stop(); out.destroy(); } }
        out.on('close',stop); out.on('finish',stop);
        var expected = 'bytes '+lo+'-'+(hi-1)+'/'+size;
        var upstream = request(u,'GET',{Range:'bytes='+lo+'-'+(hi-1)},function(res) {
            if (closed || res.statusCode !== 206 || res.headers['content-range'] !== expected ||
                Number(res.headers['content-length']) !== hi-lo) {
                res.destroy(); return error();
            }
            res.pipe(out);
        },error);
    }
    function decode(lo,hi,out) {
        if (lo<44) out.write(header.slice(lo,Math.min(44,hi)));
        if (hi<=44) return out.end();
        var offset = Math.max(0,lo-44), stride = info.bits/4;
        var skip = offset % stride, remaining = hi-44-offset;
        var format = 's'+info.bits+'le';
        var args = ['-nostdin','-v','error','-protocol_whitelist','http,tcp','-f','mov'];
        if (offset >= stride) args.push('-ss',(Math.floor(offset/stride)/info.rate).toFixed(9));
        args.push('-i',local+secret,'-map','0:a:0','-vn','-ac','2','-ar',String(info.rate),
                  '-c:a','pcm_'+format,'-f',format,'pipe:1');
        var child = spawn('./ffmpeg',args,{stdio:['ignore','pipe','ignore'],env:{LC_ALL:'C'}});
        jobs.push(child);
        var ended = false;
        function stop() {
            if (ended) return;
            ended = true;
            if (child.pid && child.exitCode === null) child.kill('SIGKILL');
        }
        function error() { if (!ended) { stop(); out.destroy(); } }
        out.on('close',stop);
        out.on('drain',function(){ if (!ended) child.stdout.resume(); });
        child.on('error',error);
        child.on('close',function(){
            var i = jobs.indexOf(child);
            if (i>=0) jobs.splice(i,1);
            if (remaining) error();
        });
        child.stdout.on('error',error);
        child.stdout.on('data',function(b){
            if (ended) return;
            var start = Math.min(skip,b.length);
            skip -= start;
            var n = Math.min(remaining,b.length-start);
            remaining -= n;
            if (n && !out.write(b.slice(start,start+n))) child.stdout.pause();
            if (!remaining) { stop(); out.end(); }
        });
    }
    box(0,16);
    return cancel;
};
