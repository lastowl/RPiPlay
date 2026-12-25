#include "realtime_music.h"
#include "buffered_alac.h"
#include "buffered_decode.h"
#include "raop_classic.h"
#include "live_audio.h"
#include "live_format.h"
#include "buffered_sink.h"
#include "audio_delay.h"
#include <time.h>
#ifdef RPIPLAY_OMX_AUDIO
#include "audio_backend.h"
#include "audio_profile.h"
#ifdef RPIPLAY_WEBOS
#include "mirror_test.h"
#endif
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Keep the 59-64 ms prefill independent of the overflow limit. A live
 * 44.1 kHz session lost 7,010 frames when the original 32-packet ring
 * filled. Reserve 20 more packets (7,040 frames) to absorb a burst of
 * that size. The ring holds at most 381-415 ms under backpressure.
 * After ~100 ms without input, let a short tail play and re-prime on
 * the next burst. An empty PCM queue alone doesn't mean underrun:
 * PulseAudio normally holds several packets of audio itself. */
enum { SPF = 352, BLOCK = 1024, PREFILL = 8*SPF, CAPACITY = 52*SPF, IDLE_TICKS = 50 };

/* Timed playback of classic RAOP. Times are CLOCK_MONOTONIC nanoseconds and
 * an error is positive when sound is late.
 *
 * PulseAudio on webOS reports its latency in jumps, so judge the median of a
 * second's samples. Correct up to JUMP by one frame per 1024, about 1 ms per
 * second. The report
 * also wanders by up to 120 ms for a second or so while the output is steady,
 * so skip or insert silence only for a larger error seen AGREE times alike. */
#define MS 1000000LL
enum { WINDOW = 100, CONFIRM = 3, STRIKES = 3, AGREE = 4 };
#define CLOCK_WAIT (1200*MS)    /* a sync arrives every second */
#define LONGEST_HOLD (4000*MS)  /* further ahead means a bad clock */
#define START_PAD (10*MS)       /* finish the wait with exact silence */
#define SAMPLE_EVERY (10*MS)
#define TOLERANCE (5*MS)
#define SETTLED (1*MS)
#define JUMP (50*MS)
#define JUMP_REST (10000*MS)

typedef struct {
    int stamped;                /* packets carry RTP times */
    int valid;                  /* rtp plays at due */
    uint32_t rtp;
    int64_t due;
    unsigned odd;               /* syncs in a row that disagree with it */
    uint32_t head;              /* RTP time of the first queued frame */
    size_t before;              /* frames queued ahead of a jump to jump_rtp */
    uint32_t jump_rtp;
    int locked;                 /* playing on schedule */
    int free_run;               /* play as it arrives until the next break */
    int64_t waiting;            /* since when for a clock */
    size_t pad;                 /* silent frames due before the queue */
    size_t skipped;             /* late frames dropped since the start */
    int64_t trim, next_sample, window_end, last_jump, error, latency, far_error;
    int64_t sample[WINDOW];
    int samples, sliding, far, strikes, good;
    int slew;                   /* frames to skip (+) or repeat (-) */
    size_t since_slew;
    unsigned long long late, padded, slewed, jumps;
} timing_t;

typedef struct {
    int codec;
    buffered_alac_t *decoder;   /* ALAC */
    buffered_decoder_t *aac;    /* AAC-LC */
    live_audio_t *live;         /* anything else a live stream may be */
    void *live_pcm;
    buffered_sink_t *sink;
    uint8_t *pcm;
    size_t frame_bytes;
    int wide;
    size_t capacity, head, count, peak;
    unsigned idle, rate, silent_frames;
    int omx;
#ifdef RPIPLAY_OMX_AUDIO
    int auto_recovery;
    uint64_t blocked_since;
#endif
    int playing, failed;
    unsigned long long packets, invalid, written, dropped, flushes;
    unsigned long long pressure_writes, pending_drops, full_drops;
    timing_t t;
} music_t;

static buffered_sink_t *open_pulse(music_t *m) {
    return m->wide ? buffered_sink_open_s32(m->rate) : buffered_sink_open(m->rate);
}

void *realtime_music_open(unsigned rate, unsigned spf) {
    return realtime_music_open_bits(rate, spf, 16);
}

void *realtime_music_open_bits(unsigned rate, unsigned spf, unsigned bits) {
    return realtime_music_open_codec(RAOP_MUSIC_ALAC, rate, spf, bits);
}

static int decoder_open(music_t *m, unsigned bits, unsigned spf) {
    if (m->codec >= RAOP_MUSIC_LIVE) {
        m->live = live_audio_new((unsigned)(m->codec - RAOP_MUSIC_LIVE), spf, m->rate);
        m->live_pcm = malloc(LIVE_AUDIO_FRAMES * m->frame_bytes);
        return m->live && m->live_pcm;
    }
    if (m->codec == RAOP_MUSIC_ALAC)
        m->decoder = buffered_alac_new(m->rate, 2, bits, spf);
    else if (m->codec == RAOP_MUSIC_AAC)
        m->aac = buffered_decoder_new(BUFFERED_AAC_LC, m->rate, 2);
    return m->codec == RAOP_MUSIC_PCM || m->decoder || m->aac;
}

static void decoder_free(music_t *m) {
    buffered_alac_free(m->decoder);
    buffered_decoder_free(m->aac);
    live_audio_free(m->live);
    free(m->live_pcm);
}

static int decode(music_t *m, const uint8_t *data, size_t size, void *out) {
    if (m->codec == RAOP_MUSIC_ALAC)
        return m->wide ? buffered_alac_decode_s32(m->decoder, data, size, out, SPF) :
                         buffered_alac_decode(m->decoder, data, size, out, SPF);
    if (m->codec == RAOP_MUSIC_AAC) {
        /* RFC 3640 puts a 16-bit header length and one 13+3 bit header before
         * the frame. No raw stereo AAC frame starts with these bytes. */
        if (size > 4 && data[0] == 0 && data[1] == 16 &&
            ((size_t)(data[2]*256 + data[3]) >> 3) == size - 4) {
            data += 4;
            size -= 4;
        }
        int n = buffered_decoder_decode(m->aac, data, size, out, BLOCK);
        if (n < 0) buffered_decoder_reset(m->aac);
        return n;
    }
    if (!data || size % 4 || size / 4 > BLOCK) return -1;
    int16_t *pcm = out;
    for (size_t i = 0; i < size / 2; i++)
        pcm[i] = (int16_t)(data[2*i]*256 + data[2*i + 1]);
    return (int)(size / 4);
}

void *realtime_music_open_codec(int codec, unsigned rate, unsigned spf, unsigned bits) {
    if (codec >= RAOP_MUSIC_LIVE) {
        const live_format_t *f = live_format((unsigned)(codec - RAOP_MUSIC_LIVE));
        if (!f || f->rate != rate) return NULL;
        rate = rate == 44100 ? 44100 : 48000;       /* what the outputs take */
        bits = bits > 16 ? 24 : 16;
    } else if ((rate != 44100 && rate != 48000) || (bits != 16 && bits != 24)) return NULL;
    else if (codec < RAOP_MUSIC_ALAC || codec > RAOP_MUSIC_AAC ||
        spf != (codec == RAOP_MUSIC_AAC ? BLOCK : SPF) ||
        (codec != RAOP_MUSIC_ALAC && bits != 16)) return NULL;
    music_t *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->wide = bits == 24;
    m->frame_bytes = 2 * (m->wide ? sizeof(int32_t) : sizeof(int16_t));
    m->pcm = malloc(CAPACITY * m->frame_bytes);
    if (!m->pcm) { free(m); return NULL; }
    m->capacity = CAPACITY;
    m->codec = codec;
    m->rate = rate;
    m->t.trim = (int64_t)audio_delay_trim_ns();
    int decoder = decoder_open(m, bits, spf);
#ifdef RPIPLAY_OMX_AUDIO
    const char *choice = webos_audio_backend();
    unsigned output_bits = webos_backend_bits(choice, m->wide);
#ifdef TEST_WORKER
    m->auto_recovery = webos_auto_recovery(choice, getenv("PROBE_AUTO_STALL") != NULL, 1);
#elif defined(RPIPLAY_WEBOS)
    m->auto_recovery = webos_auto_recovery(choice, webos_audio_prefers_omx(), geteuid() == 0);
#endif
#ifdef TEST_WORKER
    int prefer_omx = getenv("PROBE_AUTO_FIRST") != NULL;
#else
    int prefer_omx = m->auto_recovery;
#endif
    if (prefer_omx && !output_bits) output_bits = m->wide ? 24 : 16;
    if (decoder && output_bits) {
        m->sink = buffered_sink_open_omx(rate, m->wide, output_bits);
        m->omx = m->sink != NULL;
        if (!m->omx) m->auto_recovery = 0;
        fprintf(stderr, "[realtime] OpenMAX %s\n",
                m->omx ? (output_bits == 24 ? "selected (S24LE stereo)" : "selected (S16LE stereo)") : "unavailable, using PulseAudio");
    }
#endif
    if (decoder && !m->sink) m->sink = open_pulse(m);
    if (!m->sink) {
        fprintf(stderr, "[realtime] %s open failed\n", decoder ? "sink" : "decoder");
        decoder_free(m);
        free(m->pcm);
        free(m);
        return NULL;
    }
    return m;
}

/* Classic RAOP sends about two seconds ahead of the playout time, all at
 * once after RECORD or a resume. Hold it instead of evicting its start. */
void realtime_music_reserve(void *ctx, unsigned frames) {
    music_t *m = ctx;
    if (!m || m->failed || m->count || frames <= m->capacity || frames > 4*m->rate) return;
    size_t capacity = ((size_t)frames + SPF - 1) / SPF * SPF;
    uint8_t *pcm = realloc(m->pcm, capacity * m->frame_bytes);
    if (!pcm) return;
    m->pcm = pcm;
    m->capacity = capacity;
    m->head = 0;
}

/* Schedule the next frame afresh, as at the start of a stream. */
static void timing_break(timing_t *t) {
    t->locked = t->free_run = t->samples = t->sliding = t->far = t->slew = 0;
    t->waiting = t->next_sample = t->window_end = 0;
    t->pad = t->skipped = 0;
}

static void consume(music_t *m, size_t n) {
    timing_t *t = &m->t;
    m->head = (m->head + n) % m->capacity;
    m->count -= n;
    t->head += (uint32_t)n;
    if (!t->before) return;
    if (n < t->before) { t->before -= n; return; }
    t->head = t->jump_rtp + (uint32_t)(n - t->before);
    t->before = 0;
    timing_break(t);
    m->playing = 0;
}

/* Append PCM, or silence for NULL. The caller made room. */
static void store(music_t *m, const uint8_t *src, size_t frames) {
    size_t tail = (m->head + m->count) % m->capacity, stride = m->frame_bytes;
    size_t first = m->capacity - tail;
    if (first > frames) first = frames;
    if (src) {
        memcpy(m->pcm + tail*stride, src, first*stride);
        memcpy(m->pcm, src + first*stride, (frames-first)*stride);
    } else {
        memset(m->pcm + tail*stride, 0, first*stride);
        memset(m->pcm, 0, (frames-first)*stride);
    }
    m->count += frames;
    if (m->peak < m->count) m->peak = m->count;
}

/* HELD: nothing is due yet. Not a stalled sink. */
enum sink_result { PENDING, FULL, WROTE, FAILED, HELD };
static enum sink_result pump(music_t *m);

static int64_t monotonic(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return 0;
    return (int64_t)t.tv_sec*1000000000 + t.tv_nsec;
}

static int64_t frames_ns(const music_t *m, int64_t frames) {
    return frames * 1000000000 / m->rate;
}

/* The sender's clock says frame rtp is due then. */
void realtime_music_clock(void *ctx, uint32_t rtp, int64_t due_ns) {
    music_t *m = ctx;
    if (!m || m->failed) return;
    timing_t *t = &m->t;
    if (!t->valid) {
        t->valid = 1;
        t->rtp = rtp;
        t->due = due_ns;
        t->odd = 0;
        return;
    }
    int64_t expected = t->due + frames_ns(m, (int32_t)(rtp - t->rtp));
    int64_t change = due_ns - expected;
    if (change > JUMP || change < -JUMP) {
        /* A stepped wall clock looks the same as one bad reading. */
        if (++t->odd < CONFIRM) return;
        t->due = due_ns;
    } else t->due = expected + change/8;
    t->rtp = rtp;
    t->odd = 0;
}

static void packet(music_t *m, const uint8_t *data, size_t size, const uint32_t *rtp);

void realtime_music_packet(void *ctx, const uint8_t *data, size_t size) {
    if (ctx) packet(ctx, data, size, NULL);
}

void realtime_music_packet_at(void *ctx, const uint8_t *data, size_t size, uint32_t rtp) {
    if (ctx) packet(ctx, data, size, &rtp);
}

/* Keep the queue continuous in RTP time. */
static void stamp(music_t *m, uint32_t rtp, size_t frames) {
    timing_t *t = &m->t;
    t->stamped = 1;
    if (m->codec == RAOP_MUSIC_AAC) rtp -= buffered_decoder_delay(m->aac);
    if (!m->count) {
        t->head = rtp;
        t->before = 0;
        return;
    }
    uint32_t end = t->before ? t->jump_rtp + (uint32_t)(m->count - t->before) :
                               t->head + (uint32_t)m->count;
    int32_t gap = (int32_t)(rtp - end);
    if (!gap) return;
    if (gap > 0 && (unsigned)gap <= m->rate/2 && m->count + (size_t)gap + frames <= m->capacity) {
        store(m, NULL, (size_t)gap);        /* lost packets */
        return;
    }
    /* A seek without FLUSH, or a sender that does not count. Play what is
     * queued as it comes and schedule again from here. */
    t->before = m->count;
    t->jump_rtp = rtp;
}

static void packet(music_t *m, const uint8_t *data, size_t size, const uint32_t *rtp) {
    if (m->failed) return;
    ++m->packets;
    union { int16_t s16[2*BLOCK]; int32_t s32[2*SPF]; } block;
    const uint8_t *pcm = (const uint8_t *)&block;
    int n;
    if (m->live) {
        pcm = m->live_pcm;
        n = m->wide ? live_audio_decode_s32(m->live, data, size, m->live_pcm, LIVE_AUDIO_FRAMES) :
                      live_audio_decode(m->live, data, size, m->live_pcm, LIVE_AUDIO_FRAMES);
        if (!n) return;                             /* the resampler is filling */
    } else n = decode(m, data, size, &block);
    if (n <= 0 || (m->live ? (size_t)n > m->capacity/2 : n > (m->codec == RAOP_MUSIC_ALAC ? SPF : BLOCK))) {
        if (!m->invalid) fprintf(stderr, "[realtime] audio packet rejected\n");
        ++m->invalid;
        return;
    }
    m->idle = 0;
    size_t frames = (size_t)n;
    if (rtp) stamp(m, *rtp, frames);
    /* Sound sent further ahead than the queue holds cannot wait. */
    if (rtp && !m->playing && m->count + frames > m->capacity) m->t.free_run = 1;
    if (m->count + frames > m->capacity) {
        /* A resend can release up to 96 packets between ticks. Give
         * the sink a chance before evicting PCM. Allow a second write
         * across a ring boundary, but never spin on a stalled sink. */
        enum sink_result result = PENDING;
        for (int i = 0; i < 2 && m->count + frames > m->capacity; ++i) {
            result = pump(m);
            if (result == FAILED) return;
            if (result != WROTE) break;
            ++m->pressure_writes;
        }
        if (m->count + frames > m->capacity) {
            size_t old = m->count + frames - m->capacity;
            consume(m, old);
            m->dropped += old;
            if (result == PENDING) m->pending_drops += old;
            if (result == FULL) m->full_drops += old;
        }
    }
    store(m, pcm, frames);
}

static enum sink_result sink_failure(music_t *m, const char *operation) {
    /* The ring still owns unwritten PCM at its original precision. Never
     * replay accepted frames or repeat a failed OpenMAX attempt this session. */
    if (m->omx) {
        m->omx = 0;
#ifdef RPIPLAY_OMX_AUDIO
        m->auto_recovery = 0;
#endif
        buffered_sink_close(m->sink);
        m->sink = open_pulse(m);
        m->playing = 0;
        if (m->sink) {
            fprintf(stderr, "[realtime] OpenMAX %s failed, switching to PulseAudio\n", operation);
            return PENDING;
        }
    }
    m->failed = 1;
    fprintf(stderr, "[realtime] sink %s failed\n", operation);
    return FAILED;
}

static const uint8_t zeros[1024*2*sizeof(int32_t)] = {0};

static void give_up(music_t *m, const char *why) {
    if (m->t.strikes < STRIKES) fprintf(stderr, "[realtime] playing untimed: %s\n", why);
    m->t.free_run = 1;
}

static void skip(music_t *m, int64_t frames) {
    timing_t *t = &m->t;
    size_t n = frames > (int64_t)m->count ? m->count : (size_t)frames;
    if (t->before && n > t->before) n = t->before;
    consume(m, n);
    t->skipped += n;
    t->late += n;
}

static int by_value(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return x < y ? -1 : x > y;
}

/* Once a second, compare the median error and choose a correction. */
static void judge(music_t *m, int64_t now) {
    timing_t *t = &m->t;
    if (now < t->next_sample) return;
    t->next_sample = now + SAMPLE_EVERY;
    if (!t->window_end) t->window_end = now + 1000*MS;
    if (t->samples < WINDOW) t->sample[t->samples++] = t->error;
    if (now < t->window_end) return;
    qsort(t->sample, (size_t)t->samples, sizeof(*t->sample), by_value);
    int64_t error = t->sample[t->samples/2], size = error < 0 ? -error : error;
    int enough = t->samples >= WINDOW/4;
    t->samples = 0;
    t->window_end = 0;
    if (!enough) return;
    if (size <= JUMP) {
        t->far = 0;
        if (t->good < 30 && ++t->good == 30) t->strikes = 0;
        t->sliding = size > (t->sliding ? SETTLED : TOLERANCE);
        t->slew = t->sliding ? (int)(error * (int64_t)m->rate / 1000000000) : 0;
        return;
    }
    t->slew = t->good = t->sliding = 0;
    if (t->far && (error - t->far_error > JUMP || t->far_error - error > JUMP)) t->far = 0;
    t->far_error = error;
    if (++t->far < AGREE || (t->last_jump && now - t->last_jump < JUMP_REST)) return;
    t->far = 0;
    t->last_jump = now;
    if (++t->strikes >= STRIKES) {
        /* The clock or the reported latency makes no sense. */
        fprintf(stderr, "[realtime] playing untimed: still %lld ms off\n", (long long)(error/MS));
        t->free_run = 1;
        return;
    }
    fprintf(stderr, "[realtime] %lld ms %s, realigned\n", (long long)(size/MS), error > 0 ? "late" : "early");
    ++t->jumps;
    int64_t frames = size * m->rate / 1000000000;
    if (error < 0) t->pad = (size_t)(frames > m->rate ? m->rate : frames);
    else skip(m, frames);
}

/* Decide whether the first queued frame may go to the sink now. PENDING
 * leaves that to the untimed rules. */
static enum sink_result schedule(music_t *m, uint64_t latency) {
    timing_t *t = &m->t;
    if (!m->playing) t->locked = 0;
    /* Frames ahead of a jump no longer match the clock. */
    if (t->free_run || t->before || t->strikes >= STRIKES) return PENDING;
    int64_t now = monotonic();
    if (!t->valid) {
        if (m->playing) return PENDING;
        if (!t->waiting) t->waiting = now;
        if (now - t->waiting < CLOCK_WAIT) return HELD;
        give_up(m, "no usable clock from the sender");
        return PENDING;
    }
    if (t->pad) return WROTE;
    t->latency = (int64_t)latency;
    t->error = now + (int64_t)latency + t->trim -
               (t->due + frames_ns(m, (int32_t)(t->head - t->rtp)));
    if (t->locked) {
        judge(m, now);
        return t->free_run ? PENDING : m->count ? WROTE : HELD;
    }
    if (t->error < -LONGEST_HOLD || t->error > LONGEST_HOLD) {
        /* Probably the clock from before a seek. Wait for the next sync. */
        t->valid = 0;
        if (!t->waiting) t->waiting = now;
        return HELD;
    }
    if (t->error < -START_PAD) return HELD;
    int64_t frames = t->error * (int64_t)m->rate / 1000000000;
    if (frames < 0) t->pad = (size_t)-frames;
    else if (frames) {
        /* A sender with too little lead would never be heard. */
        if (t->skipped + (size_t)frames > m->rate) { give_up(m, "sound arrives too late"); return PENDING; }
        skip(m, frames);
        if (!m->count) return HELD;
    }
    if (!m->written)
        fprintf(stderr, "[realtime] timed start, output delay %lld ms + %lld ms measured\n",
                (long long)(latency/MS), (long long)(t->trim/MS));
    t->locked = 1;
    return WROTE;
}

static enum sink_result pump(music_t *m) {
    timing_t *t = &m->t;
    size_t capacity;
    uint64_t latency;
    int ready = buffered_sink_poll(m->sink, &capacity, &latency);
    if (ready < 0) return sink_failure(m, "poll");
    if (!m->count) {
        if (m->idle == IDLE_TICKS) {
            m->playing = 0;
            if (t->stamped) timing_break(t);
        }
        return PENDING;
    }
    if (!ready) return PENDING;
    enum sink_result due = t->stamped ? schedule(m, latency) : PENDING;
    if (due == HELD) return HELD;
    if (!capacity) return FULL;
    if (due == PENDING && !m->playing && m->count < PREFILL && m->idle < IDLE_TICKS) return PENDING;
    /* Each sink poll grants one contiguous write. */
    size_t n = m->capacity - m->head;
    if (n > m->count) n = m->count;
    if (n > capacity) n = capacity;
    if (n > 1024) n = 1024;
    if (t->before && n > t->before) n = t->before;
    const void *src = m->pcm + m->head*m->frame_bytes;
    if (t->pad) {
        n = t->pad < capacity ? t->pad : capacity;
        if (n > 1024) n = 1024;
        src = zeros;
    }
    int failed = m->wide ? buffered_sink_write_s32(m->sink, src, n) :
                           buffered_sink_write(m->sink, src, n);
    if (failed) return sink_failure(m, "write");
    /* Observe only successful writes. A short gap or a very quiet passage
     * must not count as an idle system output. Never discard silence. */
#ifdef RPIPLAY_OMX_AUDIO
    m->blocked_since = 0;
#endif
    if (t->pad) {
        t->pad -= n;
        t->padded += n;
        m->playing = 1;
        return WROTE;
    }
    if (memcmp(src,zeros,n*m->frame_bytes)) m->silent_frames = 0;
    else if (m->silent_frames < m->rate/2) m->silent_frames += (unsigned)n;
    /* Hide a clock difference by skipping or repeating single frames. */
    size_t used = n;
    t->since_slew += n;
    if (t->slew && t->since_slew >= 1024 && n > 1 && m->count > n && (!t->before || t->before > n)) {
        used = t->slew > 0 ? n + 1 : n - 1;
        t->slew += t->slew > 0 ? -1 : 1;
        t->since_slew = 0;
        ++t->slewed;
    }
    if (!m->written) fprintf(stderr, "[realtime] first PCM write %u frames\n", (unsigned)n);
    m->written += n;
    m->playing = 1;
    consume(m, used);           /* a jump in RTP time stops playing */
    if (!m->count && m->idle >= IDLE_TICKS) m->playing = 0;
    return WROTE;
}

#ifdef RPIPLAY_OMX_AUDIO
/* macOS can keep delivering silent packets while paused. Inspect the ring
 * only on timeout, so idle output cannot consume the one recovery attempt. */
static int queued_audio(const music_t *m) {
    size_t start = m->head;
    for (size_t left = m->count; left;) {
        size_t n = m->capacity - start;
        if (n > left) n = left;
        if (n > 1024) n = 1024;
        if (memcmp(m->pcm + start*m->frame_bytes, zeros, n*m->frame_bytes)) return 1;
        start = (start + n) % m->capacity;
        left -= n;
    }
    return 0;
}

static void check_output(music_t *m, enum sink_result result) {
    if (!m->auto_recovery) return;
    if ((result != FULL && result != PENDING) || m->idle >= IDLE_TICKS ||
        m->count < PREFILL) {
        m->blocked_since = 0;
        return;
    }
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return;
    uint64_t now = (uint64_t)t.tv_sec*1000 + t.tv_nsec/1000000;
    if (!m->blocked_since) m->blocked_since = now;
    if (now - m->blocked_since < (result == FULL ? 1500u : 3000u)) return;
    m->blocked_since = 0;
    m->playing = 0;
    if (!queued_audio(m)) return;

    /* Keep the ALAC decoder, metadata and unconsumed ring. Never replay a
     * successful write, and never alternate repeatedly between backends. */
    m->auto_recovery = 0;
    if (m->omx) { sink_failure(m, "output"); return; }
    buffered_sink_close(m->sink);
    m->sink = buffered_sink_open_omx(m->rate, m->wide, m->wide ? 24 : 16);
    if (m->sink) {
        m->omx = 1;
        fprintf(stderr,"[realtime] Auto switched from PulseAudio to OpenMAX\n");
    } else {
        fprintf(stderr,"[realtime] Auto OpenMAX unavailable, retrying PulseAudio\n");
        m->sink = open_pulse(m);
        if (!m->sink) sink_failure(m, "reopen");
    }
}
#endif

void realtime_music_tick(void *ctx) {
    music_t *m = ctx;
    if (!m || m->failed) return;
    if (m->idle < IDLE_TICKS) ++m->idle;
#ifdef RPIPLAY_OMX_AUDIO
    check_output(m, pump(m));
#else
    pump(m);
#endif
}

/* Late frames count too: the track moved past them. */
uint64_t realtime_music_written(void *ctx) {
    music_t *m = ctx;
    return m->written + m->t.late;
}

int realtime_music_silent(void *ctx) {
    music_t *m = ctx;
    return m->silent_frames >= m->rate/2;
}

int realtime_music_playing(void *ctx) {
    music_t *m = ctx;
    return m && m->playing && !m->failed;
}

void realtime_music_flush(void *ctx) {
    music_t *m = ctx;
    if (!m || m->failed) return;
    ++m->flushes;
    m->head = m->count = 0;
    m->playing = m->idle = 0;
    m->silent_frames = 0;
    /* RTP time stands still during a pause. The next sync sets it again. */
    timing_break(&m->t);
    m->t.valid = 0;
    m->t.before = 0;
#ifdef RPIPLAY_OMX_AUDIO
    m->blocked_since = 0;
#endif
    if (m->decoder) buffered_alac_reset(m->decoder);
    if (m->aac) buffered_decoder_reset(m->aac);
    if (m->live) live_audio_reset(m->live);
    if (buffered_sink_flush(m->sink)) sink_failure(m, "flush");
}

void realtime_music_close(void *ctx) {
    music_t *m = ctx;
    if (!m) return;
    if (m->sink) buffered_sink_close(m->sink);
    free(m->pcm);
    decoder_free(m);
    fprintf(stderr, "[realtime] packets=%llu invalid=%llu written=%llu dropped=%llu flushes=%llu\n",
            m->packets, m->invalid, m->written, m->dropped, m->flushes);
    fprintf(stderr, "[realtime] peak_queued_frames=%u capacity_frames=%u rate=%u\n",
            (unsigned)m->peak, (unsigned)m->capacity, m->rate);
    if (m->t.stamped)
        fprintf(stderr, "[realtime] timing error_us=%lld output_delay_ms=%lld late=%llu padded=%llu slewed=%llu realigned=%llu untimed=%d\n",
                (long long)(m->t.error/1000), (long long)((m->t.latency + m->t.trim)/MS), m->t.late,
                m->t.padded, m->t.slewed, m->t.jumps, m->t.free_run || m->t.strikes >= STRIKES);
    if (m->pressure_writes || m->dropped)
        fprintf(stderr, "[realtime] pressure_writes=%llu pending_drops=%llu full_drops=%llu partial_drops=%llu\n",
                m->pressure_writes, m->pending_drops, m->full_drops,
                m->dropped - m->pending_drops - m->full_drops);
    free(m);
}
