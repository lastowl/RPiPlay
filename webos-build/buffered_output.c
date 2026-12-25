#include "buffered_output.h"
#include <stdlib.h>
#include <string.h>

/* Apply a signed time difference without narrowing a 64-bit epoch. */
static int translate(uint64_t value, uint64_t from, uint64_t to, uint64_t *result) {
    if (to >= from ? UINT64_MAX-value < to-from : value < from-to) return 0;
    *result = value + (to-from);
    return 1;
}

static uint64_t difference(uint64_t a, uint64_t b) {
    return a > b ? a-b : b-a;
}

static int same_playback(const buffered_relock_t *s, const buffered_anchor_t *a,
                         uint64_t generation) {
    return s->valid && a->valid && a->rate == 1 && generation == s->generation &&
           a->timeline_id == s->anchor.timeline_id && a->seconds == s->anchor.seconds &&
           a->fraction == s->anchor.fraction && a->rtp_time == s->anchor.rtp_time;
}

int buffered_output_holdover(const buffered_relock_t *s, const buffered_anchor_t *a,
                             uint64_t generation, uint64_t ms, uint64_t scheduled,
                             uint64_t *now) {
    if (!same_playback(s,a,generation) || ms < s->last_ms || ms-s->last_ms > 30000)
        return 0;
    uint64_t elapsed = (ms-s->last_ms)*1000000;
    if (s->media > UINT64_MAX-elapsed) return 0;
    uint64_t projected = s->media + elapsed;
    if (difference(scheduled,projected) > UINT64_C(500000000)) return 0;
    *now = projected;
    return 1;
}

/* The same sender may resume with a changed correction after election.
 * Project the last good media time once, only if the queued packet agrees.
 * Subsequent reads advance on the reacquired clock, never on local time. */
int buffered_output_relock(buffered_relock_t *s, const buffered_anchor_t *a,
                           uint64_t generation, uint64_t ms, uint64_t scheduled,
                           uint64_t *now) {
    if (!a->valid || a->rate != 1) { s->valid = 0; return 0; }
    /* The clock can also move to a group's epoch without losing lock. */
    if (!s->lost && same_playback(s,a,generation) && ms >= s->last_ms) {
        uint64_t mapped, expected = s->media + (ms-s->last_ms)*1000000;
        s->lost = !translate(*now,s->from,s->to,&mapped) ||
                  difference(mapped,expected) > UINT64_C(1000000000);
    }
    if (!same_playback(s,a,generation)) {
        *s = (buffered_relock_t){.anchor=*a, .generation=generation, .valid=1};
    } else if (s->lost && (ms < s->last_ms || ms-s->last_ms > 600000)) {
        /* Never extrapolate through a very long outage. Allow direct
         * recovery once the sender and queued timestamps agree again. */
        if (difference(*now,scheduled) > UINT64_C(2000000000)) return 0;
        s->from = s->to = 0;
    } else if (s->lost) {
        uint64_t elapsed = (ms-s->last_ms)*1000000;
        if (UINT64_MAX-s->media < elapsed) return 0;
        uint64_t expected = s->media + elapsed, mapped;
        if (!translate(*now,s->from,s->to,&mapped) ||
            difference(mapped,expected) > UINT64_C(1000000000)) {
            if (difference(*now,expected) <= UINT64_C(1000000000)) {
                s->from = s->to = 0;
                s->steps++;
            } else {
                /* Sound that waited through the outage is late, not wrong. */
                if (scheduled > expected && scheduled-expected > UINT64_C(2000000000)) return 0;
                if (scheduled < s->media && s->media-scheduled > UINT64_C(2000000000)) return 0;
                s->from = *now;
                s->to = expected;
                s->steps++;
            }
        }
    }
    if (!translate(*now,s->from,s->to,now)) return 0;
    s->lost = 0;
    s->last_ms = ms;
    s->media = *now;
    return 1;
}

int buffered_output_rebase(const buffered_anchor_t *old, const buffered_anchor_t *current,
                           uint64_t old_now, uint64_t now, unsigned rate, uint64_t *next) {
    uint64_t a, b, projected, shifted;
    if (!*next || old->timeline_id == current->timeline_id ||
        old->rtp_time != current->rtp_time ||
        !buffered_pcm_time(old,old->timeline_id,old->rtp_time,rate,0,&a) ||
        !buffered_pcm_time(current,current->timeline_id,current->rtp_time,rate,0,&b) ||
        !translate(old_now,a,b,&projected) ||
        !translate(*next,a,b,&shifted) || !shifted) return 0;
    /* The prior clock is extrapolated using millisecond monotonic time.
     * Allow quantization and small PTP jitter, never a material time step. */
    if ((now > projected ? now-projected : projected-now) > 3000000) return 0;
    *next = shifted;
    return 1;
}

struct buffered_output {
    unsigned rate, delay;
    uint32_t packet_time;
    size_t capacity, frames, cursor;
    size_t frame_bytes;
    unsigned char samples[];
};

static buffered_output_t *allocate_output(unsigned rate, size_t capacity_frames, size_t frame_bytes) {
    if ((rate != 44100 && rate != 48000) || !capacity_frames || capacity_frames > UINT16_MAX)
        return NULL;
    buffered_output_t *out = calloc(1, sizeof(*out) + capacity_frames * frame_bytes);
    if (out) {
        out->rate = rate;
        out->frame_bytes = frame_bytes;
        out->capacity = capacity_frames;
    }
    return out;
}

buffered_output_t *buffered_output_new(unsigned rate, size_t capacity_frames) {
    return allocate_output(rate, capacity_frames, 2 * sizeof(int16_t));
}

buffered_output_t *buffered_output_new_s32(unsigned rate, size_t capacity_frames) {
    return allocate_output(rate, capacity_frames, 2 * sizeof(int32_t));
}

size_t buffered_output_pending(const buffered_output_t *out) {
    return out ? out->frames - out->cursor : 0;
}

void buffered_output_flush(buffered_output_t *out) {
    if (!out) return;
    memset(out->samples, 0, out->frames * out->frame_bytes);
    out->frames = out->cursor = 0;
    out->packet_time = out->delay = 0;
}

void buffered_output_free(buffered_output_t *out) {
    buffered_output_flush(out);
    free(out);
}

int buffered_output_push(buffered_output_t *out, uint32_t packet_time,
                         unsigned decoder_delay, const void *stereo, size_t frames) {
    if (!out || !stereo || !frames || frames > out->capacity) return -1;
    if (buffered_output_pending(out)) return 0;
    memcpy(out->samples, stereo, frames * out->frame_bytes);
    out->frames = frames;
    out->cursor = 0;
    out->packet_time = packet_time;
    out->delay = decoder_delay;
    return 1;
}

static int frame_time(const buffered_output_t *out, const buffered_anchor_t *anchor,
                      uint64_t timeline_id, size_t index, uint64_t *time_ns) {
    /* Recompute from RTP, avoiding cumulative rounding at e.g. 44100 Hz. */
    return buffered_pcm_time(anchor, timeline_id, out->packet_time + (uint32_t)index,
                             out->rate, out->delay, time_ns);
}

buffered_playout_t buffered_output_pull(buffered_output_t *out,
    const buffered_anchor_t *anchor, uint64_t timeline_id, uint64_t now_ns,
    uint64_t latency_ns, void *dst, size_t capacity_frames) {
    const buffered_playout_t error = { .status = BUFFERED_OUTPUT_ERROR };
    if (!out || !anchor || !dst || !capacity_frames) return error;
    if (!buffered_output_pending(out)) return (buffered_playout_t){.status=BUFFERED_OUTPUT_EMPTY};
    if (anchor->rate == 0) return (buffered_playout_t){.status=BUFFERED_OUTPUT_PAUSED};
    if (!anchor->valid || anchor->timeline_id != timeline_id)
        return (buffered_playout_t){.status=BUFFERED_OUTPUT_UNSYNCED};
    if (latency_ns > UINT64_MAX - now_ns) return error;
    uint64_t target = now_ns + latency_ns, first, end;
    if (!frame_time(out, anchor, timeline_id, out->cursor, &first) ||
        !frame_time(out, anchor, timeline_id, out->frames, &end) || end <= first)
        return error;
    if (target < first)
        return (buffered_playout_t){.status=BUFFERED_OUTPUT_WAIT, .wait_ns=first-target};
    if (target >= end) {
        size_t expired = buffered_output_pending(out);
        buffered_output_flush(out);
        return (buffered_playout_t){.status=BUFFERED_OUTPUT_DROPPED, .dropped=expired};
    }

    /* The first unexpired sample is the last sample starting at or before
     * target. Binary search only for late blocks, respecting integer ns
     * boundaries on both sides of the anchor and across RTP wrap. */
    size_t begin = out->cursor, limit = out->frames;
    if (target != first) {
        while (limit - begin > 1) {
            size_t mid = begin + (limit - begin) / 2;
            uint64_t when;
            if (!frame_time(out, anchor, timeline_id, mid, &when)) return error;
            if (when <= target) begin = mid;
            else limit = mid;
        }
    }
    size_t count = out->frames - begin;
    if (count > capacity_frames) count = capacity_frames;
    size_t skipped = begin - out->cursor;
    uint64_t next;
    if (!frame_time(out, anchor, timeline_id, begin + count, &next)) return error;
    memcpy(dst, out->samples + begin * out->frame_bytes, count * out->frame_bytes);
    out->cursor = begin + count;
    return (buffered_playout_t){.status=BUFFERED_OUTPUT_READY, .frames=count, .dropped=skipped, .next_ns=next};
}
