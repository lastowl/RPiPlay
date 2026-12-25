#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <plist/plist.h>
#include "buffered_control.h"

static const char *flush = "FLUSHBUFFERED", *rate = "SETRATEANCHORTIME";

static void submit(buffered_control_t *s, const char *method, plist_t dict,
                   enum buffered_control_result want) {
    char *wire = NULL;
    uint32_t size = 0;
    plist_to_bin(dict, &wire, &size);
    assert(wire && size);
    unsigned char before[sizeof(*s)];
    memcpy(before, s, sizeof(*s));
    assert(buffered_control_apply(s, method, wire, size) == want);
    if (want != BUFFERED_CONTROL_OK) assert(!memcmp(before, s, sizeof(*s)));
    free(wire);
    plist_free(dict);
}

static plist_t immediate(uint64_t until) {
    plist_t d = plist_new_dict();
    plist_dict_set_item(d, "flushUntilSeq", plist_new_uint(until));
    plist_dict_set_item(d, "flushUntilTS", plist_new_uint(1024));
    return d;
}

static plist_t deferred(uint64_t from, uint64_t until) {
    plist_t d = immediate(until);
    plist_dict_set_item(d, "flushFromSeq", plist_new_uint(from));
    plist_dict_set_item(d, "flushFromTS", plist_new_uint(0xffffff00));
    return d;
}

static plist_t speed(plist_t value) {
    plist_t d = plist_new_dict();
    plist_dict_set_item(d, "rate", value);
    return d;
}

static void times(void) {
    buffered_anchor_t a = { .valid=1, .rate=1, .rtp_time=0xffffff00,
        .timeline_id=42, .seconds=10, .fraction=UINT64_C(1)<<63 };
    uint64_t t = 1;
    assert(buffered_pcm_time(&a,42,a.rtp_time+44100u,44100,0,&t) && t == 11500000000ULL);
    assert(buffered_pcm_time(&a,42,a.rtp_time+1744u,48000,1744,&t) && t == 10500000000ULL);
    assert(buffered_pcm_time(&a,42,a.rtp_time,44100,1685,&t) && t == 10500000000ULL-1685000000000ULL/44100);
    a.rtp_time=0;
    assert(buffered_pcm_time(&a,42,0u-24000u,48000,0,&t) && t == 10000000000ULL);
    assert(!buffered_pcm_time(&a,42,0x80000000,48000,0,&t));
    assert(!buffered_pcm_time(&a,43,0,48000,0,&t));
    assert(!buffered_pcm_time(&a,42,0,0,0,&t));
    a.rate=0;
    assert(!buffered_pcm_time(&a,42,0,48000,0,&t));
    a.rate=1;
    a.seconds=0;
    a.fraction=0;
    assert(!buffered_pcm_time(&a,42,0,48000,1,&t));
    a.fraction=UINT64_MAX;
    assert(buffered_pcm_time(&a,42,0,48000,0,&t) && t==999999999);
    a.seconds=UINT64_MAX;
    assert(!buffered_pcm_time(&a,42,0,48000,0,&t));
    a.seconds=UINT64_MAX/1000000000u;
    a.fraction=0;
    assert(!buffered_pcm_time(&a,42,48000,48000,0,&t));
}

int main(void) {
    times();
    buffered_control_t s = {0};
    assert(!s.anchor.valid && !s.anchor.rate);
    plist_t d = speed(plist_new_real(1.0));
    plist_dict_set_item(d, "networkTimeTimelineID", plist_new_uint(UINT64_MAX));
    plist_dict_set_item(d, "networkTimeSecs", plist_new_uint(1234));
    plist_dict_set_item(d, "networkTimeFrac", plist_new_uint(UINT64_C(0x8000000000000001)));
    plist_dict_set_item(d, "rtpTime", plist_new_uint(UINT32_MAX));
    submit(&s, rate, d, BUFFERED_CONTROL_OK);
    assert(s.anchor.valid && s.anchor.rate && s.anchor.seconds == 1234);
    assert(s.anchor.fraction == UINT64_C(0x8000000000000001));
    assert(s.anchor.timeline_id == UINT64_MAX && s.anchor.rtp_time == UINT32_MAX);
    submit(&s, rate, speed(plist_new_uint(0)), BUFFERED_CONTROL_OK);
    assert(!s.anchor.rate && s.anchor.valid);
    submit(&s, rate, speed(plist_new_uint(1)), BUFFERED_CONTROL_OK);
    submit(&s, rate, speed(plist_new_real(0.5)), BUFFERED_CONTROL_INVALID);
    submit(&s, rate, speed(plist_new_uint(2)), BUFFERED_CONTROL_INVALID);
    submit(&s, rate, speed(plist_new_bool(1)), BUFFERED_CONTROL_INVALID);
    d = speed(plist_new_real(0.0));
    plist_dict_set_item(d, "networkTimeSecs", plist_new_uint(123));
    submit(&s, rate, d, BUFFERED_CONTROL_INVALID);

    submit(&s, flush, deferred(0xfffffe, 1), BUFFERED_CONTROL_OK);
    submit(&s, flush, deferred(0xfffffe, 1), BUFFERED_CONTROL_OK);
    assert(s.count == 1 && s.pending[0].from_ts == 0xffffff00 && s.pending[0].until_ts == 1024);
    assert(!buffered_control_drop(&s, 0xfffffd));
    assert(buffered_control_drop(&s, 0xfffffe) == 1);
    assert(buffered_control_drop(&s, 0xffffff) == 1);
    assert(buffered_control_drop(&s, 0) == 1);
    assert(!buffered_control_drop(&s, 1));
    assert(!s.count && s.anchor.rate && s.anchor.valid);

    submit(&s, flush, deferred(0x7fffff, 0x800002), BUFFERED_CONTROL_OK);
    submit(&s, flush, deferred(0x800001, 0x800004), BUFFERED_CONTROL_OK);
    assert(buffered_control_drop(&s, 0x800000) == 1);
    assert(buffered_control_drop(&s, 0x800003) == 1 && s.count == 1);
    assert(!buffered_control_drop(&s, 0x800005) && !s.count);
    submit(&s, flush, deferred(9, 9), BUFFERED_CONTROL_OK);
    assert(!s.count);
    for (unsigned i=0; i<BUFFERED_FLUSH_LIMIT; ++i)
        submit(&s, flush, deferred(2*i, 2*i+1), BUFFERED_CONTROL_OK);
    submit(&s, flush, deferred(120, 130), BUFFERED_CONTROL_FULL);
    submit(&s, flush, immediate(0), BUFFERED_CONTROL_OK);
    assert(s.count == 1 && s.pending[0].immediate && !s.anchor.rate && !s.anchor.valid);
    assert(buffered_control_drop(&s, 0x800000) == -1 && s.count == 1);
    assert(buffered_control_drop(&s, 0x1000000) == -1 && s.count == 1);
    assert(buffered_control_drop(&s, 0xffffff) == 1);
    assert(!buffered_control_drop(&s, 0) && !s.count);

    submit(&s, flush, immediate(12), BUFFERED_CONTROL_OK);
    submit(&s, flush, immediate(0x1000000), BUFFERED_CONTROL_INVALID);
    submit(&s, flush, deferred(10, 9), BUFFERED_CONTROL_INVALID);
    submit(&s, flush, deferred(0, 0x800000), BUFFERED_CONTROL_INVALID);
    submit(&s, flush, plist_new_array(), BUFFERED_CONTROL_INVALID);
    submit(&s, "FLUSH", immediate(8), BUFFERED_CONTROL_INVALID);
    d = immediate(5);
    plist_dict_set_item(d,"flushFromTS",plist_new_uint(0));
    submit(&s, flush, d, BUFFERED_CONTROL_INVALID);
    d = immediate(5);
    plist_dict_set_item(d,"flushUntilTS",plist_new_uint(UINT64_C(1)<<32));
    submit(&s, flush, d, BUFFERED_CONTROL_INVALID);
    assert(buffered_control_apply(&s, rate, NULL, 0) == BUFFERED_CONTROL_INVALID);
    assert(buffered_control_apply(&s, rate, "bplist00", 8) == BUFFERED_CONTROL_INVALID);
    assert(s.count == 1 && s.pending[0].until_seq == 12);
    puts("PASS binary plist anchors, immediate and deferred flushes, 24-bit wrap and invalid controls");
}
