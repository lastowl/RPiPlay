#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../../lib/mirror_nal.h"
#include "../../webos-build/hevc_timing.h"
#include "../../webos-build/mirror_ts.h"

static void packet(void *ctx,const unsigned char *p,unsigned n) {
    (void)ctx;
    assert(n<=1328 && (n-12)%188==0 && p[1]==33);
    putchar(n>>8);
    putchar(n&255);
    assert(fwrite(p,1,n,stdout)==n);
}

int main(int argc, char **argv) {
    int wide = argc==2 && !strcmp(argv[1],"full42") ? 42 :
               argc==2 && !strcmp(argv[1],"wide59") ? 59 :
               argc==2 && !strcmp(argv[1],"hevc51") ? 51 : 0;
    unsigned rewrites = 0;
    unsigned char avc[]={1,100,0,51,255,225,0,2,103,1,1,0,2,104,1};
    unsigned char hevc[138]={0}, out[160];
    memcpy(hevc+4,"hvc1",4);
    memcpy(hevc+90,"hvcC",4);
    hevc[115]=hevc[116]=3;
    for(int i=0;i<3;i++) {
        unsigned char a[]={160+i,0,1,0,2,64+2*i,1};
        memcpy(hevc+117+7*i,a,7);
    }
    assert(mirror_config(avc,sizeof avc,out,0)==12 && out[4]==103 && out[10]==104);
    assert(mirror_config(hevc,sizeof hevc,out,1)==18 && out[4]==64 && out[16]==68);
    for(unsigned i=0;i<sizeof hevc;i++) assert(!mirror_config(hevc,i,out,1));
    for(unsigned i=0;i<sizeof avc;i++) assert(!mirror_config(avc,i,out,0));
    unsigned char frame[]={0,0,0,2,38,1,0,0,0,2,2,1};
    assert(mirror_annexb(frame,sizeof frame) && frame[3]==1 && frame[9]==1);
    assert(!mirror_annexb(frame,3));
    assert(video_fast_ts(NULL) && video_fast_ts("1") && !video_fast_ts("0"));
    mirror_ts_t m={.audio=1,.send_packet=packet};
    if (argc==2 && !strcmp(argv[1],"avc-fast")) m.avc=m.bounded_video=1;
    else if (argc==2 && !strcmp(argv[1],"hevc-fast")) m.bounded_video=1;
    else if (argc!=1 && !wide) return 2;
    unsigned audio,key,size;
    unsigned long long pts;
    while(scanf("%u %u %u %llu",&audio,&key,&size,&pts)==4) {
        assert(getchar()=='\n');
        unsigned char *data=malloc(size);
        assert(data && fread(data,1,size,stdin)==size);
        if (wide && !audio && key) {
            /* x265 repeats the triplet before each IDR. Split it out
             * exactly as the receiver does for an hvcC config. */
            unsigned start=0, end;
            while (start+6<=size && memcmp(data+start,"\0\0\0\1\x40\1",6)) start++;
            assert(start+6<=size);
            end=start+6;
            while (end+6<=size && memcmp(data+end,"\0\0\0\1\x44\1",6)) end++;
            assert(end+6<=size);
            end+=6;
            while (end+4<=size && memcmp(data+end,"\0\0\1",3) &&
                   memcmp(data+end,"\0\0\0\1",4)) end++;
            unsigned char updated[8192];
            int count=ht_config(data+start,end-start,updated,sizeof updated,wide);
            assert(count>0);
            unsigned char *joined=malloc(size+count);
            assert(joined);
            memcpy(joined,data,start);
            memcpy(joined+start,updated,count);
            memcpy(joined+start+count,data+end,size-end);
            free(data);
            data=joined;
            size=size-(end-start)+count;
            rewrites++;
        }
        mts_write(&m,audio,data,size,pts,key);
        free(data);
    }
    assert(!wide || rewrites);
    return 0;
}
