/* Version 2 of the local record stream. One fixed VP9 profile 0 + stereo
 * AAC-LC item per connection. This describes transport, not decoder support.
 * Same-host byte order, no implicit reinterpretation of v1 mirror records. */
#ifndef RPIPLAY_SMP_VOD_H
#define RPIPLAY_SMP_VOD_H
#include "smp_link.h"

enum { SMP_VOD_VERSION=2, SMP_VOD_FORMAT=32, SMP_VOD_KEY, SMP_VOD_DELTA,
       SMP_VOD_AUDIO, SMP_VOD_END };
typedef struct {
    uint32_t version, width, height, fps_num, fps_den, rate;
} smp_vod_format;
typedef struct {
    smp_vod_format format;
    uint64_t last[2];
    uint32_t count[2];
    int ended;
} smp_vod_state;

static inline int smp_vod_supported_format(const smp_vod_format *f) {
    return f->version == SMP_VOD_VERSION && f->width && f->height &&
           !(f->width & 1) && !(f->height & 1) && f->width <= 3840 && f->height <= 2160 &&
           (f->rate == 44100 || f->rate == 48000) &&
           ((f->fps_den == 1 && (f->fps_num == 24 || f->fps_num == 25 || f->fps_num == 30 ||
                                 f->fps_num == 50 || f->fps_num == 60)) ||
            (f->fps_den == 1001 && (f->fps_num == 24000 || f->fps_num == 30000 ||
                                    f->fps_num == 60000)));
}

/* Check before reading the payload into a single bounded access-unit slot. */
static inline int smp_vod_header(const smp_vod_state *s, const smp_record *r) {
    if (s->ended) return 0;
    if (!s->format.version)
        return r->kind == SMP_VOD_FORMAT && r->length == sizeof(smp_vod_format) && !r->pts_ns;
    if (r->kind == SMP_VOD_END)
        return !r->length && !r->pts_ns && s->count[0] && s->count[1];
    int audio = r->kind == SMP_VOD_AUDIO;
    if (!audio && r->kind != SMP_VOD_KEY && r->kind != SMP_VOD_DELTA) return 0;
    if (!s->count[0] && r->kind != SMP_VOD_KEY) return 0;
    if (r->pts_ns > 86400ULL*1000000000 || (s->count[audio] && r->pts_ns <= s->last[audio]))
        return 0;
    return r->length >= (audio ? 8u : r->kind == SMP_VOD_KEY ? 10u : 1u) &&
           r->length <= (unsigned)(audio ? SMP_MAX_ADTS : SMP_MAX_PICTURE);
}

/* A profile-0 superframe may carry hidden inter pictures before the
 * visible inter picture. Keep the entire indexed packet together. */
static inline int smp_vod_inter(const unsigned char *p, unsigned n) {
    if ((p[0]&0xfe)==0x86) return 1;
    if ((p[0]&0xfe)!=0x84) return 0;
    unsigned marker=p[n-1], count=(marker&7)+1, bytes=((marker>>3)&3)+1;
    unsigned index=2+count*bytes;
    if ((marker&0xe0)!=0xc0 || count<2 || n<=index || p[n-index]!=marker) return 0;
    unsigned at=0, entry=n-index+1;
    for (unsigned i=0;i<count;++i) {
        unsigned len=0;
        for (unsigned j=0;j<bytes;++j) len|=(uint32_t)p[entry++]<<(8*j);
        if (!len || len>n-index-at || (p[at]&0xfe)!=(i+1==count ? 0x86 : 0x84)) return 0;
        at+=len;
    }
    return at==n-index;
}

/* The caller supplies exactly length bytes. Never advance on rejection. */
static inline int smp_vod_accept(smp_vod_state *s, const smp_record *r, const unsigned char *p) {
    if (!smp_vod_header(s,r) || (!p && r->length)) return 0;
    if (r->kind == SMP_VOD_FORMAT) {
        smp_vod_format f;
        memcpy(&f,p,sizeof f);
        if (!smp_vod_supported_format(&f)) return 0;
        s->format = f;
        return 1;
    }
    if (r->kind == SMP_VOD_END) { s->ended = 1; return 1; }
    int audio = r->kind == SMP_VOD_AUDIO;
    if (audio) {
        unsigned size = ((p[3]&3u)<<11) | (p[4]<<3) | (p[5]>>5);
        unsigned freq = s->format.rate == 48000 ? 3 : 4;
        if (p[0]!=255 || (p[1]&0xf7)!=0xf1 || p[2]!=(0x40 | (freq<<2)) ||
            (p[3]>>6)!=2 || (p[6]&3) || size!=r->length) return 0;
    } else {
        /* One visible picture per packet. Keyframe size follows
         * the profile-0 four-bit colour description in the VP9 header. */
        if (r->kind == SMP_VOD_DELTA && !smp_vod_inter(p,r->length)) return 0;
        if (r->kind == SMP_VOD_KEY) {
            if ((p[0]&0xfe)!=0x82) return 0;
            unsigned w = ((p[4]&15u)<<12) | (p[5]<<4) | (p[6]>>4);
            unsigned h = ((p[6]&15u)<<12) | (p[7]<<4) | (p[8]>>4);
            if (p[1]!=0x49 || p[2]!=0x83 || p[3]!=0x42 || (p[4]>>5)==7 ||
                w+1!=s->format.width || h+1!=s->format.height) return 0;
        }
    }
    ++s->count[audio];
    s->last[audio] = r->pts_ns;
    return 1;
}
#endif
