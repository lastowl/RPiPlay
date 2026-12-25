#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "buffered_output.h"

enum { FRAMES=1024, DELAY=1744 };
static const uint64_t base = UINT64_C(10500000000), latency = 12000000;
static int16_t src[2*FRAMES], dst[2*FRAMES];

static uint64_t sample_time(unsigned rate, unsigned sample) {
    return base + (uint64_t)sample * 1000000000 / rate;
}

static void check(unsigned rate) {
    /* The packet and the decoded PCM both straddle RTP wrap in this run. */
    buffered_anchor_t a = {.valid=1, .rate=1, .rtp_time=UINT32_MAX-511, .timeline_id=42,
                            .seconds=10, .fraction=UINT64_C(1)<<63};
    buffered_output_t *out = buffered_output_new(rate, FRAMES);
    assert(out);
    uint32_t packet = a.rtp_time + DELAY;
    for (int i=0; i<FRAMES; ++i) {
        src[2*i] = (int16_t)(i+1);
        src[2*i+1] = (int16_t)(-i-1);
    }
    assert(buffered_output_pull(out,&a,42,base,0,dst,1).status == BUFFERED_OUTPUT_EMPTY);
    assert(buffered_output_push(out,packet,DELAY,src,FRAMES+1) == -1);
    assert(buffered_output_push(out,packet,DELAY,src,0) == -1);
    assert(buffered_output_push(out,packet,DELAY,NULL,1) == -1);
    assert(buffered_output_push(out,packet,DELAY,src,FRAMES) == 1);
    assert(buffered_output_push(out,packet+1,DELAY,src,1) == 0);
    src[0] = 0; /* input storage can be reused immediately */
    dst[0] = 123;
    a.rate=0;
    assert(buffered_output_pull(out,&a,42,base+1000000000,0,dst,1).status == BUFFERED_OUTPUT_PAUSED);
    a.rate=1;
    assert(buffered_output_pull(out,&a,41,base,0,dst,1).status == BUFFERED_OUTPUT_UNSYNCED);
    a.valid=0;
    assert(buffered_output_pull(out,&a,42,base,0,dst,1).status == BUFFERED_OUTPUT_UNSYNCED);
    a.valid=1;
    assert(buffered_output_pull(out,&a,42,UINT64_MAX,1,dst,1).status == BUFFERED_OUTPUT_ERROR);
    assert(buffered_output_pull(out,&a,42,base,0,dst,0).status == BUFFERED_OUTPUT_ERROR);
    buffered_playout_t p=buffered_output_pull(out,&a,42,base-latency-1,latency,dst,1);
    assert(p.status==BUFFERED_OUTPUT_WAIT && p.wait_ns==1 && !p.frames && !p.dropped);
    assert(buffered_output_pending(out)==FRAMES && dst[0]==123);
    p=buffered_output_pull(out,&a,42,base-latency,latency,dst,1);
    assert(p.status==BUFFERED_OUTPUT_READY && p.frames==1 && !p.dropped);
    assert(dst[0]==1 && dst[1]==-1);
    src[0] = 1;
    /* No drift, duplicate samples or gaps in a series of short sink writes. */
    for (unsigned i=1; i<FRAMES; ++i) {
        uint64_t due = sample_time(rate,i);
        p=buffered_output_pull(out,&a,42,due-latency-1,latency,dst,1);
        assert(p.status==BUFFERED_OUTPUT_WAIT && p.wait_ns==1);
        p=buffered_output_pull(out,&a,42,due-latency,latency,dst,1);
        assert(p.status==BUFFERED_OUTPUT_READY && p.frames==1 && !p.dropped);
        assert(dst[0]==src[i*2] && dst[1]==src[i*2+1]);
    }
    assert(!buffered_output_pending(out));

    assert(buffered_output_push(out,packet,DELAY,src,FRAMES)==1);
    p=buffered_output_pull(out,&a,42,sample_time(rate,200)-1,0,dst,5);
    assert(p.status==BUFFERED_OUTPUT_READY && p.frames==5 && p.dropped==199);
    assert(!memcmp(dst,src+398,10*sizeof(int16_t)));
    p=buffered_output_pull(out,&a,42,sample_time(rate,512)-latency,latency,dst,2);
    assert(p.status==BUFFERED_OUTPUT_READY && p.frames==2 && p.dropped==308);
    assert(!memcmp(dst,src+1024,4*sizeof(int16_t)));
    assert(buffered_output_pending(out)==510);
    p=buffered_output_pull(out,&a,42,sample_time(rate,FRAMES),0,dst,1);
    assert(p.status==BUFFERED_OUTPUT_DROPPED && p.dropped==510 && !p.frames);
    assert(!buffered_output_pending(out));

    /* A new mapping must affect held audio immediately. */
    assert(buffered_output_push(out,packet,DELAY,src,FRAMES)==1);
    a.seconds++;
    p=buffered_output_pull(out,&a,42,base,0,dst,1);
    assert(p.status==BUFFERED_OUTPUT_WAIT && p.wait_ns==1000000000);
    a.seconds--;
    p=buffered_output_pull(out,&a,42,base,0,dst,8);
    assert(p.status==BUFFERED_OUTPUT_READY && p.frames==8);
    buffered_output_flush(out);
    assert(!buffered_output_pending(out));
    assert(buffered_output_push(out,a.rtp_time-1,0,src+40,2)==1);
    p=buffered_output_pull(out,&a,42,base,0,dst,FRAMES);
    assert(p.status==BUFFERED_OUTPUT_READY && p.dropped==1 && p.frames==1 && dst[0]==src[42]);

    assert(buffered_output_push(out,a.rtp_time+0x80000000u,0,src,1)==1);
    assert(buffered_output_pull(out,&a,42,base,0,dst,1).status==BUFFERED_OUTPUT_ERROR);
    assert(buffered_output_pending(out)==1);
    buffered_output_free(out);
}

/* Switch epochs in the middle of a packet, crossing RTP wrap and
 * retaining the exact next sample at either audio rate. */
static void partial_handover(unsigned rate) {
    buffered_anchor_t a = {.valid=1,.rate=1,.timeline_id=12,.seconds=42,.rtp_time=UINT32_MAX-511};
    buffered_anchor_t b = a;
    b.timeline_id = 13;
    b.seconds = 52;
    b.fraction = UINT64_C(1)<<62;
    const uint64_t now = UINT64_C(42000000000), later = UINT64_C(52250000000);
    buffered_output_t *out = buffered_output_new(rate, FRAMES);
    assert(out && buffered_output_push(out,a.rtp_time,0,src,FRAMES)==1);
    buffered_playout_t r = buffered_output_pull(out,&a,12,now,0,dst,513);
    assert(r.frames==513 && !r.dropped);
    assert(buffered_output_rebase(&a,&b,now,later,rate,&r.next_ns));
    r = buffered_output_pull(out,&b,13,r.next_ns,0,dst+2*513,256);
    assert(r.frames==256 && !r.dropped);
    assert(buffered_output_rebase(&b,&a,later,now,rate,&r.next_ns));
    r = buffered_output_pull(out,&a,12,r.next_ns,0,dst+2*769,FRAMES-769);
    assert(r.frames==FRAMES-769 && !r.dropped);
    assert(!memcmp(dst,src,sizeof src));
    buffered_output_free(out);
}

static void handover(void) {
    const uint64_t sec = 1000000000;
    buffered_anchor_t a = {.valid=1,.rate=1,.timeline_id=12,.seconds=42,.rtp_time=0xffffff00};
    buffered_anchor_t b = a;
    b.timeline_id = 13;
    b.seconds = 52;
    uint64_t next = 43*sec;
    assert(buffered_output_rebase(&a,&b,42*sec,52*sec+1000000,44100,&next));
    assert(next == 53*sec);
    assert(buffered_output_rebase(&b,&a,52*sec,42*sec,48000,&next));
    assert(next == 43*sec);
    assert(!buffered_output_rebase(&a,&b,42*sec,52*sec+4000000,44100,&next));
    assert(!buffered_output_rebase(&a,&a,42*sec,42*sec,44100,&next));
    b.rtp_time++;
    assert(!buffered_output_rebase(&a,&b,42*sec,52*sec,44100,&next));
    b.rtp_time--;
    b.rate = 0;
    assert(!buffered_output_rebase(&a,&b,42*sec,52*sec,44100,&next));
    assert(next == 43*sec);
    b.rate = 1;
    next = UINT64_MAX;
    assert(!buffered_output_rebase(&a,&b,42*sec,52*sec,44100,&next));
    next = 1;
    assert(!buffered_output_rebase(&b,&a,52*sec,42*sec,44100,&next));
}

static void relock_test(void) {
    buffered_anchor_t a = {.valid=1,.rate=1,.timeline_id=42,.seconds=10};
    buffered_relock_t s = {0};
    uint64_t t = base, after = base+250000000, jump = UINT64_C(90000000000);
    assert(buffered_output_relock(&s,&a,1,1000,base,&t));
    s.lost = 1;
    assert(buffered_output_holdover(&s,&a,1,1250,after,&t) && t == after);
    assert(buffered_output_holdover(&s,&a,1,31000,base+UINT64_C(30000000000),&t) &&
           t == base+UINT64_C(30000000000));
    assert(!buffered_output_holdover(&s,&a,1,31001,base+UINT64_C(30001000000),&t));
    assert(!buffered_output_holdover(&s,&a,1,999,after,&t));
    assert(!buffered_output_holdover(&s,&a,1,1250,after+jump,&t));
    assert(!buffered_output_holdover(&s,&a,2,1250,after,&t));
    a.rate = 0;
    assert(!buffered_output_holdover(&s,&a,1,1250,after,&t));
    a.rate = 1;
    a.rtp_time++;
    assert(!buffered_output_holdover(&s,&a,1,1250,after,&t));
    a.rtp_time--;
    assert(s.last_ms == 1000 && s.media == base);
    t = after+jump;
    assert(!buffered_output_relock(&s,&a,1,1250,after+jump/2,&t));
    assert(buffered_output_relock(&s,&a,1,1250,after,&t) && t == after);
    /* Without translation, a future clock drains even the next packet. */
    a.fraction = UINT64_C(1)<<63;
    buffered_output_t *out = buffered_output_new(44100,FRAMES);
    assert(out);
    assert(buffered_output_push(out,11025,0,src,FRAMES) == 1);
    assert(buffered_output_pull(out,&a,42,t+jump,0,dst,FRAMES).status == BUFFERED_OUTPUT_DROPPED);
    assert(buffered_output_push(out,11025,0,src,FRAMES) == 1);
    buffered_playout_t ready = buffered_output_pull(out,&a,42,t,0,dst,FRAMES);
    assert(ready.status == BUFFERED_OUTPUT_READY && ready.frames == FRAMES && !ready.dropped);
    buffered_output_free(out);
    a.fraction = 0;
    t = after+jump+100001000;
    assert(buffered_output_relock(&s,&a,1,1350,after,&t) && t == after+100001000);
    s.lost = 1;
    t = after+200000000;
    assert(buffered_output_relock(&s,&a,1,1450,t,&t) && s.from == s.to);
    s.lost = 1;
    t += jump;
    /* Six seconds without a clock: the queue's first sound is as old. */
    assert(!buffered_output_relock(&s,&a,1,7500,after+jump/2,&t));
    assert(buffered_output_relock(&s,&a,1,7500,after,&t) && t == after+UINT64_C(6250000000));
    s.lost = 1;
    t = after+UINT64_C(66250000000);
    assert(buffered_output_relock(&s,&a,1,67500,after,&t) && s.from == s.to &&
           t == after+UINT64_C(66250000000));
    /* Longer than ten minutes: only if clock and queue agree by themselves. */
    s.lost = 1;
    t = after+jump;
    assert(!buffered_output_relock(&s,&a,1,700000,after,&t));
    assert(buffered_output_relock(&s,&a,1,700000,after+jump,&t) && s.from == s.to);
    for (int i=0;i<5;i++) {
        s.lost = 1;
        if (i==0) a.timeline_id++;
        if (i==1) a.seconds++;
        if (i==2) a.rtp_time++;
        if (i==3) a.fraction++;
        t = base;
        assert(buffered_output_relock(&s,&a,i==4?2:1,700010,after,&t) && t==base);
    }
    a.rate = 0;
    assert(!buffered_output_relock(&s,&a,2,700020,base,&t) && !s.valid);
}

/* A Mac moves to a joining speaker's epoch and back, never losing lock. */
static void step_test(void) {
    buffered_anchor_t a = {.valid=1,.rate=1,.timeline_id=42,.seconds=10};
    buffered_relock_t s = {0};
    const uint64_t jump = UINT64_C(1697506513700000), ms = 1000000;
    uint64_t t = base;
    assert(buffered_output_relock(&s,&a,1,1000,base,&t));
    for (unsigned i=1; i<=600; i++) {
        uint64_t media = base+i*10*ms, step = (i/100)%2 ? jump : 0;
        t = media+step;
        assert(buffered_output_relock(&s,&a,1,1000+i*10,media+200*ms,&t));
        assert(t == media && !s.lost && s.from-s.to == step);
    }
    /* A jump the queued sound does not agree with is refused. */
    t = base+6010*ms+jump;
    assert(!buffered_output_relock(&s,&a,1,7010,base+jump/2,&t) && s.lost);
}

static void timing_spikes(void) {
    uint64_t confirm = 0, next = base;
    assert(!buffered_keep_deadline(0,base,100,100,1,&confirm));
    assert(buffered_keep_deadline(next,next+300000000,110,100,1,&confirm) && !confirm);
    assert(buffered_keep_deadline(next,next+334000000,278,100,1,&confirm));
    next += 10000000;
    assert(buffered_keep_deadline(next,next+1000000,288,278,1,&confirm) && !confirm);
    /* A persistent correction must win even while writes keep advancing. */
    for (int i=0; i<=20; i++) {
        uint64_t ms = 300+i*10;
        next += 10000000;
        assert(buffered_keep_deadline(next,next+394000000,ms,ms-10,1,&confirm)==(i<20));
    }
    assert(!confirm);
    assert(buffered_keep_deadline(next,next+334000000,350,330,1,&confirm));
    assert(!buffered_keep_deadline(0,next,351,350,1,&confirm) && !confirm);
    assert(!buffered_keep_deadline(next,next+334000000,650,350,1,&confirm));
    assert(!buffered_keep_deadline(next,next+334000000,650,640,0,&confirm));
    assert(!buffered_keep_deadline(next,next-334000000,650,640,1,&confirm));
    assert(!buffered_keep_deadline(next,next+500000000,650,640,1,&confirm));
    assert(!buffered_keep_deadline(next,next+334000000,UINT64_MAX,UINT64_MAX,1,&confirm));
}

/* Three hours against a clock that is 25 or 100 ppm off, with 4 ms of jitter. */
static void slew_test(void) {
    static const double speeds[] = {25e-6,-25e-6,100e-6,-100e-6,0};
    for (unsigned k=0; k<sizeof(speeds)/sizeof(*speeds); k++) {
        buffered_slew_t s = {0};
        double late = 0, worst = 0, frame = 1e9/44100;
        unsigned moved = 0;
        for (unsigned i=0; i<3*3600*44100/1024; i++) {
            late += speeds[k]*1024*frame;
            int d = buffered_slew(&s,(int64_t)(late + (i*7919%4001)*1000.0 - 2000000));
            late -= d*frame;
            moved += d != 0;
            if (late > worst) worst = late;
            if (-late > worst) worst = -late;
        }
        assert(worst < 4000000 && (speeds[k] || !moved));
    }
}

int main(void) {
    slew_test();
    timing_spikes();
    relock_test();
    step_test();
    handover();
    assert(!buffered_output_new(32000,1));
    assert(!buffered_output_new(44100,0));
    assert(!buffered_output_new(48000,SIZE_MAX));
    buffered_output_free(NULL);
    check(44100);
    check(48000);
    partial_handover(44100);
    partial_handover(48000);
    puts("PASS timed stereo PCM at 44100/48000 Hz, delay, pause, late trim, RTP wrap and flush");
}
