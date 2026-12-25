// webOS 2 Node 0.10. Serve one clear, finite HEVC transport stream as a
// seekable file. The renderer selects the sender or a configured LAN origin.
'use strict';
var http = require('http'), urls = require('url'), fs = require('fs');
var peer = process.argv[2], relay = false, token, base, parts, total = 0, duration = 0;
var masterPlan, serveMaster, cancelMaster, serveAudio, cancelAudio;
var playlist = false, started = false, done = false, waiters = [], active = 0;
var agent = new http.Agent({maxSockets: 6});
function resolved(uri) {
    if (!uri || /[\x00-\x20\\#]/.test(uri)) throw Error('URI');
    var u = urls.parse(urls.resolve(base,uri));
    if (u.protocol !== 'http:' || u.hostname !== peer || u.auth ||
        u.port !== urls.parse(base).port || !(Number(u.port) >= 1024)) throw Error('origin');
    return u;
}
function request(u,method,headers,cb,fail) {
    var req = http.request({host:peer,port:u.port,path:u.path,method:method,agent:agent,headers:headers},function(res) {
        res.on('error',fail);
        res.on('aborted',fail);
        cb(res);
    });
    req.on('error',fail);
    req.setTimeout(6000,function(){req.abort();fail();});
    req.end();
    return req;
}
function plan(out) {
    out.setHeader('Access-Control-Allow-Origin','*');
    out.setHeader('Content-Type','application/json');
    out.end(JSON.stringify(masterPlan || {ts:!!parts,duration:parts ? duration : 0,hls:playlist}));
}
function finish(index) {
    if (done) return;
    done = true;
    parts = index;
    if (parts) console.error('HLS HEVC transport stream parts='+parts.length+' bytes='+total);
    waiters.forEach(plan);
    waiters = [];
}
function nativePlayer() {
    if (!done && cancelAudio) cancelAudio();
    if (!done && cancelMaster) cancelMaster();
    finish(null);
}
function inspectMaster(text) {
    cancelMaster = require('./hls-master').open(base,peer,text,function(info,serve,listed){
        if (done) return;
        playlist=playlist || !!listed;
        masterPlan=info;
        serveMaster=serve;
        finish(null);
    },process.argv[3]==='dolby');
}

// Read the PMT stream types, never guess from the extension or resolution.
function hevc(b) {
    var pmt = -1;
    for (var i=0; i+188<=b.length; i+=188) {
        if (b[i]!==0x47) return false;
        if (!(b[i+1]&64) || !(b[i+3]&16)) continue;
        var pid = (b[i+1]&31)*256+b[i+2];
        if (pid!==0 && pid!==pmt) continue;
        var j=i+4;
        if (b[i+3]&32) j+=1+b[j];
        if (j>=i+188) continue;
        j+=1+b[j];
        if (j+12>i+188) continue;
        var end=j+3+((b[j+1]&15)*256+b[j+2])-4;
        if (end>i+188) continue;
        if (!pid && b[j]===0 && j+12<=end)
            pmt=(b[j+10]&31)*256+b[j+11];
        if (pid===pmt && b[j]===2) {
            var k=j+12+((b[j+10]&15)*256+b[j+11]);
            while (k+5<=end) {
                if (b[k]===0x24) return true;
                k+=5+((b[k+3]&15)*256+b[k+4]);
            }
        }
    }
    return false;
}
function indexParts(list) {
    var next = 0, count = 0;
    function head() {
        if (done || next>=list.length) return;
        var part = list[next++];
        request(part.url,'HEAD',{},function(res) {
            var n = Number(res.headers['content-length']);
            res.resume();
            if (done) return;
            if (res.statusCode!==200 || !(n>0 && n<=67108864) || n%188) return nativePlayer();
            part.size = n;
            if (++count===list.length) {
                list.forEach(function(p){p.start=total;total+=p.size;duration+=p.seconds;});
                finish(list);
            } else head();
        },nativePlayer);
    }
    for (var i=0;i<5;i++) head();
}
function inspect(text) {
    if (done) return;
    playlist=/^#EXTM3U/.test(text);
    if (/^#EXT-X-(?:STREAM-INF|MAP|BYTERANGE):/m.test(text)) return inspectMaster(text);
    // The relay asks the sender for each segment, whole. Do not probe them.
    if (relay) return nativePlayer();
    var seconds = 0, list = [], lines=text.split(/\r?\n/);
    if (lines[0]!=='#EXTM3U' || lines.indexOf('#EXT-X-ENDLIST')<0) return nativePlayer();
    try {
        if (peer!=='127.0.0.1' && !/^\[omxhevcdec\]/m.test(fs.readFileSync('/etc/xdg/gstomx.conf','utf8'))) return nativePlayer();
        lines.forEach(function(line) {
            var info = /^#EXTINF:(\d+(?:\.\d+)?),/.exec(line);
            if (info) {
                if (seconds || !(Number(info[1])>0 && Number(info[1])<=86400)) throw Error('duration');
                seconds = Number(info[1]);
                return;
            }
            if (!line || /^#(?:EXTM3U$|EXT-X-(?:VERSION:|TARGETDURATION:|MEDIA-SEQUENCE:|PLAYLIST-TYPE:VOD$|ENDLIST$|INDEPENDENT-SEGMENTS$|PROGRAM-DATE-TIME:))/.test(line)) return;
            if (line[0]==='#' || !seconds || list.length>=240) throw Error('unsupported');
            list.push({url:resolved(line),seconds:seconds});
            seconds = 0;
        });
    } catch(e) { return nativePlayer(); }
    if (!list.length || seconds) return nativePlayer();
    request(list[0].url,'GET',{Range:'bytes=0-4095'},function(res) {
        if (res.statusCode!==206 || !/^bytes 0-\d+\/\d+$/.test(res.headers['content-range'])) { res.destroy();return nativePlayer(); }
        var b=new Buffer(0);
        res.on('data',function(chunk) {
            if (b.length+chunk.length>4096) {res.destroy();return nativePlayer();}
            b=Buffer.concat([b,chunk]);
        });
        res.on('end',function(){if (hevc(b)) indexParts(list); else nativePlayer();});
    },nativePlayer);
}
function probe() {
    if (peer==='https') return inspectMaster(null);
    var u;
    try {
        u=resolved(base);
    } catch(e) {return nativePlayer();}
    if (/\.m4a$/i.test(u.pathname)) {
        var local = 'http://127.0.0.1:'+server.address().port+'/'+token+'/';
        cancelAudio = require('./alac-url').open(u,request,local,function(info,serve) {
            if (done) return;
            masterPlan = info;
            serveAudio = serve;
            finish(null);
        });
        return;
    }
    if (require('./mp4-index').named(u.pathname)) return inspectMaster(null);
    request(u,'GET',{},function(res){
        if (res.statusCode!==200) {res.destroy();return nativePlayer();}
        var text='';
        res.setEncoding('utf8');
        res.on('data',function(s){
            text+=s;
            if (text.length>262144) {res.destroy();nativePlayer();}
        });
        res.on('end',function(){inspect(text);});
    },nativePlayer);
}

function movie(req,out) {
    var range=req.headers.range, m=range && /^bytes=(\d+)-(\d*)$/.exec(range);
    var start=m ? Number(m[1]) : 0;
    var end=m && m[2] ? Math.min(total,Number(m[2])+1) : total;
    if ((range && !m) || start>=end) {
        out.writeHead(416,{'Content-Range':'bytes */'+total});return out.end();
    }
    if (active>=6) {out.writeHead(503);return out.end();}
    out.setHeader('Content-Type','video/mp2t');
    out.setHeader('Accept-Ranges','bytes');
    out.setHeader('Content-Length',end-start);
    if (range) out.setHeader('Content-Range','bytes '+start+'-'+(end-1)+'/'+total);
    out.writeHead(range ? 206 : 200);
    if (req.method==='HEAD') return out.end();
    var i=0, current, closed=false;
    active++;
    function stop() {
        if (closed) return;
        closed=true;
        active--;
        if (current) current.abort();
    }
    function fail() { if (!closed) {stop();out.destroy();} }
    out.on('close',stop);
    out.on('finish',stop);
    function next() {
        if (closed) return;
        if (start===end) return out.end();
        while (parts[i].start+parts[i].size<=start) i++;
        var p=parts[i], lo=start-p.start, hi=Math.min(p.size,end-p.start)-1;
        var expected='bytes '+lo+'-'+hi+'/'+p.size;
        current=request(p.url,'GET',{Range:'bytes='+lo+'-'+hi},function(res) {
            if (closed) return res.destroy();
            if (res.statusCode!==206 || res.headers['content-range']!==expected ||
                Number(res.headers['content-length'])!==hi-lo+1) return fail();
            res.pipe(out,{end:false});
            res.on('end',function(){
                current=null;
                start=p.start+hi+1;
                next();
            });
        },fail);
    }
    next();
}
if (peer!=='https' && !/^\d+\.\d+\.\d+\.\d+$/.test(peer)) process.exit(1);
var server=http.createServer(function(req,out){
    out.setHeader('Cache-Control','no-store');
    if (req.method==='GET' && req.url==='/'+token+'/plan') {
        if (done) return plan(out);
        if (waiters.length<4) {
            waiters.push(out);
            /* The TV player can use a direct URL without requesting a plan. */
            if (!started) {
                started=true;
                relay=/^http:\/\/127\.0\.0\.1:\d+\/[a-f0-9]{32}\/0\.m3u8$/.test(base);
                setTimeout(nativePlayer,peer==='https' || relay ? 8500 : 3500);
                probe();
            }
            return;
        }
    }
    var prefix='/'+token+'/';
    if (serveAudio && /^(GET|HEAD)$/.test(req.method) && req.url.indexOf(prefix)===0 &&
        serveAudio(req.url.slice(prefix.length),req,out)) return;
    if (serveMaster && /^(GET|HEAD)$/.test(req.method) && req.url.indexOf(prefix)===0 &&
        serveMaster(req.url.slice(prefix.length),out,req)) return;
    if (parts && req.url==='/'+token+'/video.ts' && /^(GET|HEAD)$/.test(req.method))
        return movie(req,out);
    out.writeHead(404);out.end();
});
var input='';
function shutdown() {
    if (cancelAudio) cancelAudio();
    process.exit(0);
}
process.stdin.on('end',shutdown);
process.stdin.on('error',shutdown);
process.on('SIGTERM',shutdown);
process.stdin.on('data',function(b){
    if (base) return;
    input+=b.toString();
    if (input.length>1100) process.exit(1);
    if (input.indexOf('\n')<0) return;
    token=input.slice(0,32);
    if (!/^[a-f0-9]{32}$/.test(token) || input[32]!==' ') process.exit(1);
    base=input.slice(33).split('\n')[0];
    server.listen(0,'127.0.0.1',function(){
        process.stdout.write(String(server.address().port)+'\n');
    });
});
