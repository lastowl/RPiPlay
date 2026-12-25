/*
 * Audio renderer for LG webOS TVs
 *
 * AirPlay mirroring audio (in practice AAC-ELD, 44.1 kHz stereo, 480-sample
 * frames, but any format of live_format.h) is decoded, re-encoded as AAC-LC/ADTS and handed to the video
 * renderer, which muxes it into the MPEG-TS stream the TV's Miracast
 * pipeline plays. The TV then owns audio output and A/V sync.
 *
 * mpegtsmux waits for data on every input, so a pacing thread emits one
 * AAC frame per 1024 samples of wall-clock time, filling with silence when
 * the phone sends nothing.
 */

#include "audio_renderer.h"
#include "webos_av.h"
#include "tv_volume.h"
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "live_audio.h"
#include "live_format.h"
#include "fdk-aac/libAACenc/include/aacenc_lib.h"

#define LC_FRAME_SAMPLES 1024
#define RING_FRAMES (WEBOS_AUDIO_RATE / 2)      /* 0.5 s of stereo frames */
#define PREBUFFER_FRAMES 2048                    /* ~46 ms before playing after a gap */
#define MAX_LATENCY_FRAMES (WEBOS_AUDIO_RATE / 4) /* drop oldest beyond ~250 ms */

typedef struct audio_renderer_webos_s {
    audio_renderer_t base;
    video_renderer_t *video_renderer;
    live_audio_t *decoder;
    unsigned format, spf;
    INT_PCM decoded[LIVE_AUDIO_FRAMES * WEBOS_AUDIO_CHANNELS];
    HANDLE_AACENCODER encoder;

    pthread_t thread;
    int running;
    pthread_mutex_t lock;

    /* Ring of interleaved stereo int16 frames */
    INT_PCM ring[RING_FRAMES * WEBOS_AUDIO_CHANNELS];
    int ring_read, ring_fill;
    int starved;
} audio_renderer_webos_t;

static const audio_renderer_funcs_t audio_renderer_webos_funcs;

static int open_decoder(audio_renderer_webos_t *r, unsigned format, unsigned spf) {
    live_audio_free(r->decoder);
    r->decoder = live_audio_new(format, spf, WEBOS_AUDIO_RATE);
    r->format = format;
    r->spf = spf;
    return r->decoder ? 0 : -1;
}

/* Called on the audio thread, like render_buffer. */
static void audio_renderer_webos_set_format(audio_renderer_t *renderer, unsigned format, unsigned spf) {
    audio_renderer_webos_t *r = (audio_renderer_webos_t *)renderer;
    if (!format || (format == r->format && spf == r->spf)) return;
    int ret = open_decoder(r, format, spf);
    const live_format_t *f = live_format(format);
    printf("[webos-audio] sound with the picture: format %u, %u Hz, %u channels%s\n", format,
           f ? f->rate : 0, f ? f->channels : 0, ret ? ", no decoder" : "");
    fflush(stdout);
}

static int open_encoder(audio_renderer_webos_t *r) {
    if (aacEncOpen(&r->encoder, 0, WEBOS_AUDIO_CHANNELS) != AACENC_OK) return -1;
    if (aacEncoder_SetParam(r->encoder, AACENC_AOT, AOT_AAC_LC) != AACENC_OK ||
        aacEncoder_SetParam(r->encoder, AACENC_SAMPLERATE, WEBOS_AUDIO_RATE) != AACENC_OK ||
        aacEncoder_SetParam(r->encoder, AACENC_CHANNELMODE, MODE_2) != AACENC_OK ||
        aacEncoder_SetParam(r->encoder, AACENC_BITRATE, WEBOS_AAC_BITRATE) != AACENC_OK ||
        aacEncoder_SetParam(r->encoder, AACENC_TRANSMUX, TT_MP4_ADTS) != AACENC_OK)
        return -2;
    if (aacEncEncode(r->encoder, NULL, NULL, NULL, NULL) != AACENC_OK) return -3;
    return 0;
}

/* Take one LC frame of PCM from the ring, zero-filling on underrun. */
static void take_frame(audio_renderer_webos_t *r, INT_PCM *out) {
    pthread_mutex_lock(&r->lock);
    int want = LC_FRAME_SAMPLES;
    if (r->starved && r->ring_fill >= PREBUFFER_FRAMES)
        r->starved = 0;
    int avail = r->starved ? 0 : (r->ring_fill < want ? r->ring_fill : want);
    for (int i = 0; i < avail; i++) {
        int idx = ((r->ring_read + i) % RING_FRAMES) * WEBOS_AUDIO_CHANNELS;
        for (int c = 0; c < WEBOS_AUDIO_CHANNELS; c++)
            out[i * WEBOS_AUDIO_CHANNELS + c] = r->ring[idx + c];
    }
    r->ring_read = (r->ring_read + avail) % RING_FRAMES;
    r->ring_fill -= avail;
    if (avail < want) {
        memset(out + avail * WEBOS_AUDIO_CHANNELS, 0,
               (want - avail) * WEBOS_AUDIO_CHANNELS * sizeof(INT_PCM));
        r->starved = 1;
    }
    pthread_mutex_unlock(&r->lock);
}

static void encode_and_push(audio_renderer_webos_t *r, INT_PCM *pcm) {
    UCHAR out[4096];
    void *in_ptr = pcm, *out_ptr = out;
    INT in_id = IN_AUDIO_DATA, out_id = OUT_BITSTREAM_DATA;
    INT in_size = LC_FRAME_SAMPLES * WEBOS_AUDIO_CHANNELS * sizeof(INT_PCM), out_size = sizeof(out);
    INT in_el = sizeof(INT_PCM), out_el = 1;
    AACENC_BufDesc in_buf = { 1, &in_ptr, &in_id, &in_size, &in_el };
    AACENC_BufDesc out_buf = { 1, &out_ptr, &out_id, &out_size, &out_el };
    AACENC_InArgs in_args = { LC_FRAME_SAMPLES * WEBOS_AUDIO_CHANNELS, 0 };
    AACENC_OutArgs out_args;
    memset(&out_args, 0, sizeof(out_args));

    if (aacEncEncode(r->encoder, &in_buf, &out_buf, &in_args, &out_args) != AACENC_OK)
        return;
    if (out_args.numOutBytes > 0)
        video_renderer_webos_push_audio(r->video_renderer, out, out_args.numOutBytes);
}

static void timespec_add_ns(struct timespec *t, long ns) {
    t->tv_nsec += ns;
    while (t->tv_nsec >= 1000000000L) {
        t->tv_nsec -= 1000000000L;
        t->tv_sec++;
    }
}

static void *pacing_thread(void *arg) {
    audio_renderer_webos_t *r = arg;
    INT_PCM pcm[LC_FRAME_SAMPLES * WEBOS_AUDIO_CHANNELS];
    struct timespec next;
    /* 1024 / 44100 s, with the remainder carried so the rate doesn't drift */
    const long long frame_ns_num = 1000000000LL * LC_FRAME_SAMPLES;
    long long carry = 0;

    clock_gettime(CLOCK_MONOTONIC, &next);
    while (r->running) {
        take_frame(r, pcm);
        encode_and_push(r, pcm);

        carry += frame_ns_num;
        long step = (long)(carry / WEBOS_AUDIO_RATE);
        carry -= (long long)step * WEBOS_AUDIO_RATE;
        timespec_add_ns(&next, step);
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
    }
    return NULL;
}

audio_renderer_t *audio_renderer_gstreamer_init(logger_t *logger, video_renderer_t *video_renderer, audio_renderer_config_t const *config) {
    if (!video_renderer || video_renderer->type != VIDEO_RENDERER_GSTREAMER) {
        printf("[webos-audio] needs the webOS video renderer to mux into\n");
        return NULL;
    }

    audio_renderer_webos_t *r = calloc(1, sizeof(audio_renderer_webos_t));
    if (!r) return NULL;
    r->base.logger = logger;
    r->base.funcs = &audio_renderer_webos_funcs;
    r->base.type = AUDIO_RENDERER_GSTREAMER;
    r->video_renderer = video_renderer;
    r->starved = 1;
    pthread_mutex_init(&r->lock, NULL);

    int ret;
    if ((ret = open_decoder(r, LIVE_MIRROR, 480)) != 0) {
        printf("[webos-audio] AAC-ELD decoder init failed (%d)\n", ret);
        free(r);
        return NULL;
    }
    if ((ret = open_encoder(r)) != 0) {
        printf("[webos-audio] AAC-LC encoder init failed (%d)\n", ret);
        live_audio_free(r->decoder);
        free(r);
        return NULL;
    }
    printf("[webos-audio] init complete (AAC-ELD -> AAC-LC %d Hz, muxed with video)\n", WEBOS_AUDIO_RATE);
    fflush(stdout);
    return &r->base;
}

static void audio_renderer_webos_start(audio_renderer_t *renderer) {
    audio_renderer_webos_t *r = (audio_renderer_webos_t *)renderer;
    r->running = 1;
    if (pthread_create(&r->thread, NULL, pacing_thread, r) != 0) {
        printf("[webos-audio] failed to start pacing thread\n");
        r->running = 0;
    }
}

static void audio_renderer_webos_render_buffer(audio_renderer_t *renderer, raop_ntp_t *ntp, unsigned char *data, int data_len, uint64_t pts) {
    audio_renderer_webos_t *r = (audio_renderer_webos_t *)renderer;
    if (data_len == 0) return;

    int frames = live_audio_decode(r->decoder, data, data_len, r->decoded, LIVE_AUDIO_FRAMES);
    if (frames <= 0) return;
    const INT_PCM *pcm = r->decoded;

    pthread_mutex_lock(&r->lock);
    for (int i = 0; i < frames; i++) {
        if (r->ring_fill == RING_FRAMES) {
            /* Full: drop the oldest frame */
            r->ring_read = (r->ring_read + 1) % RING_FRAMES;
            r->ring_fill--;
        }
        int idx = ((r->ring_read + r->ring_fill) % RING_FRAMES) * WEBOS_AUDIO_CHANNELS;
        for (int c = 0; c < WEBOS_AUDIO_CHANNELS; c++)
            r->ring[idx + c] = pcm[i * WEBOS_AUDIO_CHANNELS + c];
        r->ring_fill++;
    }
    /* Keep latency bounded if the sender's clock runs fast */
    if (r->ring_fill > MAX_LATENCY_FRAMES) {
        int drop = r->ring_fill - PREBUFFER_FRAMES;
        r->ring_read = (r->ring_read + drop) % RING_FRAMES;
        r->ring_fill -= drop;
    }
    pthread_mutex_unlock(&r->lock);
}

/*
 * The iPhone's volume slider (16 steps of 30/16 dB above mute) drives the
 * TV's master volume (0-100) along tv_volume_curve: fine steps at the bottom
 * and coarse ones at the top, so low volumes stay adjustable and full volume
 * is reachable. Each step moves from the TV's current volume, so the TV
 * remote keeps working alongside. At connect iOS asks for the current volume
 * (get_volume); the answer puts the slider at the TV's place on the curve.
 */
/* The RTSP thread and the TV volume watcher both use this state. */
static pthread_mutex_t volume_lock = PTHREAD_MUTEX_INITIALIZER;
static tv_volume_t volume_state;

static long long volume_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

void audio_renderer_webos_session_end(void) {
    pthread_mutex_lock(&volume_lock);
    memset(&volume_state, 0, sizeof(volume_state));
    pthread_mutex_unlock(&volume_lock);
}

int webos_volume_changed(int volume, int muted, float *db) {
    pthread_mutex_lock(&volume_lock);
    int report = tv_volume_event(&volume_state, volume, muted, volume_now(), db);
    pthread_mutex_unlock(&volume_lock);
    return report;
}

/* One bus call (webos_bus.c); returns the first line of the reply in out. */
static int luna_call(const char *uri, const char *payload, char *out, int out_len) {
    return webos_bus_call(uri, payload, out, out_len, 3000);
}

static int tv_get_volume(void) {
    char reply[256];
    const char *v;
    if (!luna_call("luna://com.webos.audio/getVolume", "{}", reply, sizeof(reply)) ||
        !(v = strstr(reply, "\"volume\":")))
        return -1;
    return atoi(v + 9);
}

static void tv_set_muted(int muted) {
    char reply[256];
    luna_call("luna://com.webos.audio/setMuted", muted ? "{\"muted\":true}" : "{\"muted\":false}",
              reply, sizeof(reply));
    printf("[webos-audio] TV %s\n", muted ? "muted" : "unmuted");
    fflush(stdout);
}

static float audio_renderer_webos_get_volume(audio_renderer_t *renderer) {
    (void)renderer;
    int tv = tv_get_volume();
    pthread_mutex_lock(&volume_lock);
    int position = tv < 0 ? IOS_VOLUME_STEPS / 2 : curve_position(tv);
    volume_state.ref = IOS_MIN_DB + position * IOS_VOLUME_STEP_DB;
    volume_state.ref_set = 1;
    volume_state.muted = 0;
    if (tv > 0) tv_volume_agree(&volume_state, tv, 0);    /* the sender now knows */
    float db = volume_state.ref;
    pthread_mutex_unlock(&volume_lock);
    printf("[webos-audio] TV volume %d: reporting %.2f dB to iOS\n", tv, db);
    fflush(stdout);
    return db;
}

/* AirPlay volume: 0 dB (max) down to -30 dB, -144 for mute */
static void set_volume_locked(float volume) {
    if (tv_volume_echo(&volume_state, volume, volume_now())) return;
    if (volume <= IOS_MUTE_DB + 1.0f) {
        if (tv_volume_mute(&volume_state)) tv_set_muted(1);
        return;
    }
    if (volume_state.muted) {
        tv_set_muted(0);        /* then step from the volume before muting */
        volume_state.muted = 0;
        volume_state.agreed_muted = 0;
    }
    if (!volume_state.ref_set) {
        volume_state.ref = volume;
        volume_state.ref_set = 1;
        printf("[webos-audio] iOS volume %.1f dB (not queried at connect), TV volume left as is\n", volume);
        fflush(stdout);
        return;
    }
    int steps = (int)roundf((volume - volume_state.ref) / IOS_VOLUME_STEP_DB);
    if (steps == 0) return;
    volume_state.ref += steps * IOS_VOLUME_STEP_DB;
    int current = tv_get_volume();
    if (current < 0) return;
    int from = curve_position(current);
    int position = from + steps;
    /* Step down no further than 1 and leave silence to mute, so pushing the
       slider to either end lines it up with the TV again */
    if (position < 1) position = from < 1 ? from : 1;
    if (position > IOS_VOLUME_STEPS) position = IOS_VOLUME_STEPS;
    int target = tv_volume_curve[position];
    char payload[64], reply[256];
    snprintf(payload, sizeof(payload), "{\"volume\":%d}", target);
    luna_call("luna://com.webos.audio/setVolume", payload, reply, sizeof(reply));
    tv_volume_agree(&volume_state, target, 0);
    printf("[webos-audio] iOS volume %.1f dB: TV volume %d -> %d\n", volume, current, target);
    fflush(stdout);
}

static void audio_renderer_webos_set_volume(audio_renderer_t *renderer, float volume) {
    (void)renderer;
    pthread_mutex_lock(&volume_lock);
    if (volume_state.agreed) fprintf(stderr, "[volume] sender asks for %.1f dB\n", volume);
    set_volume_locked(volume);
    volume_state.set_at = volume_now();
    pthread_mutex_unlock(&volume_lock);
}

static void audio_renderer_webos_flush(audio_renderer_t *renderer) {
    audio_renderer_webos_t *r = (audio_renderer_webos_t *)renderer;
    pthread_mutex_lock(&r->lock);
    r->ring_read = 0;
    r->ring_fill = 0;
    r->starved = 1;
    pthread_mutex_unlock(&r->lock);
}

static void audio_renderer_webos_destroy(audio_renderer_t *renderer) {
    audio_renderer_webos_t *r = (audio_renderer_webos_t *)renderer;
    if (r->running) {
        r->running = 0;
        pthread_join(r->thread, NULL);
    }
    aacEncClose(&r->encoder);
    live_audio_free(r->decoder);
    pthread_mutex_destroy(&r->lock);
    free(r);
}

static const audio_renderer_funcs_t audio_renderer_webos_funcs = {
    .start = audio_renderer_webos_start,
    .render_buffer = audio_renderer_webos_render_buffer,
    .set_format = audio_renderer_webos_set_format,
    .set_volume = audio_renderer_webos_set_volume,
    .get_volume = audio_renderer_webos_get_volume,
    .flush = audio_renderer_webos_flush,
    .destroy = audio_renderer_webos_destroy,
};
