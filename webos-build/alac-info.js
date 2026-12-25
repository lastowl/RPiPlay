// Conservative eligibility check for progressive ALAC. ES5 for webOS 2.
// Return null for any uncertain timeline so the caller can use native playback.
'use strict';

function requireValid(ok) {
    if (!ok) throw Error('Unsupported M4A');
}

function uint64(b, i) {
    var high = b.readUInt32BE(i);
    requireValid(high <= 0x1fffff);
    return high * 4294967296 + b.readUInt32BE(i + 4);
}

function parseMoov(buffer) {
    var budget = 4096;
    function boxes(b, offset) {
        var result = Object.create(null), i = offset || 0;
        while (i < b.length) {
            requireValid(--budget >= 0 && b.length - i >= 8);
            var size = b.readUInt32BE(i), name = b.toString('binary', i + 4, i + 8);
            var header = 8;
            if (size === 1) {
                requireValid(b.length - i >= 16);
                size = uint64(b, i + 8);
                header = 16;
            }
            requireValid(size >= header && size <= b.length - i && !result[name]);
            requireValid(!/^(mvex|senc|saiz|saio|sinf|pssh|ctts|cslg|enca|drms)$/.test(name));
            result[name] = b.slice(i + header, i + size);
            i += size;
        }
        requireValid(i === b.length);
        return result;
    }

    function clock(b, length) {
        var wide = b[0] === 1;
        requireValid(b.length === length + (wide ? 12 : 0) &&
                     b.readUInt32BE(0) === (wide ? 16777216 : 0));
        var rate = b.readUInt32BE(wide ? 20 : 12);
        var duration = wide ? uint64(b, 24) : b.readUInt32BE(16);
        requireValid(rate && duration);
        return {rate:rate, duration:duration};
    }

    function single(b) {
        requireValid(b.readUInt32BE(0) === 0 && b.readUInt32BE(4) === 1);
        var entries = boxes(b, 8);
        requireValid(Object.keys(entries).length === 1);
        return entries;
    }

    try {
        requireValid(Buffer.isBuffer(buffer) && buffer.length <= 4 * 1024 * 1024);
        var top = boxes(buffer);
        requireValid(Object.keys(top).length === 1);
        var movie = boxes(top.moov), track = boxes(movie.trak), media = boxes(track.mdia);
        var mv = clock(movie.mvhd, 100), md = clock(media.mdhd, 24);
        requireValid(media.hdlr.toString('binary', 8, 12) === 'soun');
        var info = boxes(media.minf), table = boxes(info.stbl);
        var ref = single(boxes(info.dinf).dref)['url '];
        requireValid(ref.length === 4 && ref.readUInt32BE(0) === 1);
        var entry = single(table.stsd).alac;
        requireValid(entry.readUInt16BE(6) === 1 && entry.readUInt16BE(8) === 0);
        var config = boxes(entry, 28).alac;
        requireValid(config.length === 28 && config.readUInt32BE(0) === 0 && config[8] === 0);
        var bits = config[9], rate = config.readUInt32BE(24), block = config.readUInt32BE(4);
        requireValid((rate === 44100 || rate === 48000) && (bits === 16 || bits === 24));
        requireValid(rate === md.rate && config[13] === 2 && block > 0 && block <= 65536);
        requireValid(entry.readUInt16BE(16) === 2 && entry.readUInt16BE(18) === bits &&
                     entry.readUInt32BE(24) === rate * 65536);

        var stts = table.stts, count = stts.readUInt32BE(4), frames = 0, packets = 0;
        requireValid(stts.readUInt32BE(0) === 0 && count && count <= 65536 &&
                     stts.length === 8 + 8 * count);
        for (var i = 8; i < stts.length; i += 8) {
            var n = stts.readUInt32BE(i), delta = stts.readUInt32BE(i + 4);
            requireValid(n && delta && delta <= block);
            frames += n * delta;
            packets += n;
            requireValid(packets <= 4294967295);
        }
        var sizes = table.stsz;
        requireValid(frames === md.duration && sizes.readUInt32BE(0) === 0 &&
                     sizes.readUInt32BE(8) === packets &&
                     sizes.length === 12 + (sizes.readUInt32BE(4) ? 0 : 4 * packets));
        // Movie times may be rounded to milliseconds. Use media ticks for PCM.
        requireValid(Math.abs(mv.duration - frames / rate * mv.rate) < 1);
        if (track.edts) {
            var edit = boxes(track.edts).elst, wide = edit[0] === 1;
            requireValid(edit.length === (wide ? 28 : 20) &&
                edit.readUInt32BE(0) === (wide ? 16777216 : 0) && edit.readUInt32BE(4) === 1);
            requireValid((wide ? uint64(edit, 8) : edit.readUInt32BE(8)) === mv.duration &&
                (wide ? uint64(edit, 16) : edit.readUInt32BE(12)) === 0 &&
                edit.readUInt32BE(edit.length - 4) === 65536);
        }
        return {rate:rate, bits:bits, frames:frames};
    } catch (e) {
        return null;
    }
}

module.exports = parseMoov;
module.exports.parseMoov = parseMoov;
