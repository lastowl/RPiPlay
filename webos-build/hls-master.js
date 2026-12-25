// webOS 2 / Node 0.10. Adapt clear same-origin AVC renditions for the LG
// player, which reads transport streams but stalls on fragmented MP4. HEVC only
// plays as one seekable file, so it gets one. Never give FFmpeg a network URL.
'use strict';
var url = require('url'), dns = require('dns'), spawn = require('child_process').spawn, mp4 = require('./mp4-index');

function publicAddress(s) {
    var p = s.split('.').map(Number), a=p[0], b=p[1];
    return p.length===4 && a>0 && a<224 && a!==10 && a!==127 &&
        !(a===100 && b>=64 && b<=127) && !(a===169 && b===254) &&
        !(a===172 && b>=16 && b<=31) && !(a===192 && (b===0 || b===168 || b===88)) &&
        !(a===198 && (b===18 || b===19 || b===51)) && !(a===203 && b===0);
}

function attrs(line) {
    var a=Object.create(null), re=/(?:^|,)([A-Z0-9-]+)=("[^"]*"|[^,]*)/g, m;
    while ((m=re.exec(line))) a[m[1]]=m[2].replace(/^"|"$/g,'');
    return a;
}

// The subtitles of a whole film are often one piece. Sound and picture never are.
function media(text, base, resolve, whole) {
    var list=[], seconds=0, total=0, map=null, span='', last={};
    var lines=text.split(/\r?\n/);
    if (lines[0]!=='#EXTM3U' || lines.indexOf('#EXT-X-ENDLIST')<0) throw Error('not VOD');
    lines.forEach(function(line) {
        var m=/^#EXTINF:([0-9.]+),/.exec(line);
        if (m) {
            if (seconds || !(+m[1]>0 && +m[1]<=(whole ? 86400 : 60))) throw Error('duration');
            seconds=+m[1];
        } else if ((m=/^#EXT-X-MAP:(.*)/.exec(line))) {
            if (map) throw Error('second header');
            var a=attrs(m[1]);
            map={src:resolve(base,a.URI),range:range(a.BYTERANGE)};
        } else if ((m=/^#EXT-X-BYTERANGE:(.*)/.exec(line))) {
            span=m[1];
        } else if (/^#EXT-X-(KEY|DISCONTINUITY|GAP|PART|SKIP)/.test(line)) {
            throw Error('unsupported media');
        } else if (line && line[0]!=='#') {
            if (!seconds || list.length>=1200) throw Error('length');
            var src=resolve(base,line), bytes=range(span,src===last.src && last.range);
            last={src:src,range:bytes,start:total,duration:seconds};
            list.push(last);
            total+=seconds;
            seconds=0;
            span='';
        }
    });
    if (!list.length || seconds) throw Error('empty');
    list.duration=total;
    list.mp4=map;
    // LG reads neither the MP4 header tag nor byte ranges.
    list.adapt=!!map || list.some(function(p){return p.range;});
    return list;
}

// "length@start". Without a start, it follows the previous range.
function range(text, last) {
    if (!text) return null;
    var m=/^(\d+)(?:@(\d+))?$/.exec(text);
    if (!m || !+m[1] || (!m[2] && !last)) throw Error('range');
    var from=m[2] ? +m[2] : last.end+1;
    return {from:from,end:from+ +m[1]-1};
}

// Dolby plays on its own, or first when the TV passes it on to a sound system.
function master(text, dolby) {
    var streams=[], hevc=[], tracks=[], seen=[], lines=text.split(/\r?\n/);
    if (lines[0]!=='#EXTM3U' || /^#EXT-X-SESSION-KEY:/m.test(text)) throw Error('unsupported');
    lines.forEach(function(line,i) {
        if (/^#EXT-X-MEDIA:/.test(line)) {
            // Apple numbers a track by where it first appears, over all types
            // and counting the same track in several groups once.
            var t=attrs(line.slice(13)), key=[t.TYPE,t.NAME,t.LANGUAGE].join('\n');
            if (seen.indexOf(key)<0) seen.push(key);
            t.id=seen.indexOf(key);
            tracks.push(t);
        }
        if (!/^#EXT-X-STREAM-INF:/.test(line)) return;
        var a=attrs(line.slice(18)), size=/^(\d+)x(\d+)$/.exec(a.RESOLUTION);
        if (/hvc1|hev1/i.test(a.CODECS) && size && +size[1]<=3840 && +size[2]<=2160 && !(+a['FRAME-RATE']>60) &&
            +a.BANDWIDTH>0 && +a.BANDWIDTH<=40000000) {
            a.URI=lines[i+1];
            hevc.push(a);
        }
        // Both are optional. Without them the stream itself is checked later.
        if ((a.RESOLUTION && !size) || (size && (+size[1]>1920 || +size[2]>1080)) || +a['FRAME-RATE']>60 ||
            (a.CODECS && (!/avc[13]\./i.test(a.CODECS) || !/(?:mp4a\.40\.2|\b(?:ac|ec)-3)(?:,|$)/i.test(a.CODECS))) ||
            !(+a.BANDWIDTH>0 && +a.BANDWIDTH<=12000000)) return;
        a.URI=lines[i+1];
        streams.push(a);
    });
    if (!streams.length && hevc.length) {
        // One file has one size: the best ordinary 8-bit picture there is.
        var plain = function(s){return /h(?:vc|ev)1\.1\./i.test(s.CODECS) ? 1 : 0;};
        hevc.sort(function(a,b){return plain(b)-plain(a) || b.BANDWIDTH-a.BANDWIDTH;});
        streams=[hevc[0]];
        dolby=false;
    }
    if (!streams.length) throw Error('codec');
    var wanted=streams.filter(function(s){return /\b[ae]c-3/i.test(s.CODECS)===!!dolby;});
    if (wanted.length) streams=wanted;
    var first=streams[0], surround=/\b[ae]c-3/i.exec(first.CODECS);
    // A sound track without an address is the one inside the video.
    var inside=tracks.filter(function(t){
        return t.TYPE==='AUDIO' && t['GROUP-ID']===first.AUDIO && !t.URI;
    })[0];
    function group(type) {
        return tracks.filter(function(t){
            return t.TYPE===type && t['GROUP-ID']===first[type] && (t.URI || t===inside) &&
                (type!=='AUDIO' || surround || !t.CHANNELS || +t.CHANNELS<=2);
        }).sort(function(a,b){return +(b.DEFAULT==='YES') - +(a.DEFAULT==='YES');}).slice(0,8);
    }
    var audio=group('AUDIO');
    if (first.AUDIO && !audio.length) throw Error('audio');
    var variants=streams.filter(function(s){return s.AUDIO===first.AUDIO && s.SUBTITLES===first.SUBTITLES &&
        (/\b[ae]c-3/i.exec(s.CODECS)||[''])[0]===(surround||[''])[0];});
    // Limit startup requests while keeping low, middle and high variants.
    variants.sort(function(a,b){return a.BANDWIDTH-b.BANDWIDTH;});
    if (variants.length>3) variants=[first,variants[0],variants[variants.length-1]].filter(function(v,i,all){
        return all.indexOf(v)===i;
    });
    if (first===hevc[0] && streams.length===1) return {hevc:true,variants:[first],audio:audio,subs:group('SUBTITLES'),
        format:surround ? (/^a/i.test(surround[0]) ? 'ac3' : 'eac3') : 'aac'};
    return {variants:variants,audio:audio,subs:group('SUBTITLES'),
        format:surround ? (/^a/i.test(surround[0]) ? 'ac3' : 'eac3') : 'aac'};
}

// Sums of durations can miss by 1e-15, which FFmpeg will not read in that form.
function exact(seconds) {return seconds.toFixed(6);}

function separate(audio) {
    return audio.filter(function(t){return t.URI;});
}

// A lone playlist names no codec. An MP4 header is checked later.
function single(base,text) {
    return {single:true,variants:[{URI:base,BANDWIDTH:8000000,text:text}],audio:[],subs:[],format:'aac'};
}

// The codec of an MP4 header we can use, if it is not encrypted.
function clearCodec(header) {
    var s=header ? header.toString('binary') : '';
    if (s.indexOf('moov')<0 || /encv|enca|vp09|av01/.test(s)) return '';
    var avc=/avc[13]/.test(s), hevc=/hvc1|hev1/.test(s);
    return avc===hevc ? '' : avc ? 'avc' : 'hevc';
}

// Fill a transport stream up to a size. Spread out, so that a place in the
// file stays in proportion to a time in the video, which is how LG's player seeks.
function pad(b,size) {
    if (!b || !b.length || b.length>size || b.length%188) return null;
    var out=new Buffer(size), have=b.length/188, room=size/188, from=0, used=0;
    out.fill(0xff);
    for (var i=0;i<room;i++) {
        if (used<have && Math.floor(used*room/have)<=i) {
            b.copy(out,i*188,from,from+188);
            from+=188;
            used++;
        } else out.writeUInt32BE(0x471fff10,i*188);
    }
    return out;
}

// Seconds from a stream's first clock to its first picture. LG's player counts
// a file from the clock, so its time is ahead of the picture by this much.
function lead(b) {
    var clock=null;
    for (var i=0;i+188<=b.length && i<1880000;i+=188) {
        var j=i+4, high;
        if (b[i]!==0x47) return 0;
        if (b[i+3]&32) {
            if (clock===null && b[i+4]>6 && b[i+5]&16) clock=(b.readUInt32BE(i+6)*2+(b[i+10]>>7))/90000;
            j+=1+b[i+4];
        }
        if (!(b[i+1]&64) || !(b[i+3]&16) || j+14>i+188 || b.readUInt32BE(j)>>>4!==0x1e || !(b[j+7]&128)) continue;
        high=(b[j+9]>>1&7)*0x40000000;
        var gap=(high+((b[j+10]<<22)|((b[j+11]>>1)<<15)|(b[j+12]<<7)|(b[j+13]>>1)))/90000-clock;
        return clock!==null && gap>0 && gap<5 ? gap : 0;
    }
    return 0;
}

function open(base, peer, initial, ready, dolby) {
    var listed=false, origin=url.parse(base), tls=peer==='https', pins=Object.create(null), jobs=[], closed=false, model;
    var cache=[], pending=Object.create(null), active=0, queue=[], bytes=0;
    function stop() {
        closed=true;
        jobs.slice().forEach(function(c){c.kill('SIGKILL');});
    }
    process.once('exit',stop);
    function resolve(parent,part) {
        if (!part || /[^!-~]|["\\#{}\[\]]/.test(part)) throw Error('URI');
        var value=url.resolve(parent,part), u=url.parse(value);
        // Public servers may hand over to each other, and are checked in pinned().
        // A sender on the home network only speaks for itself.
        if (tls ? !/^https:\/\/[a-z0-9.-]+\.[a-z]{2,}\//.test(value) || u.port || u.auth :
            u.protocol!==origin.protocol || u.host!==origin.host || u.auth) throw Error('origin');
        return value;
    }
    // The address curl must use for a server: a public one, looked up once.
    function pinned(src,cb) {
        var host=url.parse(src).hostname;
        if (!tls || pins[host]) return cb(pins[host]);
        if (Object.keys(pins).length>=4) return cb(null);
        dns.resolve4(host,function(err,addresses){
            if (closed) return;
            if (err || !addresses.length || !addresses.every(publicAddress)) return cb(null);
            if (!pins[host]) pins[host]=host+':443:'+addresses[0];
            cb(pins[host]);
        });
    }
    function run(cmd,args,inputs,limit,cb) {
        if (closed) return;
        if (jobs.length>=16) return cb(null);
        var c=spawn(cmd,args,{stdio:['pipe','pipe','ignore',inputs.length>1?'pipe':'ignore']});
        jobs.push(c);
        var chunks=[], size=0, sent=false;
        var timer=setTimeout(function(){c.kill('SIGKILL');},15000);
        inputs.forEach(function(data,i){
            var pipe=c.stdio[i?3:0];
            pipe.on('error',function(){});
            pipe.end(data);
        });
        c.stdout.on('data',function(b){
            size+=b.length;
            if (size>limit) c.kill('SIGKILL');
            else chunks.push(b);
        });
        function end(code) {
            if (sent) return;
            sent=true;
            clearTimeout(timer);
            jobs.splice(jobs.indexOf(c),1);
            if (!closed) cb(code===0 && size && size<=limit ? Buffer.concat(chunks) : null);
        }
        c.on('close',end);
        c.on('error',function(){end(1);});
    }
    // cb gets the data and the URL it came from, which a redirect changes.
    function get(src,limit,cb,bytes,hops) {
        pinned(src,function(pin){
            if (tls && !pin) return cb(null);
            var args=['-q','-fgs','--noproxy','*','--connect-timeout','4','--max-time','12',
                '--write-out','\\n%{http_code} %{redirect_url}','--config','-'];
            if (bytes) args.push('--range',bytes);
            if (tls) args.push('--cacert','./ca.pem','--resolve',pin);
            run('/usr/bin/curl',args,['url = "'+src+'"\n'],limit+4096,function(b){
                if (!b) return cb(null);
                var end=b.length-1, next;
                while (end>=0 && b[end]!==10) end--;
                var m=/^(\d+) (.*)$/.exec(b.toString('binary',end+1));
                if (m && /^30[12378]$/.test(m[1]) && m[2] && (hops || 0)<4) {
                    try { next=resolve(src,m[2]); } catch(e){return cb(null);}
                    return get(next,limit,cb,bytes,(hops || 0)+1);
                }
                cb(m && (m[1]==='200' || m[1]==='206') && end>0 && end<=limit ? b.slice(0,end) : null,src);
            });
        });
    }
    // One piece of a rendition, checked against its byte range if it has one.
    function piece(p,limit,cb) {
        // A file of its own may count from its first byte, not from the piece.
        if (model.file && p.duration) return bytesOf(p,limit,function(b){
            try { cb(b && mp4.rebase(b,p.range.from-model.variants[0].list.header.length)); } catch(e){cb(null);}
        });
        bytesOf(p,limit,cb);
    }
    function bytesOf(p,limit,cb) {
        if (!p.range) return get(p.src,limit,cb);
        var n=p.range.end-p.range.from+1;
        if (n>limit) return cb(null);
        get(p.src,n,function(b){cb(b && b.length===n ? b : null);},p.range.from+'-'+p.range.end);
    }
    // MP4 pieces are only readable behind their header.
    function withHeader(list,b) {
        return b && list.mp4 ? Buffer.concat([list.header,b]) : b;
    }
    function fail() {
        if (closed) return;
        stop();
        ready(null,null,listed);
    }
    // An HEVC stream plays without a track it can miss: any but the picture and
    // the first sound. The TV's own player, the way out for others, has no HEVC.
    function spare(t) {
        return model.hevc && !!t.TYPE && t!==model.audio[0];
    }
    function good(t) {return !t.bad;}
    function headers(done) {
        var all=model.variants.concat(separate(model.audio)).filter(function(t){return t.list && t.list.mp4 && !t.bad;}), left=all.length;
        if (!left) return done();
        all.forEach(function(t){
            piece(t.list.mp4,1048576,function(b){
                if (closed) return;
                if (t.TYPE) {
                    if (!b || /enca/.test(b.toString('binary'))) {
                        if (!spare(t)) return fail();
                        t.bad=true;
                    }
                } else {
                    var codec=clearCodec(b);
                    if (codec==='hevc' && model.single) model.hevc=true;
                    if (codec!==(model.hevc ? 'hevc' : 'avc')) return fail();
                }
                t.list.header=b;
                if (!--left) done();
            });
        });
    }
    function parse(buf,from,file) {
        try {
            if (!buf) return fail();
            if (from) base=from;
            var text=buf.toString();
            listed=!file && /^#EXTM3U/.test(text);
            model=/^#EXTINF:/m.test(text) ? single(base,text) : master(text,dolby);
            model.file=!!file;
            var sounds=separate(model.audio), all=model.variants.concat(sounds,model.subs), left=all.length, next=0;
            var load = function () {
                if (closed || next>=all.length) return;
                var t=all[next++], src;
                function miss() {
                    if (!spare(t)) return fail();
                    t.bad=true;
                    if (--left) load(); else loaded();
                }
                try { src=resolve(base,t.URI); } catch(e){return miss();}
                var have=function(data,from){
                    try {
                        src=from;
                        t.list=media(data.toString(),src,resolve,t.TYPE==='SUBTITLES');
                        if (t.TYPE==='AUDIO' && !t.list.mp4 && !/\.(?:aac|e?ac3|ec3)(?:\?|$)/i.test(t.list[0].src)) return miss();
                        if (!t.TYPE && !t.list.mp4 && !/\.ts(?:\?|$)/i.test(t.list[0].src)) return fail();
                    } catch(e){return miss();}
                    if (--left) load(); else loaded();
                };
                if (t.text) have(t.text,src); else get(src,524288,have);
            };
            var loaded = function () {
                try {
                    var v=model.variants[0].list;
                    if (model.hevc) sounds.forEach(function(a){
                        if (spare(a) && a.list && Math.abs(v.duration-a.list.duration)>1) a.bad=true;
                    });
                    sounds=sounds.filter(good);
                    if (sounds.some(function(a){
                        return model.variants.some(function(s){
                            return Math.abs(s.list.duration-a.list.duration)>1;
                        });
                    })) return fail();
                    var name = function(t){return String(t.NAME || t.LANGUAGE || "Track").slice(0,64);};
                    var lang = function(t){return String(t.LANGUAGE || '').slice(0,24);};
                    var id = function(t){return t.id;};
                    // Keep simple muxed local transport streams on the native path.
                    if (!tls && !model.hevc && !sounds.length && !model.subs.length &&
                        !model.variants.some(function(s){return s.list.adapt;})) return fail();
                    headers(function(){
                        model.audio=model.audio.filter(good);
                        model.subs=model.subs.filter(good);
                        var plan={duration:v.duration,audio:model.audio.map(name),subs:model.subs.map(name),
                            audioIds:model.audio.map(id),subIds:model.subs.map(id),
                            audioLangs:model.audio.map(lang),subLangs:model.subs.map(lang),
                            subtitle:model.subs.length && (model.subs[0].DEFAULT==='YES' ||
                                model.subs[0].FORCED==='YES') ? 0 : -1};
                        if (model.hevc) return layout(plan);
                        ready(plan,serve);
                    });
                } catch(e){fail();}
            };
            for (var j=0;j<4;j++) load();
        } catch(e){fail();}
    }

    // Give every piece of an HEVC stream a fixed place in one file before any
    // is fetched. BANDWIDTH is a limit no piece may pass. A lone playlist has
    // none, so look at three pieces and leave ample room. Every sound track gets
    // the same places, so a change of track keeps the time.
    function layout(plan) {
        var v=model.variants[0], list=v.list, sound=separate(model.audio).length ? 64000 : 0;
        function place(rate) {
            var total=0;
            list.forEach(function(p){
                var n=p.range ? p.range.end-p.range.from+1+sound*p.duration : rate*p.duration;
                p.at=total;
                p.room=188*Math.ceil((n*1.12+p.duration*40000+65536)/188);
                total+=p.room;
            });
            if (total>=0x7fffffff*64) return fail();
            list.total=total;
            console.error('HLS HEVC as one file parts='+list.length+' bytes='+total);
            plan.ts=true;
            ready(plan,serve);
        }
        if (!model.single || list[0].range) return place(v.BANDWIDTH/8);
        var some=[0,list.length>>1,Math.max(0,list.length-2)], left=some.length, rate=0;
        some.forEach(function(i){
            piece(list[i],limits().part,function(b){
                if (closed) return;
                if (!b) return fail();
                rate=Math.max(rate,b.length/list[i].duration);
                if (!--left) place(rate*2.5);
            });
        });
    }
    function limits() {
        return model.hevc ? {part:33554432,out:41943040,cache:50331648} : {part:12582912,out:14680064,cache:16777216};
    }
    function segment(v,a,i,cb) {
        if (a && !a.URI) a=null;
        var part=v.list[i], audio, video, max=limits(), flags=model.hevc ? ['-mpegts_flags','+initial_discontinuity'] : [];
        var intervalEnd=part.start+part.duration;
        if (!a && !v.list.mp4) return piece(part,max.part,cb);
        // Sound and picture already share one clock, so keep it.
        if (!a) return piece(part,max.part,function(b){
            if (!b) return cb(null);
            run('./ffmpeg',['-nostdin','-v','error','-copyts','-f','mov','-i','pipe:0','-map','0:v:0','-map','0:a:0?',
                '-c','copy','-output_ts_offset','1','-mpegts_copyts','1'].concat(flags,['-f','mpegts','pipe:1']),
                [withHeader(v.list,b)],max.out,cb);
        });
        function mux() {
            if (video===undefined || audio===undefined) return;
            if (!video || !audio || (!v.list.mp4 && video[0]!==0x47)) return cb(null);
            // Audio and video segment boundaries drift independently. Rebase
            // both inputs and keep each packet in exactly one video interval.
            var args=['-nostdin','-v','error','-f',v.list.mp4 ? 'mov' : 'mpegts','-i','pipe:0',
                '-itsoffset',exact(pieces[0].start-part.start),'-f',a.list.mp4 ? 'mov' : model.format,'-i','pipe:3',
                '-map','0:v:0','-map','1:a:0','-c','copy','-bsf:a',
                "noise=drop='lt(pts*tb,0)+gte(pts*tb,"+exact(part.duration)+")'",
                '-output_ts_offset',exact(part.start+1)];
            args=args.concat(['-mpegts_copyts','1'],flags,['-f','mpegts','pipe:1']);
            run('./ffmpeg',args,[video,audio],max.out,cb);
        }
        piece(part,max.part,function(b){video=withHeader(v.list,b);mux();});
        var pieces=a.list.filter(function(p){
            return p.start<intervalEnd && p.start+p.duration>part.start;
        });
        if (!pieces.length || pieces.length>4) {audio=null;return;}
        var remaining=pieces.length, buffers=[];
        pieces.forEach(function(p,k){
            piece(p,2097152,function(b){
                if (b && b.length>=10 && b.toString('ascii',0,3)==='ID3') {
                    var len=10+2097152*b[6]+16384*b[7]+128*b[8]+b[9];
                    b=b.slice(len);
                }
                buffers[k]=b && b.length ? b : null;
                if (!--remaining) {
                    audio=buffers.indexOf(null)>=0?null:withHeader(a.list,Buffer.concat(buffers));
                    mux();
                }
            });
        });
    }
    function send(out,type,data) {
        if (!data) {out.writeHead(502);return out.end();}
        out.setHeader('Content-Type',type);
        out.setHeader('Content-Length',Buffer.isBuffer(data)?data.length:Buffer.byteLength(data));
        out.end(data);
    }
    function pump() {
        if (active>=2 || !queue.length || closed) return;
        var j=queue.shift();
        active++;
        segment(j.v,j.a,j.i,function(b){
            active--;
            var wait=pending[j.key];
            delete pending[j.key];
            if (model.hevc && b && !j.i) model.lead=lead(b);
            if (model.hevc) b=pad(b,j.v.list[j.i].room);
            if (b) {
                bytes+=b.length;
                cache.push({key:j.key,b:b});
                while (bytes>limits().cache || cache.length>4) bytes-=cache.shift().b.length;
            }
            wait.forEach(function(done){done(b);});
            pump();
        });
    }
    // Whether the piece will come. If so, done gets it, or null.
    function obtain(key,v,a,i,done) {
        var hit=cache.filter(function(entry){return entry.key===key;})[0];
        if (hit) done(hit.b);
        else if (pending[key] && pending[key].length<4) pending[key].push(done);
        else if (!pending[key] && queue.length<6) {
            pending[key]=[done];
            queue.push({key:key,v:v,a:a,i:i});
            pump();
        } else return false;
        return true;
    }
    function movie(a,req,out) {
        var v=model.variants[0], list=v.list, total=list.total, over=false;
        var m=/^bytes=(\d+)-(\d*)$/.exec(req.headers.range || 'bytes=0-');
        var from=m ? +m[1] : total, end=m && m[2] ? Math.min(total,+m[2]+1) : total;
        if (from>=end) {
            out.writeHead(416,{'Content-Range':'bytes */'+total});
            return out.end();
        }
        var headers={'Content-Type':'video/mp2t','Accept-Ranges':'bytes','Content-Length':end-from};
        if (req.headers.range) headers['Content-Range']='bytes '+from+'-'+(end-1)+'/'+total;
        out.writeHead(req.headers.range ? 206 : 200,headers);
        if (req.method==='HEAD') return out.end();
        out.on('close',function(){over=true;});
        function want(i,done) {
            return obtain('h'+a+'_'+i,v,model.audio[a],i,done);
        }
        function next() {
            if (over) return;
            if (from>=end) return out.end();
            var i=0;
            while (list[i].at+list[i].room<=from) i++;
            var p=list[i];
            function got(b) {
                if (over) return;
                if (!b) {over=true;return out.destroy();}
                var last=Math.min(end,p.at+p.room), chunk=b.slice(from-p.at,last-p.at);
                from=last;
                // Have the following piece ready by the time this one is taken.
                if (from<end && list[i+1]) want(i+1,function(){});
                if (out.write(chunk)) next(); else out.once('drain',next);
            }
            if (!want(i,got)) setTimeout(next,200);
        }
        next();
    }
    function serve(path,out,req) {
        var mime='application/vnd.apple.mpegurl', m, a, v, i;
        if (model.hevc && !/^sub/.test(path)) {
            m=/^video(\d?)\.ts$/.exec(path);
            if (!m || +m[1]>=Math.max(model.audio.length,1)) return false;
            movie(+m[1],req,out);
        } else if ((m=/^audio(\d+)\.m3u8$/.exec(path))) {
            a=+m[1];
            if (a>=Math.max(model.audio.length,1)) return false;
            send(out,mime,'#EXTM3U\n'+model.variants.map(function(s,k){
                return '#EXT-X-STREAM-INF:BANDWIDTH='+Number(s.BANDWIDTH)+(s.RESOLUTION ? ',RESOLUTION='+s.RESOLUTION : '')+
                    '\na'+a+'v'+k+'.m3u8\n';
            }).join(''));
        } else if ((m=/^a(\d+)v(\d+)(?:\.m3u8|s(\d+)\.ts)$/.exec(path))) {
            a=+m[1];v=model.variants[+m[2]];
            if (!v || a>=Math.max(model.audio.length,1)) return false;
            if (!m[3]) {
                var max=Math.ceil(Math.max.apply(null,v.list.map(function(p){return p.duration;})));
                send(out,mime,'#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-PLAYLIST-TYPE:VOD\n#EXT-X-TARGETDURATION:'+max+
                    '\n'+v.list.map(function(p,k){return '#EXTINF:'+p.duration+',\na'+a+'v'+m[2]+'s'+k+'.ts\n';}).join('')+'#EXT-X-ENDLIST\n');
            } else {
                i=+m[3];
                if (!v.list[i]) return false;
                return obtain(path,v,model.audio[a],i,function(b){send(out,'video/mp2t',b);});
            }
        } else if ((m=/^sub(\d+)\/(\d+)$/.exec(path))) {
            var t=model.subs[+m[1]], now=+m[2]/1000;
            if (!t || now>=t.list.duration) return false;
            i=0;
            while (i+1<t.list.length && t.list[i+1].start<=now) i++;
            var item=t.list[i];
            out.setHeader('Access-Control-Allow-Origin','*');
            get(item.src,2097152,function(data) {
                send(out,'application/json',data && JSON.stringify({start:item.start,end:item.start+item.duration,lead:model.lead || 0,
                    text:data.toString()}));
            });
        } else return false;
        return true;
    }
    try {
        if (resolve(base,base)!==base) throw Error('url');
        var near=origin.protocol==='http:' && origin.hostname===peer &&
            Number(origin.port)>=1024 && Number(origin.port)<=65535;
        if ((tls || near) && mp4.named(origin.pathname)) {
            mp4.open(function(bytes,limit,cb){get(base,limit,cb,bytes);},function(text,from){parse(text,from,true);});
        } else if (tls) {
            get(base,524288,parse);
        } else if (near) parse(initial);
        else fail();
    } catch(e){fail();}
    return stop;
}
exports.open=open;
exports.master=master;
exports.media=media;
exports.lead=lead;
exports.publicAddress=publicAddress;
