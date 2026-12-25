/* Experimental HEVC timing for opt-in LG test profiles only.
 * Input is the Annex B VPS/SPS/PPS triplet emitted by mirror_config.
 * Limit the parser to single-layer Main 8-bit 4:2:0, no HRD/extensions.
 * Unsupported syntax returns zero. The original buffer stays untouched. */
#ifndef MIRROR_HEVC_TIMING_H
#define MIRROR_HEVC_TIMING_H
#include <stdint.h>
#include <string.h>

typedef struct {
    unsigned char data[1024];
    unsigned pos, end;
    int error;
} ht_bits;

static unsigned ht_get(ht_bits *b, unsigned n) {
    if (n > 32 || n > b->end - b->pos) { b->error = 1; return 0; }
    unsigned v = 0;
    while (n--) {
        unsigned i = b->pos++;
        v = (v << 1) | ((b->data[i/8] >> (7-i%8)) & 1);
    }
    return v;
}

static unsigned ht_ue(ht_bits *b) {
    unsigned n = 0;
    while (!b->error && !ht_get(b, 1)) {
        if (++n > 24) { b->error = 1; return 0; }
    }
    return ((1u << n)-1) + ht_get(b, n);
}

static void ht_put(ht_bits *b, unsigned n, unsigned value) {
    if (n > 32 || n > sizeof(b->data)*8-b->pos) { b->error = 1; return; }
    while (n--) {
        unsigned i = b->pos++;
        b->data[i/8] |= ((value >> n) & 1) << (7-i%8);
    }
}

static int ht_profile(ht_bits *b) {
    ht_get(b, 3);
    if (ht_get(b, 5) != 1) return 0;
    ht_get(b, 32); ht_get(b, 32); ht_get(b, 24);
    return !b->error;
}

static void ht_order(ht_bits *b) {
    ht_get(b, 1);
    for (int i=0; i<3; i++) ht_ue(b);
}

static int ht_sps(ht_bits *b, int rate) {
    ht_get(b, 4);
    if (ht_get(b, 3)) return 0;
    ht_get(b, 1);
    if (!ht_profile(b) || ht_ue(b)>15 || ht_ue(b)!=1) return 0;
    unsigned width = ht_ue(b);
    unsigned height = ht_ue(b);
    unsigned bottom = 0;
    if (ht_get(b, 1)) {
        if (ht_ue(b) || ht_ue(b) || ht_ue(b)) return 0;
        bottom = ht_ue(b);
    }
    /* Only retime tested geometries. 1768 lines can also be coded
     * without padding on encoders using eight-line minimum blocks. */
    switch (rate) {
    case 42:
        if (width != 3840 || !((height == 1776 && bottom == 4) ||
                               (height == 1768 && bottom == 0))) return 0;
        break;
    case 51:
        if (width != 3456 || height != 1600 || bottom != 5) return 0;
        break;
    case 59:
        if (width != 3200 || height != 1488 || bottom != 7) return 0;
        break;
    default: return 0;
    }
    if (ht_ue(b) || ht_ue(b)) return 0;
    unsigned poc = ht_ue(b)+4;
    if (poc>16) return 0;
    ht_order(b);
    for (int i=0; i<6; i++) ht_ue(b);
    if (ht_get(b, 1) && ht_get(b, 1)) return 0; /* explicit scaling list */
    ht_get(b, 2);
    if (ht_get(b, 1)) return 0; /* PCM */
    unsigned sets = ht_ue(b), previous = 0;
    if (sets > 64) return 0;
    for (unsigned i=0; i<sets; i++) {
        if (i && ht_get(b, 1)) {
            ht_get(b, 1); ht_ue(b);
            unsigned used = 0;
            for (unsigned j=0; j<=previous; j++)
                if (ht_get(b, 1) || ht_get(b, 1)) used++;
            previous = used;
        } else {
            previous = ht_ue(b);
            previous += ht_ue(b);
            if (previous>16) return 0;
            for (unsigned j=0; j<previous; j++) { ht_ue(b); ht_get(b, 1); }
        }
        if (previous>16 || b->error) return 0;
    }
    if (ht_get(b, 1)) {
        unsigned count = ht_ue(b);
        if (count>32) return 0;
        while (count--) ht_get(b, poc+1);
    }
    ht_get(b, 2);
    return !b->error;
}

static void ht_vui_prefix(ht_bits *b) {
    if (ht_get(b, 1) && ht_get(b, 8)==255) ht_get(b, 32);
    if (ht_get(b, 1)) ht_get(b, 1);
    if (ht_get(b, 1)) {
        ht_get(b, 4);
        if (ht_get(b, 1)) ht_get(b, 24);
    }
    if (ht_get(b, 1)) { ht_ue(b); ht_ue(b); }
    ht_get(b, 3);
    if (ht_get(b, 1)) for (int i=0; i<4; i++) ht_ue(b);
}

/* Keep an absent VPS clock absent. Insert SPS VUI timing if missing.
 * The experimental profile assumes an untimed stream is the 60 fps offer. */
static int ht_clock(ht_bits *b, int sps, ht_bits *out, int rate) {
    int add_vui = 0;
    if (sps) {
        if (!ht_sps(b, rate)) return 0;
        if (ht_get(b, 1)) ht_vui_prefix(b);
        else add_vui = 1;
    } else {
        ht_get(b, 6);
        if (ht_get(b, 9)) return 0;
        ht_get(b, 17);
        if (!ht_profile(b)) return 0;
        ht_order(b);
        if (ht_get(b, 6) || ht_ue(b)) return 0;
    }
    if (b->error) return 0;
    unsigned start = b->pos - add_vui;
    int timed = !add_vui && ht_get(b, 1);
    if (timed) {
        unsigned units = ht_get(b, 32);
        unsigned scale = ht_get(b, 32);
        if (!units || ((uint64_t)units*60 != scale &&
            (uint64_t)units*60000 != (uint64_t)scale*1001)) return 0;
        if (ht_get(b, 1) && ht_ue(b)) return 0;
        if (sps ? ht_get(b, 1) : ht_ue(b)) return 0; /* HRD parameters */
    }
    unsigned tail = b->pos;
    if (sps && !add_vui && ht_get(b, 1)) {
        ht_get(b, 3);
        for (int i=0; i<5; i++) ht_ue(b);
    }
    if (ht_get(b, 1) || b->error) return 0; /* extensions */
    unsigned end = b->pos;
    if (!ht_get(b, 1) || b->end-b->pos>7 || ht_get(b, b->end-b->pos)) return 0;
    b->pos = 0;
    while (b->pos<start) ht_put(out, 1, ht_get(b, 1));
    if (add_vui) { ht_put(out, 1, 1); ht_put(out, 8, 0); }
    ht_put(out, 1, sps || timed);
    if (sps || timed) {
        ht_put(out, 32, 1); ht_put(out, 32, rate);
        ht_put(out, 2, 3); /* proportional POC, one tick */
        ht_put(out, 1, !sps); /* no HRD */
    }
    if (add_vui) ht_put(out, 1, 0);
    b->pos = tail;
    while (b->pos<end) ht_put(out, 1, ht_get(b, 1));
    ht_put(out, 1, 1);
    return !out->error && !b->error;
}

static int ht_config(const unsigned char *src, int len, unsigned char *dst, int cap, int rate) {
    if (rate != 42 && rate != 51 && rate != 59) return 0;
    int used = 0, at = 0;
    if (len<21 || len>4096 || cap<21) return 0;
    for (int type=32; type<=34; type++) {
        if (len-at<7 || memcmp(src+at,"\0\0\0\1",4) ||
            src[at+4]!=type*2 || src[at+5]!=1 || cap-used<6) return 0;
        memcpy(dst+used, src+at, 6); used+=6; at+=6;
        if (type==34) {
            if (len-at>cap-used) return 0;
            memcpy(dst+used,src+at,len-at);
            return used+len-at;
        }
        ht_bits in={0}, out={0};
        int zeros = 0;
        while (at<len && (len-at<4 || memcmp(src+at,"\0\0\0\1",4))) {
            unsigned c = src[at++];
            if (zeros==2 && c==3) {
                if (at>=len || src[at]>3) return 0;
                zeros=0;
                continue;
            }
            if ((zeros==2 && c<3) || in.end>=sizeof(in.data)*8) return 0;
            in.data[in.end/8]=c; in.end+=8;
            zeros=c ? 0 : zeros+1;
        }
        if (!ht_clock(&in,type==33,&out,rate)) return 0;
        zeros=0;
        for (unsigned i=0; i<(out.pos+7)/8; i++) {
            unsigned c=out.data[i];
            if (cap-used<2) return 0;
            if (zeros==2 && c<=3) { dst[used++]=3; zeros=0; }
            dst[used++]=c;
            zeros=c ? 0 : zeros+1;
        }
    }
    return 0;
}
/* Reuse the exact coded-size, crop, profile and source clock checks for
 * each measured mode. Only called for a new config, never picture data.
 * No match leaves the sender headers in use, including after rotation. */
static inline int ht_adaptive_config(const unsigned char *src, int len,
                                     unsigned char *dst, int cap, int *rate) {
    static const int measured[] = {51, 59, 42};
    *rate = 0;
    for (unsigned i = 0; i < sizeof measured / sizeof measured[0]; i++) {
        int size = ht_config(src, len, dst, cap, measured[i]);
        if (size) {
            *rate = measured[i];
            return size;
        }
    }
    return 0;
}
#endif
