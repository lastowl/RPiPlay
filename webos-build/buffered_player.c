#include "buffered_player.h"
#include "buffered_decode.h"
#include "live_audio.h"
#include "live_format.h"
#ifdef RPIPLAY_WITH_ALAC
#include "buffered_alac.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

/* A stream where this many packets in a row fail to decode has failed. */
enum { MAX_FRAMES = 4096, MAX_UNDECODABLE = 64 };
struct buffered_player {
    buffered_session_t *session;
    buffered_output_t *output;
    buffered_decoder_t *aac;
    live_audio_t *live;     /* formats beyond stereo AAC-LC and ALAC */
#ifdef RPIPLAY_WITH_ALAC
    buffered_alac_t *alac;
#endif
    uint64_t generation;
    unsigned rate, format;
    unsigned undecodable;           /* packets in a row */
    int wide, wide_packets;         /* 32-bit samples out, and from this decoder */
    float db;
    double gain, target;
    unsigned ramp;
    int started;
    union {
        int16_t s16[MAX_FRAMES * 2];
        int32_t s32[MAX_FRAMES * 2];
    } pcm;
};

static void close_decoder(buffered_player_t *p);

void buffered_player_free(buffered_player_t *p) {
    if (!p) return;
    close_decoder(p);
    buffered_output_free(p->output);
    free(p);
}

static void close_decoder(buffered_player_t *p) {
    buffered_decoder_free(p->aac);
    live_audio_free(p->live);
    p->aac = NULL;
    p->live = NULL;
#ifdef RPIPLAY_WITH_ALAC
    buffered_alac_free(p->alac);
    p->alac = NULL;
#endif
}

/* Decode this format from here on. Output stays 32-bit once it has been: 16-bit
 * packets then go out in the top half. Returns 0 if it cannot be played. */
static int open_format(buffered_player_t *p, uint64_t format, unsigned spf) {
    const live_format_t *f = live_format_of_mask(format);
    if (!f || !(format & buffered_format_mask())) return 0;
    close_decoder(p);
    p->wide_packets = f->bits > 16;
    if (f->codec == LIVE_AAC && f->channels == 2) {
        if (spf && spf != 1024) return 0;
        p->aac = buffered_decoder_new(BUFFERED_AAC_LC, f->rate, 2);
        if (!p->aac) return 0;
    }
#ifdef RPIPLAY_WITH_ALAC
    else if (f->codec == LIVE_ALAC && spf) {
        p->alac = buffered_alac_new(f->rate, 2, f->bits, spf);
        if (!p->alac) return 0;
    }
#endif
    else {
        p->live = live_audio_new(f->number, spf, f->rate);
        if (!p->live) return 0;
    }
    p->format = f->number;
    int wide = p->wide || p->wide_packets;
    if (p->output && f->rate == p->rate && wide == p->wide) return 1;
    buffered_output_free(p->output);
    p->rate = f->rate;
    p->wide = wide;
    p->output = wide ? buffered_output_new_s32(p->rate, MAX_FRAMES)
                     : buffered_output_new(p->rate, MAX_FRAMES);
    return p->output != NULL;
}

buffered_player_t *buffered_player_new(buffered_session_t *s) {
    if (!s) return NULL;
    buffered_player_t *p = calloc(1,sizeof(*p));
    if (!p) return NULL;
    p->session = s;
    if (open_format(p, buffered_session_format(s), buffered_session_spf(s))) return p;
    buffered_player_free(p);
    return NULL;
}

unsigned buffered_player_rate(buffered_player_t *p) { return p->rate; }

int buffered_player_s32(const buffered_player_t *p) { return p->wide; }

/* 1 decoded, 0 undecodable, -1 output failure. */
static int decode(buffered_player_t *p, const buffered_frame_t *f) {
    int frames;
    unsigned delay = 0;
    if (p->live) {
        frames = p->wide_packets ? live_audio_decode_s32(p->live, f->payload, f->size, p->pcm.s32, MAX_FRAMES)
                         : live_audio_decode(p->live, f->payload, f->size, p->pcm.s16, MAX_FRAMES);
        delay = live_audio_delay(p->live);
    } else
#ifdef RPIPLAY_WITH_ALAC
    if (p->alac && p->wide_packets)
        frames = buffered_alac_decode_s32(p->alac, f->payload, f->size, p->pcm.s32, MAX_FRAMES);
    else if (p->alac)
        frames = buffered_alac_decode(p->alac, f->payload, f->size, p->pcm.s16, MAX_FRAMES);
    else
#endif
    {
        frames = buffered_decoder_decode(p->aac, f->payload, f->size, p->pcm.s16, MAX_FRAMES);
        delay = buffered_decoder_delay(p->aac);
    }
    if (frames <= 0) return 0;
    if (p->wide && !p->wide_packets)
        for (int i = 2*frames; i-- > 0;) p->pcm.s32[i] = p->pcm.s16[i] * 65536;
    return buffered_output_push(p->output, f->timestamp, delay, &p->pcm, frames) == 1 ? 1 : -1;
}

/* Apply the sender's level only to this receiver's decoded stream.
 * Initial levels and mute are immediate. Smooth other changes over 5 ms.
 * Both channels use the same gain. The unity path preserves every bit. */
static void apply_volume(buffered_player_t *p, void *dst, size_t frames) {
    float db = buffered_session_volume(p->session);
    if (!p->started || p->db != db) {
        p->db = db;
        p->target = db == -144.0f ? 0.0 : pow(10.0, db / 20.0);
        p->ramp = p->started && p->target ? p->rate / 200 : 0;
        if (!p->ramp) p->gain = p->target;
        p->started = 1;
    }
    if (!p->ramp && p->gain == 1.0) return;
    for (size_t i = 0; i < frames; i++) {
        if (p->ramp) {
            p->gain += (p->target - p->gain) / p->ramp;
            if (!--p->ramp) p->gain = p->target;
        }
        for (size_t j = i*2; j < i*2+2; j++) {
            if (p->wide) {
                int32_t *pcm = dst;
                pcm[j] = (int32_t)(pcm[j] * p->gain);
            } else {
                int16_t *pcm = dst;
                pcm[j] = (int16_t)(pcm[j] * p->gain);
            }
        }
    }
}

buffered_playout_t buffered_player_read(buffered_player_t *p,
    const buffered_anchor_t *expected, uint64_t expected_generation, uint64_t now_ns,
    void *dst, size_t capacity_frames) {
    const buffered_playout_t error = {.status=BUFFERED_OUTPUT_ERROR};
    if (!p || !expected || !dst || !capacity_frames) return error;
    const buffered_frame_t *f;
    buffered_anchor_t anchor;
    /* Keep the compressed head through partial reads so deferred flushes
     * also cover already decoded samples. Recheck controls after decoding. */
    for (;;) {
        uint64_t generation;
        int ready = buffered_session_peek(p->session, &f, &anchor, &generation);
        if (ready < 0) return error;
        /* A command can arrive between the worker clock lookup and
         * either peek. Never trim new audio against the old deadline. */
        if (generation != expected_generation || anchor.valid != expected->valid ||
            anchor.rate != expected->rate || anchor.timeline_id != expected->timeline_id ||
            anchor.seconds != expected->seconds || anchor.fraction != expected->fraction ||
            anchor.rtp_time != expected->rtp_time)
            return (buffered_playout_t){.status=BUFFERED_OUTPUT_UNSYNCED};
        if (generation != p->generation) {
            p->generation = generation;
            p->undecodable = 0;
            buffered_output_flush(p->output);
            if (p->aac && buffered_decoder_reset(p->aac)) return error;
            if (p->live) live_audio_reset(p->live);
#ifdef RPIPLAY_WITH_ALAC
            if (p->alac) buffered_alac_reset(p->alac);
#endif
        }
        if (!anchor.valid) return (buffered_playout_t){.status=BUFFERED_OUTPUT_UNSYNCED};
        if (!anchor.rate) return (buffered_playout_t){.status=BUFFERED_OUTPUT_PAUSED};
        if (!ready) return (buffered_playout_t){.status=BUFFERED_OUTPUT_EMPTY};
        if (buffered_output_pending(p->output)) break;
        /* The Mac names each packet's format in the top byte of its SSRC, as
         * the audioFormat bit number. Music can change it with no new SETUP. */
        unsigned format = f->ssrc & 0xffffff ? 0 : f->ssrc >> 24;
        const live_format_t *to = format && format != p->format ? live_format(format) : NULL;
        if (to && (buffered_format_mask() & 1ULL << format)) {
            unsigned rate = p->rate;
            int wide = p->wide;
            fprintf(stderr,"[buffered] packets change from format %u to %u\n",p->format,format);
            if (!open_format(p, 1ULL << format, to->spf)) return error;
            p->undecodable = 0;
            /* The caller has to reopen its output first. */
            if (rate != p->rate || wide != p->wide)
                return (buffered_playout_t){.status=BUFFERED_OUTPUT_UNSYNCED};
        }
        int decoded = decode(p,f);
        if (decoded < 0) return error;
        if (decoded) {
            p->undecodable = 0;
            continue;
        }
        /* Leave a gap for a damaged packet rather than end the music. */
        if (!p->undecodable++)
            fprintf(stderr,"[buffered] skipping undecodable packet bytes=%zu\n",f->size);
        if (p->undecodable >= MAX_UNDECODABLE) return error;
        buffered_session_pop(p->session);
    }
    buffered_playout_t result = buffered_output_pull(p->output, &anchor, anchor.timeline_id,
                                                     now_ns, 0, dst, capacity_frames);
    if (result.status == BUFFERED_OUTPUT_READY) apply_volume(p,dst,result.frames);
    if (!buffered_output_pending(p->output)) buffered_session_pop(p->session);
    return result;
}
