/* Classic music against a simulated sender clock and output device.
 * Every frame carries its own number, so each one's time of sounding can be
 * compared with the time the sender asked for. Nothing here waits. */
#include "realtime_music.h"
#include "raop_classic.h"
#include "buffered_sink.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { RATE = 44100, SPF = 352, STEP = 2000000 };
#define MS 1000000LL
#define SECOND (1000*MS)
#define FRAMES(n) ((int64_t)(n) * SECOND / RATE)

static int64_t now = 100 * SECOND;
int clock_gettime(clockid_t id, struct timespec *t) {
    assert(id == CLOCK_MONOTONIC);
    t->tv_sec = now / SECOND;
    t->tv_nsec = now % SECOND;
    return 0;
}

/* The device plays its queue in real time, scaled by ppm, and each frame is
 * heard a fixed time after it leaves the queue. */
struct buffered_sink { int live; };
static buffered_sink_t sink;
static int64_t empties, hardware, unreported, spike;
static int ppm, blocked, opened_omx;

/* The sender: frame number origin + n is due at start + n. */
static uint32_t origin;
static int64_t start;
static int64_t worst, first_heard, last_error;
static size_t heard, silence;
static uint32_t next_frame;     /* expected number, while continuous */
static size_t breaks;

static void reset(void) {
    worst = first_heard = last_error = 0;
    heard = silence = breaks = 0;
}
buffered_sink_t *buffered_sink_open(unsigned hz) {
    assert(hz == RATE && !sink.live);
    sink.live = 1;
    empties = 0;
    return &sink;
}
buffered_sink_t *buffered_sink_open_s32(unsigned hz) { (void)hz; abort(); }
#ifdef RPIPLAY_OMX_AUDIO
buffered_sink_t *buffered_sink_open_omx(unsigned hz, int wide, unsigned bits) {
    (void)wide; (void)bits;
    ++opened_omx;
    return buffered_sink_open(hz);
}
#endif
int buffered_sink_poll(buffered_sink_t *s, size_t *frames, uint64_t *latency) {
    assert(s->live);
    int64_t queued = empties > now ? empties - now : 0;
    *latency = (uint64_t)(queued + hardware + spike);
    int64_t room = 100*MS - queued;
    *frames = room > 5*MS && !blocked ? (size_t)(room * RATE / SECOND) : 0;
    return 1;
}
int buffered_sink_write(buffered_sink_t *s, const int16_t *src, size_t n) {
    assert(s->live && n);
    if (empties < now) empties = now;
    for (size_t i = 0; i < n; i++) {
        int64_t when = empties + FRAMES(i) + hardware + unreported;
        uint32_t id = (uint32_t)(uint16_t)src[2*i] << 16 | (uint16_t)src[2*i + 1];
        if (!id && (!heard || next_frame)) { silence++; continue; }
        int64_t error = when - (start + FRAMES((int32_t)(id - origin)));
        if (!heard++) first_heard = when;
        else if (id != next_frame) breaks++;
        next_frame = id + 1;
        last_error = error;
        if (llabs(error) > worst) worst = llabs(error);
    }
    empties += FRAMES(n) - FRAMES(n) * ppm / 1000000;
    return 0;
}
int buffered_sink_write_s32(buffered_sink_t *s, const int32_t *src, size_t n) {
    (void)s; (void)src; (void)n; abort();
}
int buffered_sink_flush(buffered_sink_t *s) { assert(s->live); empties = 0; return 0; }
void buffered_sink_close(buffered_sink_t *s) { assert(s->live); s->live = 0; }

static uint32_t sent;           /* frames sent since origin */
static int64_t next_sync;
static int syncing = 1, lose;
static int64_t clock_error;     /* added to what the sync says */

static void *open_music(void) {
    void *m = realtime_music_open_codec(RAOP_MUSIC_PCM, RATE, SPF, 16);
    assert(m);
    realtime_music_reserve(m, RATE * 7 / 2);
    return m;
}

/* A sender with a two second lead, from frame first onwards. */
static void begin(uint32_t first, int64_t lead) {
    origin = first;
    start = now + lead;
    sent = 0;
    next_sync = now;
    reset();
}

static void sync_now(void *m) {
    int64_t at = (now - start) * RATE / SECOND;
    realtime_music_clock(m, origin + (uint32_t)(int32_t)at, start + FRAMES(at) + clock_error);
}

static void send_packet(void *m) {
    uint8_t p[4*SPF];
    for (unsigned i = 0; i < SPF; i++) {
        uint32_t id = origin + sent + i;
        p[4*i] = id >> 24;
        p[4*i + 1] = id >> 16;
        p[4*i + 2] = id >> 8;
        p[4*i + 3] = id;
    }
    if (lose) lose--;
    else realtime_music_packet_at(m, p, sizeof(p), origin + sent);
    sent += SPF;
}

/* Send until each frame is on its way lead before it is due. */
static void run(void *m, int64_t duration, int64_t lead) {
    for (int64_t end = now + duration; now < end; now += STEP) {
        if (syncing && now >= next_sync) {
            sync_now(m);
            next_sync += SECOND;
        }
        while (start + FRAMES(sent) <= now + lead) send_packet(m);
        realtime_music_tick(m);
    }
}

/* No more packets: play out what is queued. */
static void drain(void *m, int64_t duration) {
    for (int64_t end = now + duration; now < end; now += STEP) realtime_music_tick(m);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    const char *test = argv[1];
    const int64_t lead = 2 * SECOND;
    hardware = 60*MS;
    void *m = open_music();
    if (!strcmp(test, "steady")) {
        /* Across the wrap of RTP time. */
        begin(UINT32_MAX - 5*RATE, lead);
        run(m, 20*SECOND, lead);
        assert(heard > 17*RATE && !breaks);
        assert(llabs(first_heard - start) < MS && worst < MS);
        assert(!opened_omx);        /* two seconds of waiting is no stall */
    } else if (!strcmp(test, "trim")) {
        /* The environment promises 80 ms that the device does not report. */
        unreported = 80*MS;
        begin(1, lead);
        run(m, 10*SECOND, lead);
        assert(heard && worst < MS && !breaks);
    } else if (!strcmp(test, "drift")) {
        for (int i = 0; i < 2; i++) {
            ppm = i ? -200 : 200;
            begin(1, lead);
            run(m, 180*SECOND, lead);
            assert(worst < 8*MS && breaks > 10);
            realtime_music_flush(m);
        }
    } else if (!strcmp(test, "pause")) {
        begin(1000, lead);
        run(m, 5*SECOND, lead);
        assert(worst < MS);
        realtime_music_flush(m);
        size_t before = heard;
        drain(m, 30*SECOND);
        assert(heard == before);
        /* RTP time went on from the same place, thirty seconds later. */
        begin(1000 + 3*RATE, lead);
        run(m, 5*SECOND, lead);
        assert(worst < MS && llabs(first_heard - start) < MS && !breaks);
        realtime_music_flush(m);
        /* A seek backwards with a flush. */
        begin(7, lead);
        run(m, 5*SECOND, lead);
        assert(worst < MS && !breaks);
    } else if (!strcmp(test, "seek") || !strcmp(test, "seek-back")) {
        /* A new position with no FLUSH: the old sound ends, the new is timed. */
        begin(100000000, lead);
        run(m, 5*SECOND, lead);
        int64_t old_end = start + FRAMES(sent);
        origin = test[4] ? 50000000 : 150000000;
        sent = 0;
        start = old_end + 100*MS;
        /* The syncs move on at once, while old sound is still queued. */
        reset();
        next_sync = now;
        run(m, 8*SECOND, lead);
        assert(heard > 5*RATE && next_frame - origin < 10*RATE);
        assert(llabs(last_error) < 6*MS);
    } else if (!strcmp(test, "clockless")) {
        syncing = 0;
        begin(1, lead);
        run(m, 6*SECOND, lead);
        /* Late by the wait for a clock, but every frame is there. */
        assert(first_heard < start && heard > 4*RATE && !breaks);
    } else if (!strcmp(test, "late-clock")) {
        begin(1, lead);
        next_sync = now + 900*MS;
        run(m, 5*SECOND, lead);
        assert(worst < MS && !breaks);
    } else if (!strcmp(test, "lost")) {
        begin(1, lead);
        run(m, 3*SECOND, lead);
        lose = 5;
        run(m, 7*SECOND, lead);
        assert(worst < MS && breaks == 1);
        /* The gap is silence, after the padding at the start. */
        assert(silence >= 5*SPF && silence < 5*SPF + RATE/50);
    } else if (!strcmp(test, "no-lead")) {
        /* Everything is already too late. It must be heard all the same. */
        begin(1, 0);
        run(m, 10*SECOND, 0);
        assert(heard > 5*RATE);
    } else if (!strcmp(test, "bad-sync")) {
        begin(1, lead);
        run(m, 5*SECOND, lead);
        clock_error = 700*MS;       /* one wild reading */
        run(m, SECOND, lead);
        clock_error = 0;
        run(m, 5*SECOND, lead);
        assert(worst < 2*MS && !breaks);
    } else if (!strcmp(test, "step")) {
        begin(1, lead);
        run(m, 5*SECOND, lead);
        assert(worst < MS);
        start += 200*MS;            /* the sender's clock really moved */
        run(m, 12*SECOND, lead);
        assert(llabs(last_error) < 6*MS);
    } else if (!strcmp(test, "spike")) {
        /* PulseAudio briefly reports a third of a second too much. */
        begin(1, lead);
        run(m, 5*SECOND, lead);
        for (int i = 0; i < 10; i++) {
            spike = 350*MS;
            run(m, 200*MS, lead);
            spike = 0;
            run(m, 2*SECOND, lead);
        }
        assert(worst < MS && !breaks);
    } else if (!strcmp(test, "wander")) {
        /* As seen on the TV: the report is off for two seconds, then right,
         * while a Mac sends 2.25 s ahead. Nothing may be skipped or lost. */
        begin(1, 2250*MS);
        run(m, 4*SECOND, 2250*MS);
        for (int i = 0; i < 4; i++) {
            spike = 176*MS;
            run(m, 2500*MS, 2250*MS);
            spike = 0;
            run(m, 4*SECOND, 2250*MS);
        }
        assert(worst < 2*MS && !breaks);
    } else if (!strcmp(test, "nonsense")) {
        /* A latency that never settles must not chop the music for ever. */
        begin(1, lead);
        for (int i = 0; i < 60; i++) {
            spike = i & 4 ? 400*MS : 0;
            run(m, SECOND, lead);
        }
        assert(heard > 50*RATE && breaks <= 3);
    } else abort();
    realtime_music_close(m);
    printf("worst_us=%lld breaks=%zu silence=%zu\n", (long long)(worst/1000), breaks, silence);
    return 0;
}
