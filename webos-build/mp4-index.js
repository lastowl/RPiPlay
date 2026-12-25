// webOS 2 / Node 0.10. Describe one fragmented MP4 file as a playlist of byte
// ranges, from its own index: "sidx" after the header, or "mfra" at the end.
// LG's player hangs on such files. Anything unclear is left to it.
'use strict';

function big(b,at) { return b.readUInt32BE(at)*4294967296+b.readUInt32BE(at+4); }

// The boxes between two places. The last one may be cut off (whole is false).
function boxes(b,from,end) {
    var list=[];
    while (from+8<=end) {
        var size=b.readUInt32BE(from), head=8;
        if (size===1) {
            if (from+16>end) break;
            size=big(b,from+8);
            head=16;
        } else if (!size) size=Infinity;
        if (size<head) throw Error('box');
        list.push({type:b.toString('binary',from+4,from+8),at:from,body:from+head,end:from+size,whole:from+size<=end});
        from+=size;
    }
    return list;
}
function child(b,box,type) {
    return boxes(b,box.body,box.end).filter(function(x){return x.type===type && x.whole;});
}
function deep(b,box,path) {
    path.split('.').forEach(function(type){if (box) box=child(b,box,type)[0];});
    return box;
}

// The video track: its number, clock and usual picture length.
function track(b,moov) {
    var mvex=child(b,moov,'mvex')[0], found;
    if (!mvex) throw Error('not fragmented');
    child(b,moov,'trak').forEach(function(t){
        var hdlr=deep(b,t,'mdia.hdlr'), mdhd=deep(b,t,'mdia.mdhd'), tkhd=deep(b,t,'tkhd');
        if (found || b.toString('binary',hdlr.body+8,hdlr.body+12)!=='vide') return;
        found={id:b.readUInt32BE(tkhd.body+(b[tkhd.body] ? 20 : 12)),
            scale:b.readUInt32BE(mdhd.body+(b[mdhd.body] ? 20 : 12))};
    });
    child(b,mvex,'trex').forEach(function(x){
        if (b.readUInt32BE(x.body+4)===found.id) found.sample=b.readUInt32BE(x.body+12);
    });
    if (!(found.scale>0)) throw Error('clock');
    return found;
}

function sidx(b,box) {
    var at=box.body, wide=b[at], scale=b.readUInt32BE(at+8), list=[];
    var from=box.end+(wide ? big(b,at+20) : b.readUInt32BE(at+16)), count=b.readUInt16BE(at+(wide ? 30 : 22));
    at+=wide ? 32 : 24;
    if (!(scale>0)) throw Error('clock');
    for (;count--;at+=12) {
        var size=b.readUInt32BE(at);
        if (size>=0x80000000) throw Error('index of indexes');
        list.push({from:from,end:from+=size,seconds:b.readUInt32BE(at+4)/scale});
    }
    return list;
}

// Where each fragment starts, and when. The end of the last one is read later.
function mfra(b,video) {
    var top=boxes(b,0,b.length)[0], list=[];
    if (!top || top.type!=='mfra') throw Error('no index');
    child(b,top,'tfra').forEach(function(t){
        var at=t.body, wide=b[at], sizes=b[at+11], count=b.readUInt32BE(at+12), step=(wide ? 16 : 8)+
            (sizes>>4&3)+(sizes>>2&3)+(sizes&3)+3;
        if (b.readUInt32BE(at+4)!==video.id) return;
        for (at+=16;count--;at+=step) {
            var time=wide ? big(b,at) : b.readUInt32BE(at), from=wide ? big(b,at+8) : b.readUInt32BE(at+4);
            var last=list[list.length-1];
            if (last && last.from===from) continue;
            if (last && (from<last.from || time<=last.time)) throw Error('order');
            list.push({from:from,time:time});
        }
    });
    if (!list.length) throw Error('empty');
    return list;
}

// The length of a fragment of the video, in its own clock.
function length(b,moof,video) {
    var total=0;
    child(b,moof,'traf').forEach(function(traf){
        var tfhd=child(b,traf,'tfhd')[0], flags=b.readUInt32BE(tfhd.body)&0xffffff, usual=video.sample;
        if (b.readUInt32BE(tfhd.body+4)!==video.id) return;
        if (flags&8) usual=b.readUInt32BE(tfhd.body+8+(flags&1 ? 8 : 0)+(flags&2 ? 4 : 0));
        child(b,traf,'trun').forEach(function(t){
            var f=b.readUInt32BE(t.body)&0xffffff, count=b.readUInt32BE(t.body+4), at=t.body+8+(f&1 ? 4 : 0)+(f&4 ? 4 : 0);
            var step=(f&0x100 ? 4 : 0)+(f&0x200 ? 4 : 0)+(f&0x400 ? 4 : 0)+(f&0x800 ? 4 : 0);
            if (!(f&0x100)) total+=count*usual;
            else for (;count--;at+=step) total+=b.readUInt32BE(at);
        });
    });
    return total;
}

// Pieces of about two seconds, or longer in a long film.
function text(src,header,list) {
    var all=list.reduce(function(n,p){return n+p.seconds;},0), least=Math.max(2,all/1000), out=[], last;
    list.forEach(function(p){
        if (!(p.seconds>0) || p.end<=p.from) throw Error('piece');
        if (last && last.seconds<least-0.05 && last.end===p.from && p.end-last.from<8388608) {
            last.end=p.end;
            last.seconds+=p.seconds;
        } else out.push(last={from:p.from,end:p.end,seconds:p.seconds});
    });
    return '#EXTM3U\n#EXT-X-MAP:URI="'+src+'",BYTERANGE="'+header+'@0"\n'+out.map(function(p){
        return '#EXTINF:'+p.seconds.toFixed(6)+',\n#EXT-X-BYTERANGE:'+(p.end-p.from)+'@'+p.from+'\n'+src+'\n';
    }).join('')+'#EXT-X-ENDLIST\n';
}

// read(range,limit,cb) gives bytes and the address they came from.
// cb gets the playlist and that address, or null.
function open(read,cb) {
    var src, video, header, again;
    function guard(f) {
        return function(b,from) {
            try { f(b,from); } catch(e) {cb(null);}
        };
    }
    function done(list) { cb(text(src,header,list),src); }
    function start(b,from) {
        if (!b || b.length<16 || b.toString('binary',4,8)!=='ftyp') return cb(null);
        src=from;
        var top=boxes(b,0,b.length), moov=top.filter(function(x){return x.type==='moov';})[0];
        if (!moov || moov.end>1048576) return cb(null);
        if (b.length<moov.end+16 && !again) {
            again=true;
            return read('0-'+(moov.end+65535),moov.end+65536,guard(start));
        }
        if (!moov.whole) return cb(null);
        // The first pictures can be outside the fragments, where no index has them.
        var next=top.filter(function(x){return x.at>=moov.end && /^(?:moof|mdat|sidx)$/.test(x.type);})[0];
        if (!next || next.type==='mdat') return cb(null);
        video=track(b,moov);
        header=moov.end;
        var index=top.filter(function(x){return x.type==='sidx' && x.at>=header;})[0];
        if (!index) return tail();
        if (index.whole) return front(b,index);
        if (index.end>2097152) return cb(null);
        read('0-'+(index.end-1),index.end,guard(function(all){front(all,index);}));
    }
    function front(b,index) {
        var list=sidx(b,index), end=list[list.length-1].end;
        // Some files give every fragment an index of its own.
        read(end+'-'+(end+7),8,guard(function(next){
            if (next && /^(?:moof|sidx|styp)$/.test(next.toString('binary',4,8))) return tail();
            done(list);
        }));
    }
    function tail() {
        read('-16',16,guard(function(b){
            if (!b || b.length!==16 || b.toString('binary',4,8)!=='mfro') return cb(null);
            var size=b.readUInt32BE(12);
            if (size<24 || size>4194304) return cb(null);
            read('-'+size,size,guard(function(b){
                var list=mfra(b,video), last=list[list.length-1];
                read(last.from+'-'+(last.from+262143),262144,guard(function(b){
                    var top=boxes(b,0,b.length);
                    if (top[0].type!=='moof' || !top[0].whole || top[1].type!=='mdat') return cb(null);
                    list.forEach(function(p,i){
                        var next=list[i+1];
                        p.end=next ? next.from : p.from+top[1].end;
                        p.seconds=(next ? next.time-p.time : length(b,top[0],video))/video.scale;
                    });
                    done(list);
                }));
            }));
        }));
    }
    read('0-65535',65536,guard(start));
}

// Some files count from their first byte. Count from the place a piece now has.
function rebase(b,by) {
    boxes(b,0,b.length).forEach(function(moof){
        if (moof.type==='moof' && moof.whole) child(b,moof,'traf').forEach(function(traf){
            var tfhd=child(b,traf,'tfhd')[0], at=tfhd.body+8, value;
            if (!(b.readUInt32BE(tfhd.body)&1)) return;
            value=big(b,at)-by;
            b.writeUInt32BE(Math.floor(value/4294967296),at);
            b.writeUInt32BE(value%4294967296,at+4);
        });
    });
    return b;
}
exports.open=open;
exports.rebase=rebase;
exports.named=function(path){return /\.(?:mp4|m4v|mov)$/i.test(path || '');};
