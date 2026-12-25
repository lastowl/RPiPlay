#include "buffered_control.h"
#include <plist/plist.h>
#include <string.h>

enum { SEQ_MASK = 0xffffff, HALF_RING = 0x800000 };

static int integer(plist_t dict, const char *name, uint64_t *out) {
    plist_t node = plist_dict_get_item(dict, name);
    if (!node || plist_get_node_type(node) != PLIST_UINT) return 0;
    plist_get_uint_val(node, out);
    return 1;
}

static int bounded(plist_t dict, const char *name, uint32_t max, uint32_t *out) {
    uint64_t n = 0;
    if (!integer(dict, name, &n) || n > max) return 0;
    *out = (uint32_t)n;
    return 1;
}

static enum buffered_control_result set_rate(buffered_control_t *s, plist_t dict) {
    buffered_anchor_t anchor = s->anchor;
    plist_t rate = plist_dict_get_item(dict, "rate");
    if (!rate) return BUFFERED_CONTROL_INVALID;
    if (plist_get_node_type(rate) == PLIST_REAL) {
        double value = 0;
        plist_get_real_val(rate, &value);
        if (value != 0 && value != 1) return BUFFERED_CONTROL_INVALID;
        anchor.rate = (int)value;
    } else {
        uint32_t value;
        if (!bounded(dict, "rate", 1, &value)) return BUFFERED_CONTROL_INVALID;
        anchor.rate = (int)value;
    }
    if (plist_dict_get_item(dict, "networkTimeTimelineID") ||
        plist_dict_get_item(dict, "networkTimeSecs") ||
        plist_dict_get_item(dict, "networkTimeFrac") ||
        plist_dict_get_item(dict, "rtpTime")) {
        if (!integer(dict, "networkTimeTimelineID", &anchor.timeline_id) ||
            !integer(dict, "networkTimeSecs", &anchor.seconds) ||
            !integer(dict, "networkTimeFrac", &anchor.fraction) ||
            !bounded(dict, "rtpTime", UINT32_MAX, &anchor.rtp_time))
            return BUFFERED_CONTROL_INVALID;
        anchor.valid = 1;
    }
    s->anchor = anchor;
    return BUFFERED_CONTROL_OK;
}

static enum buffered_control_result flush(buffered_control_t *s, plist_t dict) {
    buffered_flush_t f = {0};
    if (!bounded(dict, "flushUntilSeq", SEQ_MASK, &f.until_seq) ||
        !bounded(dict, "flushUntilTS", UINT32_MAX, &f.until_ts))
        return BUFFERED_CONTROL_INVALID;
    if (plist_dict_get_item(dict, "flushFromSeq") || plist_dict_get_item(dict, "flushFromTS")) {
        if (!bounded(dict, "flushFromSeq", SEQ_MASK, &f.from_seq) ||
            !bounded(dict, "flushFromTS", UINT32_MAX, &f.from_ts) ||
            ((f.until_seq - f.from_seq) & SEQ_MASK) >= HALF_RING)
            return BUFFERED_CONTROL_INVALID;
        if (f.from_seq == f.until_seq) return BUFFERED_CONTROL_OK;
        for (size_t i = 0; i < s->count; ++i) {
            const buffered_flush_t *p = &s->pending[i];
            if (!p->immediate && p->from_seq == f.from_seq && p->from_ts == f.from_ts &&
                p->until_seq == f.until_seq && p->until_ts == f.until_ts)
                return BUFFERED_CONTROL_OK;
        }
        if (s->count == BUFFERED_FLUSH_LIMIT) return BUFFERED_CONTROL_FULL;
    } else {
        f.immediate = 1;
        *s = (buffered_control_t){.generation = s->generation + 1};
    }
    s->pending[s->count++] = f;
    return BUFFERED_CONTROL_OK;
}

enum buffered_control_result buffered_control_apply(buffered_control_t *state,
    const char *method, const void *body, size_t length) {
    if (!state || !method || !body || length < 40 || length > UINT32_MAX ||
        memcmp(body, "bplist00", 8)) return BUFFERED_CONTROL_INVALID;
    plist_t dict = NULL;
    plist_from_bin(body, (uint32_t)length, &dict);
    enum buffered_control_result result = BUFFERED_CONTROL_INVALID;
    if (dict && plist_get_node_type(dict) == PLIST_DICT) {
        if (!strcmp(method, "FLUSHBUFFERED")) result = flush(state, dict);
        else if (!strcmp(method, "SETRATEANCHORTIME")) result = set_rate(state, dict);
    }
    if (dict) plist_free(dict);
    return result;
}

int buffered_control_drop(buffered_control_t *s, uint32_t sequence) {
    if (!s || sequence > SEQ_MASK) return -1;
    int drop = 0;
    buffered_control_t next = *s;
    next.count = 0;
    for (size_t i = 0; i < s->count; ++i) {
        const buffered_flush_t *p = &s->pending[i];
        uint32_t remaining = (p->until_seq - sequence) & SEQ_MASK;
        uint32_t elapsed = (sequence - p->from_seq) & SEQ_MASK;
        if (remaining == HALF_RING || (!p->immediate && elapsed == HALF_RING)) return -1;
        if (!remaining || remaining > HALF_RING) continue;
        if (p->immediate || elapsed < HALF_RING) drop = 1;
        next.pending[next.count++] = *p;
    }
    if (drop) ++next.generation;
    *s = next;
    return drop;
}

int buffered_pcm_time(const buffered_anchor_t *a, uint64_t timeline_id,
                      uint32_t packet_time, unsigned rate, unsigned delay,
                      uint64_t *time_ns) {
    const uint64_t ns = 1000000000;
    if (!a || !time_ns || !a->valid || a->rate != 1 || a->timeline_id != timeline_id ||
        (rate != 44100 && rate != 48000) || a->seconds > UINT64_MAX / ns) return 0;
    /* High half of the Q64 fraction times 10^9, also on 32-bit ARM. */
    uint64_t carry = ((uint32_t)a->fraction * ns) >> 32;
    uint64_t fraction = ((a->fraction >> 32) * ns + carry) >> 32;
    uint64_t base = a->seconds * ns;
    if (UINT64_MAX - base < fraction) return 0;
    base += fraction;
    uint32_t diff = packet_time - a->rtp_time;
    if (diff == 0x80000000u) return 0;
    int64_t samples = (int64_t)diff - (diff > 0x80000000u ? INT64_C(4294967296) : 0);
    samples -= delay;
    uint64_t delta = (uint64_t)(samples < 0 ? -samples : samples) * ns / rate;
    if (samples < 0 ? delta > base : delta > UINT64_MAX - base) return 0;
    *time_ns = samples < 0 ? base - delta : base + delta;
    return 1;
}
