#ifndef RPIPLAY_BUFFERED_CONTROL_H
#define RPIPLAY_BUFFERED_CONTROL_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One zero-initialized state per type 103 stream. Serialize control updates
 * and frame decisions with the stream queue. Zero the state on teardown. */
enum { BUFFERED_FLUSH_LIMIT = 8 };
typedef struct {
    int rate;                 /* 0 paused, 1 playing */
    int valid;                /* complete clock mapping present */
    uint32_t rtp_time;
    uint64_t timeline_id, seconds, fraction; /* fraction in units of 2^-64 s */
} buffered_anchor_t;

typedef struct {
    uint32_t from_seq, from_ts, until_seq, until_ts;
    int immediate;
} buffered_flush_t;

typedef struct {
    buffered_anchor_t anchor;
    uint64_t generation; /* decoder history invalidation counter */
    size_t count;
    buffered_flush_t pending[BUFFERED_FLUSH_LIMIT];
} buffered_control_t;

enum buffered_control_result {
    BUFFERED_CONTROL_OK, BUFFERED_CONTROL_INVALID, BUFFERED_CONTROL_FULL
};

/* Accept FLUSHBUFFERED or SETRATEANCHORTIME with a binary plist dictionary.
 * Failure leaves state untouched. An immediate flush cancels previous flushes
 * and invalidates the anchor. A rate-only update preserves the clock mapping. */
enum buffered_control_result buffered_control_apply(buffered_control_t *state,
    const char *method, const void *body, size_t length);

/* Network time of the first PCM frame emitted for this packet, before
 * speaker latency compensation. Delay is in source sample frames. Caller
 * supplies the synchronized clock identity. Returns 0 without a valid
 * playing anchor, for ambiguous wraparound or on range errors. */
int buffered_pcm_time(const buffered_anchor_t *anchor, uint64_t timeline_id,
    uint32_t packet_time, unsigned sample_rate, unsigned delay, uint64_t *time_ns);

/* Call in TCP order at the queue head, including while paused. Drop (1)
 * sequences in [from_seq, until_seq), keep (0) the first retained sequence.
 * -1 indicates invalid input or an ambiguous half-ring comparison. As for
 * buffered_frame_t, use 24-bit sequence values. Pending windows must stay
 * within half a ring of the read position. RTP timestamps remain available
 * to the sample scheduler; this function only classifies whole records. */
int buffered_control_drop(buffered_control_t *state, uint32_t sequence);

#ifdef __cplusplus
}
#endif
#endif
