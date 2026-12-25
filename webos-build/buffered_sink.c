#include "buffered_sink.h"
#include <dlfcn.h>
#include <stdlib.h>
#ifdef RPIPLAY_OMX_AUDIO
#include <stdio.h>
#include "omx_audio.h"
#endif
#ifdef TEST_WORKER
#include <stdio.h>
#include <string.h>
#endif

/* webOS provides libpulse.so.0 at runtime but not its SDK headers.
 * Public ABI from pulse/{def,sample,mainloop,context,stream,operation}.h. */
#ifndef BUFFERED_PULSE_LIBRARY
#define BUFFERED_PULSE_LIBRARY "libpulse.so.0"
#endif
typedef struct pa_mainloop pa_mainloop;
typedef struct pa_mainloop_api pa_mainloop_api;
typedef struct pa_context pa_context;
typedef struct pa_stream pa_stream;
typedef struct pa_operation pa_operation;
typedef struct pa_spawn_api pa_spawn_api;
typedef struct pa_channel_map pa_channel_map;
typedef struct pa_cvolume pa_cvolume;
typedef struct { int format; uint32_t rate; uint8_t channels; } pa_sample_spec;
typedef struct { uint32_t maxlength, tlength, prebuf, minreq, fragsize; } pa_buffer_attr;
typedef void (*stream_cb)(pa_stream *, int, void *);
enum {
    CONTEXT_NOAUTOSPAWN = 1, CONTEXT_READY = 4, STREAM_READY = 2,
    INTERPOLATE_TIMING = 2, AUTO_TIMING_UPDATE = 8, ADJUST_LATENCY = 0x2000,
    SAMPLE_S16LE = 3, SAMPLE_S16BE = 4, SAMPLE_S32LE = 7, SAMPLE_S32BE = 8
};

#define PULSE_API(X) \
    X(pa_mainloop *, mainloop_new, (void)) \
    X(pa_mainloop_api *, mainloop_get_api, (pa_mainloop *)) \
    X(int, mainloop_iterate, (pa_mainloop *, int, int *)) \
    X(void, mainloop_free, (pa_mainloop *)) \
    X(pa_context *, context_new, (pa_mainloop_api *, const char *)) \
    X(int, context_connect, (pa_context *, const char *, int, const pa_spawn_api *)) \
    X(int, context_get_state, (const pa_context *)) \
    X(void, context_disconnect, (pa_context *)) \
    X(void, context_unref, (pa_context *)) \
    X(pa_stream *, stream_new, (pa_context *, const char *, const pa_sample_spec *, const pa_channel_map *)) \
    X(int, stream_connect_playback, (pa_stream *, const char *, const pa_buffer_attr *, int, const pa_cvolume *, pa_stream *)) \
    X(int, stream_get_state, (const pa_stream *)) \
    X(size_t, stream_writable_size, (const pa_stream *)) \
    X(int, stream_get_latency, (pa_stream *, uint64_t *, int *)) \
    X(int, stream_write, (pa_stream *, const void *, size_t, void (*)(void *), int64_t, int)) \
    X(pa_operation *, stream_flush, (pa_stream *, stream_cb, void *)) \
    X(pa_operation *, stream_update_timing_info, (pa_stream *, stream_cb, void *)) \
    X(int, stream_disconnect, (pa_stream *)) \
    X(void, stream_unref, (pa_stream *)) \
    X(void, operation_cancel, (pa_operation *)) \
    X(void, operation_unref, (pa_operation *))

struct buffered_sink {
#ifdef RPIPLAY_OMX_AUDIO
    omx_audio_t *omx;
#endif
    void *library;
#define DECLARE(type, name, args) type (*name) args;
    PULSE_API(DECLARE)
#undef DECLARE
    pa_mainloop *loop;
    pa_context *context;
    pa_stream *stream;
    pa_operation *pending;
    enum { IDLE, FLUSHING, REFRESH, TIMING, FAILED } state;
    unsigned rate, frame_bytes;
    size_t capacity;
    int timing_requested;
#ifdef TEST_WORKER
    size_t raw_writable;
    int latency_missing, watch_underruns;
    unsigned underruns, refresh_count;
    int reported_route;
#endif
};

#ifdef TEST_WORKER
static const char *probe_route(void) {
    const char *route = getenv("PROBE_ROUTE");
    return route && !strcmp(route, "pmedia") ? "pmedia" : NULL;
}

static void report_route(buffered_sink_t *s, const char *stage) {
    const char *(*get_device)(const pa_stream *) =
        dlsym(s->library,"pa_stream_get_device_name");
    const char *actual = get_device ? get_device(s->stream) : NULL;
    const char *request = probe_route();
    fprintf(stderr,"pulse route %s requested=%s actual=%s\n",stage,
            request ? request : "default",actual ? actual : "unknown");
}

static void underrun(pa_stream *stream, void *user) {
    buffered_sink_t *s = user;
    if (stream == s->stream) s->underruns++;
}
#endif

void buffered_sink_close(buffered_sink_t *s) {
    if (!s) return;
#ifdef RPIPLAY_OMX_AUDIO
    if (s->omx) { omx_stop(s->omx); free(s); return; }
#endif
#ifdef TEST_WORKER
    if (s->context) {
        int (*suspended)(const pa_stream *) = dlsym(s->library,"pa_stream_is_suspended");
        int (*corked)(const pa_stream *) = dlsym(s->library,"pa_stream_is_corked");
        int stream = s->stream ? s->stream_get_state(s->stream) : -1;
        if (stream == STREAM_READY) report_route(s,"close");
        const pa_buffer_attr *(*attributes)(pa_stream *) =
            dlsym(s->library,"pa_stream_get_buffer_attr");
        const pa_buffer_attr *attr = attributes && stream==STREAM_READY ? attributes(s->stream) : NULL;
        if (attr) fprintf(stderr,"pulse target_frames=%u request_frames=%u prebuffer_frames=%u underruns=%d refreshes=%u\n",
                attr->tlength/s->frame_bytes,attr->minreq/s->frame_bytes,attr->prebuf/s->frame_bytes,
                s->watch_underruns ? (int)s->underruns : -1,s->refresh_count);
        fprintf(stderr,"pulse writable_bytes=%zu latency_missing=%d refresh_requested=%d\n",
                s->raw_writable,s->latency_missing,s->timing_requested);
        fprintf(stderr,"pulse close context=%d stream=%d pending=%d suspended=%d corked=%d\n",
                s->context_get_state(s->context),stream,s->state,
                suspended && stream==STREAM_READY ? suspended(s->stream) : -1,
                corked && stream==STREAM_READY ? corked(s->stream) : -1);
    }
#endif
    if (s->pending) {
        s->operation_cancel(s->pending);
        s->operation_unref(s->pending);
    }
    if (s->stream) {
        s->stream_disconnect(s->stream);
        s->stream_unref(s->stream);
    }
    if (s->context) {
        s->context_disconnect(s->context);
        s->context_unref(s->context);
    }
    if (s->loop) s->mainloop_free(s->loop);
    if (s->library) dlclose(s->library);
    free(s);
}

static buffered_sink_t *open_sink(unsigned rate, unsigned frame_bytes) {
#ifdef TEST_WORKER
    if (getenv("PROBE_REQUIRE_OMX")) return NULL;
#endif
    if (rate != 44100 && rate != 48000) return NULL;
    buffered_sink_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->rate = rate;
    s->frame_bytes = frame_bytes;
    s->library = dlopen(BUFFERED_PULSE_LIBRARY, RTLD_NOW | RTLD_LOCAL);
    if (!s->library) goto fail;
#define LOAD(type, name, args) \
    s->name = (type (*) args)dlsym(s->library, "pa_" #name); \
    if (!s->name) goto fail;
    PULSE_API(LOAD)
#undef LOAD
    s->loop = s->mainloop_new();
    if (!s->loop) goto fail;
    s->context = s->context_new(s->mainloop_get_api(s->loop), "RPiPlay");
    if (!s->context || s->context_connect(s->context,NULL,CONTEXT_NOAUTOSPAWN,NULL) < 0)
        goto fail;
    return s;
fail:
    buffered_sink_close(s);
    return NULL;
}

buffered_sink_t *buffered_sink_open(unsigned rate) {
    return open_sink(rate, 2 * sizeof(int16_t));
}

buffered_sink_t *buffered_sink_open_s32(unsigned rate) {
    return open_sink(rate, 2 * sizeof(int32_t));
}

#ifdef RPIPLAY_OMX_AUDIO
buffered_sink_t *buffered_sink_open_omx(unsigned rate, int wide, unsigned bits) {
    if (rate!=44100 && rate!=48000) return NULL;
    buffered_sink_t *s = calloc(1,sizeof(*s));
    if (!s) return NULL;
    s->frame_bytes = wide ? 8 : 4;
    s->omx = omx_open(rate, bits, s->frame_bytes);
    /* A TV may refuse packed 24-bit. omx_write() also takes S32 at 16 bits. */
    if (!s->omx && bits == 24) {
        s->omx = omx_open(rate, 16, s->frame_bytes);
        if (s->omx) fprintf(stderr, "[omx] S24LE refused, using S16LE\n");
    }
    if (!s->omx) { free(s); return NULL; }
    return s;
}
#endif

static int start_stream(buffered_sink_t *s) {
    uint16_t one = 1;
    int little = *(uint8_t *)&one;
    int format = s->frame_bytes == 2 * sizeof(int32_t)
        ? (little ? SAMPLE_S32LE : SAMPLE_S32BE)
        : (little ? SAMPLE_S16LE : SAMPLE_S16BE);
    const char *device = NULL;
    pa_sample_spec spec = { format, s->rate, 2 };
    /* Target 50 ms, ask for updates every 10 ms. Start on the first
     * frame so prebuffering doesn't add unreported startup latency. */
    pa_buffer_attr attr = { UINT32_MAX, s->rate/20*s->frame_bytes, s->frame_bytes,
                            s->rate/100*s->frame_bytes, UINT32_MAX };
#ifdef TEST_WORKER
    device = probe_route();
    /* Only the isolated probe can change the requested buffer size. */
    const char *target = getenv("PROBE_BUFFER_MS");
    char *end = NULL;
    long ms = target ? strtol(target, &end, 10) : 0;
    if (end && !*end && ms >= 50 && ms <= 350)
        attr.tlength = s->rate * (unsigned)ms / 1000 * s->frame_bytes;
#endif
    s->stream = s->stream_new(s->context, "AirPlay Music", &spec, NULL);
    if (!s->stream) return -1;
#ifdef TEST_WORKER
    void (*watch)(pa_stream *, void (*)(pa_stream *,void *), void *) =
        dlsym(s->library,"pa_stream_set_underflow_callback");
    if (watch) {
        watch(s->stream,underrun,s);
        s->watch_underruns = 1;
    }
#endif
    return s->stream_connect_playback(s->stream, device, &attr,
        INTERPOLATE_TIMING | AUTO_TIMING_UPDATE | ADJUST_LATENCY, NULL, NULL);
}

static void complete(pa_stream *stream, int success, void *user) {
    buffered_sink_t *s = user;
    (void)stream;
    s->operation_unref(s->pending);
    s->pending = NULL;
    if (!success) s->state = FAILED;
    else s->state = s->state == FLUSHING ? REFRESH : IDLE;
}

int buffered_sink_poll(buffered_sink_t *s, size_t *capacity, uint64_t *latency_ns) {
    if (!capacity || !latency_ns) return -1;
    *capacity = *latency_ns = 0;
    if (!s || s->state == FAILED) return -1;
    s->capacity = 0;
#ifdef RPIPLAY_OMX_AUDIO
    if (s->omx) {
        if (omx_poll(s->omx,capacity,latency_ns)<0) goto fail;
        s->capacity = *capacity;
        return 1;
    }
#endif
    /* Never wait on the server or starve the worker's network queue. */
    for (int i=0; i<8; ++i) {
        int n = s->mainloop_iterate(s->loop, 0, NULL);
        if (n < 0 || s->state == FAILED) goto fail;
        if (!n) break;
    }
    int state = s->context_get_state(s->context);
    if (state <= 0 || state > CONTEXT_READY) goto fail;
    if (state != CONTEXT_READY) return 0;
    if (!s->stream && start_stream(s) < 0) goto fail;
    state = s->stream_get_state(s->stream);
    if (state <= 0 || state > STREAM_READY) goto fail;
    if (state != STREAM_READY || s->pending) return 0;
#ifdef TEST_WORKER
    if (!s->reported_route) {
        report_route(s,"ready");
        s->reported_route = 1;
    }
#endif
    /* Never schedule against a pre-flush write index. */
    if (s->state == REFRESH) {
        s->state = TIMING;
        s->pending = s->stream_update_timing_info(s->stream, complete, s);
        if (!s->pending) goto fail;
        return 0;
    }
    size_t bytes = s->stream_writable_size(s->stream);
    if (bytes == (size_t)-1) goto fail;
    uint64_t usec;
    int negative = 0;
    int unavailable = s->stream_get_latency(s->stream, &usec, &negative) < 0;
#ifdef TEST_WORKER
    s->raw_writable = bytes;
    s->latency_missing = unavailable;
#endif
    if (unavailable) {
        /* A writable stream may lack its first timing update. Request
         * one per outage, without blocking a seek or inventing latency.
         * The normal asynchronous flush has its own completion barrier. */
        if (bytes >= s->frame_bytes && !s->timing_requested) {
            s->timing_requested = 1;
#ifdef TEST_WORKER
            s->refresh_count++;
#endif
            pa_operation *op = s->stream_update_timing_info(s->stream, NULL, NULL);
            if (op) s->operation_unref(op);
        }
        return 0;
    }
    s->timing_requested = 0;
    if (usec > UINT64_MAX/1000) goto fail;
    *latency_ns = negative ? 0 : usec*1000;
    *capacity = s->capacity = bytes/s->frame_bytes;
    return 1;
fail:
    s->state = FAILED;
    return -1;
}

static int write_pcm(buffered_sink_t *s, const void *pcm, size_t frames, unsigned frame_bytes) {
    if (!s || s->frame_bytes != frame_bytes) return -1;
    if (s->state != IDLE || !pcm || !frames || frames > s->capacity) return -1;
    s->capacity = 0;
#ifdef RPIPLAY_OMX_AUDIO
    if (s->omx) return omx_write(s->omx,pcm,frames,frame_bytes);
#endif
    if (s->stream_write(s->stream, pcm, frames*s->frame_bytes, NULL, 0, 0) < 0) {
        s->state = FAILED;
        return -1;
    }
    return 0;
}

int buffered_sink_write(buffered_sink_t *s, const int16_t *pcm, size_t frames) {
    return write_pcm(s, pcm, frames, 2 * sizeof(*pcm));
}

int buffered_sink_write_s32(buffered_sink_t *s, const int32_t *pcm, size_t frames) {
    return write_pcm(s, pcm, frames, 2 * sizeof(*pcm));
}

int buffered_sink_flush(buffered_sink_t *s) {
    if (!s || s->state == FAILED) return -1;
    s->capacity = 0;
#ifdef RPIPLAY_OMX_AUDIO
    if (s->omx) return omx_flush(s->omx);
#endif
    if (s->state != IDLE || !s->stream || s->stream_get_state(s->stream) != STREAM_READY)
        return 0;
    s->state = FLUSHING;
    s->pending = s->stream_flush(s->stream, complete, s);
    if (s->pending) return 0;
    s->state = FAILED;
    return -1;
}
