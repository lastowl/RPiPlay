/* Real ALAC decoder with a deterministic, device-free PCM sink. */
#include "realtime_music.h"
#include "buffered_sink.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

struct buffered_sink { int live; };
static buffered_sink_t sink;
static unsigned rate, bits;
#ifdef RPIPLAY_OMX_AUDIO
static int omx_attempts, omx_unavailable;
static uint64_t now_ms = 1000;
int clock_gettime(clockid_t id, struct timespec *t) {
    assert(id == CLOCK_MONOTONIC);
    t->tv_sec = now_ms / 1000;
    t->tv_nsec = (now_ms % 1000) * 1000000;
    return 0;
}
#endif
static int ready = 1, fail_open, fail_write, fail_flush;
static size_t capacity = 137, allowance, written, polls, flushes;

static buffered_sink_t *open_sink(unsigned requested_rate, unsigned requested_bits) {
    assert(!sink.live && requested_rate == rate && requested_bits == bits);
    if (fail_open) return NULL;
    sink.live = 1;
    return &sink;
}
buffered_sink_t *buffered_sink_open(unsigned hz) { return open_sink(hz,16); }
buffered_sink_t *buffered_sink_open_s32(unsigned hz) { return open_sink(hz,24); }
#ifdef RPIPLAY_OMX_AUDIO
buffered_sink_t *buffered_sink_open_omx(unsigned hz, int wide, unsigned output_bits) {
    assert(output_bits == (wide && (getenv("TEST_WIDE") || getenv("PROBE_AUTO_STALL")) ? 24u : 16u));
    ++omx_attempts;
    if (omx_unavailable) return NULL;
    return open_sink(hz, wide ? 24 : 16);
}
#endif
int buffered_sink_poll(buffered_sink_t *s, size_t *frames, uint64_t *latency) {
    assert(s == &sink && s->live);
    ++polls;
    *frames = allowance = ready > 0 ? capacity : 0;
    *latency = 0;
    return ready;
}
static int write_pcm(buffered_sink_t *s, const void *src, size_t n, size_t stride) {
    assert(s == &sink && s->live && n && n <= allowance && n <= 1024);
    allowance = 0;
    if (fail_write) return -1;
    assert(fwrite(src, stride, n, stdout) == n);
    written += n;
    return 0;
}
int buffered_sink_write(buffered_sink_t *s, const int16_t *src, size_t n) {
    assert(bits == 16);
    return write_pcm(s,src,n,2*sizeof(*src));
}
int buffered_sink_write_s32(buffered_sink_t *s, const int32_t *src, size_t n) {
    assert(bits == 24);
    return write_pcm(s,src,n,2*sizeof(*src));
}
int buffered_sink_flush(buffered_sink_t *s) {
    assert(s == &sink && s->live);
    ++flushes;
    return fail_flush ? -1 : 0;
}
void buffered_sink_close(buffered_sink_t *s) {
    assert(s == &sink && s->live);
    s->live = 0;
}

static uint8_t packet[2][4096];
static size_t len[2];

static void feed(void *ctx, int which, int count) {
    while (count--) realtime_music_packet(ctx, packet[which], len[which]);
}
static void tick(void *ctx, int count) {
    while (count--) realtime_music_tick(ctx);
}

static void *start_music(void) {
    return bits == 16 ? realtime_music_open(rate,352) :
                        realtime_music_open_bits(rate,352,bits);
}

int main(int argc, char **argv) {
    assert(argc == 3);
    rate = atoi(argv[1]);
    bits = atoi(argv[2]);
    for (int i=0; i<2; ++i) {
        int high = getchar(), low = getchar();
        assert(high >= 0 && low >= 0);
        len[i] = high*256 + low;
        assert(len[i] <= sizeof(packet[i]));
        assert(fread(packet[i],1,len[i],stdin) == len[i]);
    }
    if (getenv("TEST_SILENCE")) {
        capacity=352;
        void *ctx=start_music();
        assert(ctx && !realtime_music_silent(ctx));
        feed(ctx,0,8);
        tick(ctx,8);
        for (int i=0; i<72; i++) {
            feed(ctx,1,1);
            tick(ctx,1);
            assert(realtime_music_silent(ctx)==((unsigned)(i+1)*352 >= rate/2));
        }
        feed(ctx,0,1);
        tick(ctx,1);
        assert(!realtime_music_silent(ctx));
        realtime_music_close(ctx);
        return 0;
    }
#ifdef RPIPLAY_OMX_AUDIO
    if (getenv("PROBE_AUTO_FIRST")) {
        /* Auto starts on OpenMAX. A stall or a missing plugin leaves PulseAudio,
         * and neither output is tried again. */
        assert(!setenv("RPIPLAY_AUDIO_BACKEND","auto",1));
        for (int i=0; i<2; ++i) {
            omx_attempts = 0;
            omx_unavailable = i;
            capacity = 352;
            void *ctx = start_music();
            assert(ctx && omx_attempts == 1);
            feed(ctx,0,8);
            tick(ctx,1);
            for (int j=0; j<2; ++j) {
                capacity = 0;
                feed(ctx,0,8);
                tick(ctx,1);
                now_ms += 1500;
                feed(ctx,0,1);
                tick(ctx,1);
                capacity = 352;
                tick(ctx,20);
            }
            assert(omx_attempts == 1 && realtime_music_written(ctx) == 26*352);
            realtime_music_close(ctx);
        }
        return 0;
    }
    if (getenv("PROBE_AUTO_STALL")) {
        for (int i=0; i<5; ++i) {
            assert(!setenv("RPIPLAY_AUDIO_BACKEND",i==0 ? "pulse" : "auto",1));
            omx_attempts = 0;
            omx_unavailable = i==3;
            void *ctx=start_music();
            assert(ctx && !omx_attempts);
            capacity=352;
            ready=1;
            feed(ctx,0,8);
            tick(ctx,1);
            /* Idle, flush and a silent backlog must not spend the attempt. */
            capacity=0;
            feed(ctx,0,1);
            tick(ctx,55);
            now_ms+=5000;
            tick(ctx,1);
            assert(!omx_attempts);
            feed(ctx,0,1);
            tick(ctx,1);
            now_ms+=4000;
            realtime_music_flush(ctx);
            feed(ctx,1,8);
            tick(ctx,1);
            now_ms+=4000;
            feed(ctx,1,1);
            tick(ctx,1);
            assert(!omx_attempts);
            realtime_music_flush(ctx);
            ready=i==2 ? 0 : 1;
            feed(ctx,0,8);
            tick(ctx,1);
            now_ms+=ready ? 1499 : 2999;
            feed(ctx,0,1);
            tick(ctx,1);
            assert(!omx_attempts);
            now_ms++;
            feed(ctx,0,1);
            tick(ctx,1);
            assert(omx_attempts==(i!=0));
            ready=1;
            capacity=352;
            fail_write=i==4;
            tick(ctx,1);
            fail_write=0;
            tick(ctx,12);
            assert(realtime_music_written(ctx)==11*352);
            capacity=0;
            feed(ctx,0,8);
            tick(ctx,1);
            now_ms+=4000;
            feed(ctx,0,1);
            tick(ctx,1);
            assert(omx_attempts==(i!=0));
            realtime_music_close(ctx);
        }
        return 0;
    }
    if (getenv("TEST_REALTIME_ROUTES")) {
        assert(!setenv("RPIPLAY_AUDIO_BACKEND",getenv("TEST_WIDE") ? "omx24" : "omx",1));
        for (int i = 0; i < 6; i++) {
            omx_unavailable = i == 0;
            void *ctx = start_music();
            assert(ctx && omx_attempts == i+1);
            feed(ctx,0,8);
            if (i == 1) ready = -1;
            if (i == 2 || i == 4) fail_write = 1;
            if (i == 4) fail_open = 1;
            if (i == 3) {
                fail_flush = 1;
                realtime_music_flush(ctx);
                fail_flush = 0;
                feed(ctx,0,8);
            }
            if (i == 5) assert(!setenv("RPIPLAY_AUDIO_BACKEND","pulse",1));
            tick(ctx,1);
            fail_write = fail_open = 0;
            ready = 1;
            tick(ctx,50);
            assert(realtime_music_written(ctx) == (i == 4 ? 0 : 8*352));
            realtime_music_close(ctx);
            assert(!sink.live && omx_attempts == i+1);
        }
        void *ctx = start_music();
        assert(ctx && omx_attempts == 6);
        realtime_music_close(ctx);
        return 0;
    }
#endif
    assert(!realtime_music_open(96000,352) && !realtime_music_open(rate,4096));
    assert(!realtime_music_open_bits(rate,352,32));
    assert(!realtime_music_open_bits(rate,352,0));
    assert(!realtime_music_open_bits(192000,352,24));
    assert(!realtime_music_open_bits(rate,4096,24));
    fail_open = 1;
    assert(!start_music());
    fail_open = 0;
    if (getenv("TEST_CLASSIC")) {
        /* A classic sender's two seconds arrive before the sink takes any. */
        void *lead = start_music();
        assert(lead);
        realtime_music_reserve(lead, rate*5/2);
        for (int round = 0; round < 2; ++round) {
            size_t before = written;
            capacity = 0;
            feed(lead,0,2*rate/352);
            tick(lead,3);
            assert(written == before);
            capacity = 1024;
            tick(lead,200);
            assert(written - before == 2*rate/352*352);
            realtime_music_flush(lead);
        }
        realtime_music_close(lead);
        return 0;
    }
    void *ctx = start_music();
    assert(ctx);
    realtime_music_packet(ctx,NULL,0);
    feed(ctx,0,7);
    feed(ctx,1,1);
    tick(ctx,10);
    assert(!written && polls == 10);
    realtime_music_flush(ctx);
    assert(flushes == 1);

    /* The sink is still flushing as new audio arrives. */
    ready = 0;
    feed(ctx,0,8);
    tick(ctx,3);
    assert(!written);
    ready = 1;
    tick(ctx,1);
    assert(written == 137);
    capacity = 0;
    tick(ctx,3);
    assert(written == 137);
    capacity = 137;
    tick(ctx,21);
    assert(written == 8*352);
    feed(ctx,1,1);
    tick(ctx,1);
    assert(written == 8*352 + 119);

    /* Re-prime after starvation. A short clip must still drain. */
    tick(ctx,55);
    feed(ctx,1,1);
    tick(ctx,49);
    assert(written == 8*352 + 119);
    tick(ctx,1);
    assert(written == 8*352 + 238);

    /* Discard the rest of a partially consumed block on seek. */
    feed(ctx,0,8);
    tick(ctx,1);
    assert(written == 8*352 + 238 + 137);
    realtime_music_flush(ctx);
    feed(ctx,1,1);
    tick(ctx,1);
    assert(written == 8*352 + 238 + 137 && flushes == 2);

    /* Overflow by 119 frames. Last full packet straddles the ring end. */
    capacity = 0;
    feed(ctx,0,52);
    tick(ctx,10);
    capacity = 4096;
    tick(ctx,20);
    assert(written == 60*352 + 238 + 137);
    realtime_music_close(ctx);

    /* A ready but full sink blocks during a resend burst. A run of 52
     * packets used to lose 7,040 frames. Preserve the entire queue and
     * verify the first write still happens on the eighth packet. */
    ctx = start_music();
    assert(ctx);
    capacity = 352;
    feed(ctx,0,7);
    tick(ctx,1);
    assert(!realtime_music_written(ctx));
    feed(ctx,0,1);
    tick(ctx,1);
    assert(realtime_music_written(ctx) == 352);
    capacity = 0;
    feed(ctx,0,45);
    tick(ctx,10);
    assert(realtime_music_written(ctx) == 352);
    capacity = 1024;
    tick(ctx,20);
    assert(realtime_music_written(ctx) == 53*352);
    realtime_music_close(ctx);

    /* A delayed RTP resend can release the entire 96-packet reorder
     * window between ticks. Keep all audio if the sink can absorb it.
     * Offset the head so one pressure write hits the ring boundary. */
    ctx = start_music();
    assert(ctx);
    capacity = 357;
    feed(ctx,1,1);
    feed(ctx,0,96);
    capacity = 4096;
    tick(ctx,20);
    assert(realtime_music_written(ctx) == 96*352 + 119);
    realtime_music_close(ctx);

    /* A sink still connecting must not block the RTP thread. */
    ctx = start_music();
    assert(ctx);
    ready = 0;
    size_t start = polls;
    feed(ctx,1,1);
    feed(ctx,0,52);
    assert(polls == start + 1 && !realtime_music_written(ctx));
    ready = 1;
    tick(ctx,20);
    assert(realtime_music_written(ctx) == 52*352);
    realtime_music_close(ctx);

    /* Cap pressure work even if the sink only accepts tiny writes.
     * 2 x 50 written, 19 evicted, the full 52 packets still queued. */
    ctx = start_music();
    assert(ctx);
    capacity = 50;
    start = polls;
    feed(ctx,1,1);
    feed(ctx,0,52);
    assert(polls == start + 2 && realtime_music_written(ctx) == 100);
    capacity = 4096;
    tick(ctx,20);
    assert(realtime_music_written(ctx) == 52*352 + 100);
    realtime_music_close(ctx);

    for (int i = 0; i < 3; ++i) {
        ctx = start_music();
        assert(ctx);
        ready = i == 0 ? -1 : 1;
        fail_write = i == 1;
        fail_flush = i == 2;
        if (fail_flush) realtime_music_flush(ctx);
        else {
            feed(ctx,0,8);
            tick(ctx,1);
        }
        size_t before = polls;
        tick(ctx,10);
        assert(polls == before);
        realtime_music_close(ctx);
        assert(!sink.live);
    }
    realtime_music_close(NULL);
}
