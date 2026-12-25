// Sender-local HLS. Only the sender can resolve its own loopback URLs.
// No outbound HTTP requests. One outstanding request at a time on fd 0/1.
'use strict';
var http=require('http'), urls=require('url'), crypto=require('crypto');
var prefix='/'+crypto.randomBytes(16).toString('hex')+'/';
var sources=[], paths=Object.create(null), current=null, queue=[], first;
var input=[], length=0, need=0, header='', root;

function reference(base,value) {
    if (!value || /[\x00-\x20"\\#]/.test(value)) throw Error('URI');
    var absolute=urls.resolve(base,value), u=urls.parse(absolute);
    if (u.protocol!==root.protocol || u.host!==root.host || u.auth || absolute.length>900)
        throw Error('origin');
    if (paths[absolute]) return paths[absolute];
    if (sources.length>=4096) throw Error('playlist limit');
    var ext=/[.](m3u8|ts|aac|ac3|ec3|eac3|vtt|webvtt)$/i.exec(u.pathname);
    if (!ext) throw Error('format');
    var path=sources.length+'.'+ext[1].toLowerCase();
    sources.push(absolute);
    paths[absolute]=path;
    return path;
}

function playlist(src,data) {
    if (data.length>524288) throw Error('size');
    var lines=data.toString().split(/\r?\n/);
    if (lines[0]!=='#EXTM3U') throw Error('playlist');
    return new Buffer(lines.map(function(line){
        if (!line) return '';
        if (line[0]!=='#') return reference(src,line);
        if (/^#EXT-X-(KEY|SESSION-KEY|MAP|BYTERANGE|PART|PRELOAD-HINT|SESSION-DATA|CONTENT-STEERING)/.test(line))
            throw Error('unsupported');
        if (/URI\s*=/i.test(line)) {
            if (!/^#EXT-X-(MEDIA|I-FRAME-STREAM-INF):/.test(line)) throw Error('URI tag');
            var match=/(?:^|[:,])URI="([^"]+)"/.exec(line);
            if (!match || line.match(/URI\s*=/ig).length!==1) throw Error('attribute');
            return line.replace('URI="'+match[1]+'"','URI="'+reference(src,match[1])+'"');
        }
        return line;
    }).join('\n'));
}

function reply(job,b) {
    var out=job.out;
    if (!b || !b.length) {out.writeHead(502);out.end();return;}
    var mime={m3u8:'application/vnd.apple.mpegurl',ts:'video/mp2t',aac:'audio/aac',
              ac3:'audio/ac3',ec3:'audio/eac3',eac3:'audio/eac3',
              vtt:'text/vtt',webvtt:'text/vtt'};
    out.setHeader('Content-Type',mime[job.ext]);
    out.setHeader('Content-Length',b.length);
    out.setHeader('Cache-Control','no-store');
    out.end(b);
}

function pump(){
    if (current || !queue.length) return;
    current=queue.shift();
    process.stdout.write(current.src+'\n');
    current.timer=setTimeout(function(){
        // Terminate this relay rather than misapply a late reply.
        reply(current,null);
        process.exit(1);
    },10000);
}

var server=http.createServer(function(req,out){
    var path=req.url.slice(prefix.length), m=/^(\d+)\.(m3u8|ts|aac|ac3|ec3|eac3|vtt|webvtt)$/.exec(path);
    if (!/^(GET|HEAD)$/.test(req.method) || req.url.indexOf(prefix)!==0 || !m ||
        paths[sources[+m[1]]]!==path || queue.length>=8) {
        out.writeHead(404);out.end();return;
    }
    var job={out:out,src:sources[+m[1]],ext:m[2]};
    if (path==='0.m3u8' && first) {
        reply(job,first);
        // A master is read twice, by the track helper and by the player.
        if (req.method==='GET' && !/^#EXT-X-STREAM-INF:/m.test(first.toString())) first=null;
        return;
    }
    queue.push(job);
    pump();
});

function consume(data){
    if (!root) {
        var original=header;
        root=urls.parse(original);
        if (!/^(https?|mlhls):$/.test(root.protocol) || !/^(localhost|127\.0\.0\.1)$/.test(root.hostname) ||
            root.auth || reference(original,original)!=='0.m3u8') throw Error('base');
        first=playlist(original,data);
        server.listen(0,'127.0.0.1',function(){
            process.stdout.write('http://127.0.0.1:'+server.address().port+prefix+'0.m3u8\n');
        });
    } else {
        if (!current) throw Error('unexpected response');
        clearTimeout(current.timer);
        if (current.ext==='m3u8') {
            try { data=playlist(current.src,data); } catch(e) { data=null; }
        }
        reply(current,data);
        current=null;
        pump();
    }
}
process.stdin.on('end',function(){process.exit(0);});
process.stdin.on('data',function(chunk){
    if (!need) {
        var i=0;
        while (i<chunk.length && chunk[i]!==10) i++;
        header+=chunk.toString('utf8',0,i);
        if (header.length>1024) process.exit(1);
        if (i===chunk.length) return;
        var fields=header.split(' ');
        if (!/^\d+$/.test(fields[0])) process.exit(1);
        need=+fields[0];
        if (need>8388608) process.exit(1);
        header=fields[1] || '';
        chunk=chunk.slice(i+1);
    }
    length+=chunk.length;
    if (length>need) process.exit(1);
    input.push(chunk);
    if (length===need) {
        try { consume(Buffer.concat(input)); } catch(e){ process.exit(1); }
        input=[];length=need=0;header='';
    }
});
