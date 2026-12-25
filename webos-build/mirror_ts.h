/* Short live HEVC or AVC + ADTS transport for webOS 2.x, whose mpegtsmux lacks
 * H.265 caps. One caller at a time. Input is Annex B without B frames.
 * Timestamps are in the 90 kHz MPEG clock. */
#ifndef MIRROR_TS_H
#define MIRROR_TS_H
#include <stdint.h>
#include <string.h>
typedef struct {
    unsigned char packet[12+7*188];
    unsigned count, seq, cc[4];
    uint64_t clock, tables;
    int audio, started, avc, bounded_video;
    void (*send_packet)(void *, const unsigned char *, unsigned);
    void *ctx;
} mirror_ts_t;

static void mts_flush(mirror_ts_t *m) {
    if (!m->count) return;
    unsigned char *p=m->packet;
    p[0]=0x80; p[1]=33;
    p[2]=m->seq>>8; p[3]=m->seq++;
    for (int i=0;i<4;i++) p[4+i]=m->clock>>(24-8*i);
    memcpy(p+8,"RPiP",4);
    m->send_packet(m->ctx,p,12+188*m->count);
    m->count=0;
}

static unsigned char *mts_packet(mirror_ts_t *m, unsigned stream, int start) {
    static const unsigned pid[]={0,0x1000,0x100,0x101};
    if (m->count==7) mts_flush(m);
    unsigned char *p=m->packet+12+188*m->count++;
    memset(p,0xff,188);
    p[0]=0x47; p[1]=(start?0x40:0)|(pid[stream]>>8);
    p[2]=pid[stream]; p[3]=0x10|(m->cc[stream]++&15);
    return p;
}

static void mts_table(mirror_ts_t *m, unsigned id, const unsigned char *table, unsigned n) {
    unsigned char *p=mts_packet(m,id,1)+4;
    *p++=0;
    memcpy(p,table,n);
    uint32_t crc=0xffffffff;
    for (unsigned i=0;i<n;i++) {
        crc^=(uint32_t)p[i]<<24;
        for (int j=0;j<8;j++) crc=(crc<<1)^((crc>>31)?0x04c11db7u:0);
    }
    for (int i=0;i<4;i++) p[n+i]=crc>>(24-8*i);
}

static void mts_write(mirror_ts_t *m, int audio, const unsigned char *data,
                      unsigned size, uint64_t clock, int key) {
    if (!size || (audio && (!m->audio || !m->started || size>65527))) return;
    if (clock>m->clock) m->clock=clock;
    if (!audio && (!m->started || key || m->clock-m->tables>=9000)) {
        const unsigned char pat[]={0,0xb0,13,0,1,0xc1,0,0,0,1,0xf0,0};
        const unsigned char pmt[]={2,0xb0,m->audio?23:18,0,1,0xc1,0,0,0xe1,0,0xf0,0,
                                   m->avc?0x1b:0x24,0xe1,0,0xf0,0,0x0f,0xe1,1,0xf0,0};
        mts_table(m,0,pat,sizeof(pat));
        mts_table(m,1,pmt,m->audio?22:17);
        m->tables=m->clock;
        m->started=1;
    }
    uint64_t pts=clock+9000;
    /* Length covers the three flags/header bytes and five PTS bytes.
     * A large picture stays intact in one unbounded video PES. */
    unsigned len=(audio || (m->bounded_video && size<=65527)) ? size+8 : 0;
    unsigned char pes[]={0,0,1,audio?0xc0:0xe0,len>>8,len,0x80,0x80,5,
        0x21|((pts>>29)&14),pts>>22,1|(pts>>14),pts>>7,1|(pts<<1)};
    unsigned header=sizeof(pes);
    while (size) {
        int pcr=header && !audio;
        unsigned char *p=mts_packet(m,audio?3:2,header!=0);
        unsigned capacity=184-header-(pcr?8:0);
        unsigned take=size<capacity?size:capacity;
        unsigned pad=184-header-take;
        if (pad) {
            p[3]|=0x20;
            p[4]=pad-1;
            if (pad>1) p[5]=pcr?(key?0x50:0x10):0;
            if (pcr) {
                for (int i=0;i<4;i++) p[6+i]=m->clock>>(25-8*i);
                p[10]=(m->clock<<7)|0x7e; p[11]=0;
            }
        }
        if (header) memcpy(p+4+pad,pes,header);
        memcpy(p+188-take,data,take);
        header=0;
        data+=take; size-=take;
    }
    mts_flush(m);
}
/* mpegtsmux holds sound until the next picture, so a still screen loses it.
 * Our transport writes both as they come. RPIPLAY_FAST_TS=0 goes back. */
static inline int video_fast_ts(const char *setting) {
    return !setting || strcmp(setting, "0");
}
#endif
