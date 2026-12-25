#ifndef MIRROR_NAL_H
#define MIRROR_NAL_H
#include <stdint.h>
#include <string.h>

/* AirPlay AVC configuration or an hvc1 visual sample entry with hvcC.
 * Extract the parameter sets into Annex B. Output capacity is size + 4. */
static int mirror_config(const unsigned char *p, unsigned size,
                         unsigned char *out, int hevc) {
    unsigned pos=6, used=0;
    if (hevc) {
        if (size<117 || memcmp(p+4,"hvc1",4) || memcmp(p+90,"hvcC",4) ||
            (p[115]&3)!=3 || p[116]<3) return 0;
        pos=117;
    } else if (size<7 || p[0]!=1 || (p[4]&3)!=3 || (p[5]&31)!=1) return 0;
    for (unsigned i=0;i<(hevc?3u:2u);i++) {
        if (hevc) {
            if (size-pos<3 || (p[pos]&63)!=32+i || p[pos+1] || p[pos+2]!=1) return 0;
            pos+=3;
        } else if (i && (pos==size || p[pos++]!=1)) return 0;
        if (size-pos<2) return 0;
        unsigned len=p[pos]*256u+p[pos+1];
        pos+=2;
        if (len<2 || len>size-pos) return 0;
        if (hevc ? ((p[pos]>>1)&63)!=32+i : (p[pos]&31)!=7+i) return 0;
        memcpy(out+used,"\0\0\0\1",4);
        memcpy(out+used+4,p+pos,len);
        used+=4+len;
        pos+=len;
    }
    return used;
}

static int mirror_annexb(unsigned char *p, unsigned size) {
    unsigned pos=0;
    while (pos<size) {
        if (size-pos<4) return 0;
        uint32_t n=(uint32_t)p[pos]<<24 | p[pos+1]<<16 | p[pos+2]<<8 | p[pos+3];
        if (!n || n>size-pos-4) return 0;
        memcpy(p+pos,"\0\0\0\1",4);
        pos+=4+n;
    }
    return pos!=0;
}
#endif
