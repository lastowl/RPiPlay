#ifndef RPIPLAY_BUFFERED_OUTPUT_H
#define RPIPLAY_BUFFERED_OUTPUT_H
#include <stddef.h>
#include <stdint.h>
#include "buffered_control.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One serialized worker per stream. Keep the upstream queue compressed.
 * All counts are stereo frames, two native S16 or S32 samples each.
 * Source and destination must match the constructor selected below.
 * Store a single decoded block for partial writes and anchor changes. */
typedef struct buffered_output buffered_output_t;

/* Pulse on older webOS can report a transient 334–394 ms forward
 * correction even without an underrun. Keep feeding contiguous PCM for
 * up to two observed 100 ms write intervals while timing updates run.
 * Recheck against the advancing sample deadline on each writable poll.
 * Never extend a pending window on repeated outliers. A new stream,
 * flush or seek clears next, so no old estimate survives that boundary. */
static inline int buffered_keep_deadline(uint64_t next, uint64_t target,
                                         uint64_t ms, uint64_t last_write,
                                         int pulse, uint64_t *confirm_ms) {
    uint64_t delta = target > next ? target-next : next-target;
    if (next && pulse && target > next && delta > 300000000 && delta <= 450000000 &&
        ms >= last_write && ms-last_write < 300) {
        if (!*confirm_ms && ms <= UINT64_MAX-200) *confirm_ms = ms+200;
        if (ms < *confirm_ms) return 1;
    }
    *confirm_ms = 0;
    return next && delta <= 300000000;
}

/* The sender's clock and the TV's run at slightly different speeds (25 ppm
 * measured, 15 ms in ten minutes). Hide that by writing one frame less or more
 * per block. late_ns is how much later than due the next frame will be heard.
 * Returns 1 to leave a frame out, -1 to repeat one, 0 to write as is. Only for
 * a sink with a steady delay: PulseAudio's estimate swings by 100 ms. */
typedef struct {
    int64_t mean;
    int active;
} buffered_slew_t;

static inline int buffered_slew(buffered_slew_t *s, int64_t late_ns) {
    s->mean += (late_ns - s->mean) / 64;
    int64_t size = s->mean < 0 ? -s->mean : s->mean;
    s->active = size > (s->active ? 1000000 : 3000000);
    return !s->active ? 0 : s->mean > 0 ? 1 : -1;
}

/* Experimental recovery after a brief clock loss within one playing anchor.
 * The caller supplies fresh, identity-checked clock values only. */
typedef struct {
    buffered_anchor_t anchor;
    uint64_t generation, last_ms, media, from, to;
    int valid, lost;
    unsigned steps;     /* changes of epoch, for the log */
} buffered_relock_t;

/* A missing PTP sample may be covered for at most 30 s after lock expiry.
 * A Mac was silent for 7.6 s while a speaker joined. The TV's own clock is
 * out by at most a few ms in that time, and a lost sender ends the session.
 * This never advances the last confirmed observation. */
int buffered_output_holdover(const buffered_relock_t *state, const buffered_anchor_t *anchor,
                             uint64_t generation, uint64_t ms, uint64_t scheduled,
                             uint64_t *now);

int buffered_output_relock(buffered_relock_t *state, const buffered_anchor_t *anchor,
                           uint64_t generation, uint64_t ms, uint64_t scheduled,
                           uint64_t *now);

/* Translate an adjacent write deadline only for an equivalent clock
 * handoff. Caller must first exclude a flush or generation change. */
int buffered_output_rebase(const buffered_anchor_t *old, const buffered_anchor_t *current,
                           uint64_t old_now, uint64_t now, unsigned rate, uint64_t *next);

enum buffered_output_status {
    BUFFERED_OUTPUT_EMPTY,      /* push another decoded block */
    BUFFERED_OUTPUT_PAUSED,     /* hold until rate changes */
    BUFFERED_OUTPUT_UNSYNCED,   /* missing mapping or wrong clock */
    BUFFERED_OUTPUT_WAIT,       /* retry in wait_ns, or earlier on controls */
    BUFFERED_OUTPUT_READY,      /* frames copied to dst, possibly after trimming */
    BUFFERED_OUTPUT_DROPPED,    /* whole remainder expired */
    BUFFERED_OUTPUT_ERROR       /* bad arguments or unrepresentable times */
};

typedef struct {
    enum buffered_output_status status;
    size_t frames;
    size_t dropped;
    uint64_t wait_ns;
    uint64_t next_ns; /* READY: exact network time after the returned PCM */
} buffered_playout_t;

/* Supports 44100/48000 Hz, capacity 1..65535 frames. */
buffered_output_t *buffered_output_new(unsigned rate, size_t capacity_frames);
buffered_output_t *buffered_output_new_s32(unsigned rate, size_t capacity_frames);
void buffered_output_free(buffered_output_t *out);
size_t buffered_output_pending(const buffered_output_t *out);

/* Copies PCM and records its original packet RTP time and decoder delay
 * in samples. Return 1 accepted, 0 busy, -1 invalid. */
int buffered_output_push(buffered_output_t *out, uint32_t packet_time,
                         unsigned decoder_delay, const void *stereo, size_t frames);

/* now_ns is synchronized network time on timeline_id. latency_ns includes
 * device delay and queued PCM at the sink. Pass only the frame capacity
 * that the sink can accept immediately. Pull consumes exactly frames+dropped
 * and leaves dst unchanged unless READY. A late frame is dropped only if
 * its entire sample period has elapsed. Re-evaluate after clock updates. */
buffered_playout_t buffered_output_pull(buffered_output_t *out,
    const buffered_anchor_t *anchor, uint64_t timeline_id, uint64_t now_ns,
    uint64_t latency_ns, void *dst, size_t capacity_frames);

/* Run on seek or discontinuity before resuming. Also reset the decoder
 * and flush any frames already queued at the sink separately. */
void buffered_output_flush(buffered_output_t *out);

#ifdef __cplusplus
}
#endif
#endif
