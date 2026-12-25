/* Experimental buffered-music output. Included privately by buffered_sink.c.
 * Only the worker accesses this state. appsrc owns accepted buffers. */
#ifndef RPIPLAY_OMX_AUDIO_H
#define RPIPLAY_OMX_AUDIO_H
#include <gst/gst.h>
#include <gst/app/gstappsrc.h>
#include <stdio.h>
#include <string.h>
#include "omx_pcm.h"

/* From the time a sample is due in the pipeline to the speakers. The renderer
 * does not report it. Measured on a 49UF850V with one microphone, 23 Dec 2026:
 * 118 to 136 ms behind a Mac playing the same AirPlay 2 music in five sessions,
 * about 5 ms of it the distance to the TV. Steady within a session. */
#define OMX_SPEAKER_DELAY_NS (125*GST_MSECOND)

typedef struct {
    GstElement *pipeline, *source;
    GstBus *bus;
    unsigned rate, stride;
    uint64_t epoch, frames, deadline;
} omx_audio_t;

static void omx_stop(omx_audio_t *o) {
    if (o->pipeline) gst_element_set_state(o->pipeline, GST_STATE_NULL);
    if (o->bus) gst_object_unref(o->bus);
    if (o->source) gst_object_unref(o->source);
    if (o->pipeline) gst_object_unref(o->pipeline);
    free(o);
}

static int omx_play(omx_audio_t *o) {
    if (gst_element_set_state(o->pipeline,GST_STATE_PLAYING)==GST_STATE_CHANGE_FAILURE)
        return -1;
    /* webOS 2 requires negotiated caps before the renderer can start. */
    size_t n = o->rate/100;
    GstBuffer *prime = gst_buffer_new_allocate(NULL,n*o->stride,NULL);
    if (!prime) return -1;
    gst_buffer_memset(prime,0,0,n*o->stride);
    GST_BUFFER_PTS(prime) = 0;
    GST_BUFFER_DURATION(prime) = 10*GST_MSECOND;
    if (gst_app_src_push_buffer(GST_APP_SRC(o->source),prime)!=GST_FLOW_OK) return -1;
    GstState state;
    GstStateChangeReturn rc = gst_element_get_state(o->pipeline,&state,NULL,GST_SECOND);
    if (rc==GST_STATE_CHANGE_SUCCESS && state==GST_STATE_PLAYING) return 0;
    fprintf(stderr,"[buffered] OpenMAX state=%d transition=%d\n",state,rc);
    return -1;
}

static omx_audio_t *omx_open(unsigned rate, unsigned bits, unsigned input_bytes) {
    if (bits != 16 && !(bits == 24 && input_bytes == 8)) return NULL;
    if (!gst_init_check(NULL,NULL,NULL)) return NULL;
    omx_audio_t *o = calloc(1,sizeof(*o));
    if (!o) return NULL;
    o->rate = rate;
    o->stride = bits/4;  /* stereo bytes per frame */
    char pipeline[400];
    snprintf(pipeline,sizeof(pipeline),
        "appsrc name=music format=time is-live=false block=false emit-signals=false max-bytes=%u "
        "caps=audio/x-raw,format=S%uLE,layout=interleaved,rate=%u,channels=2 "
        "! omxaudiosink sync=true async=true provide-clock=false",rate*o->stride/8,bits,rate);
    GError *error = NULL;
    o->pipeline = gst_parse_launch(pipeline,&error);
    if (error) {
        fprintf(stderr,"[buffered] OpenMAX setup: %s\n",error->message);
        g_error_free(error);
        omx_stop(o);
        return NULL;
    }
    if (o->pipeline) {
        o->source = gst_bin_get_by_name(GST_BIN(o->pipeline),"music");
        o->bus = gst_element_get_bus(o->pipeline);
    }
    if (!o->source || !o->bus || omx_play(o)) {
        omx_stop(o);
        return NULL;
    }
    fprintf(stderr, "[omx] input S%uLE stereo %u Hz\n", bits,rate);
    return o;
}

static int omx_flush(omx_audio_t *o) {
    /* READY clears queued buffers, timestamps and the sink's preroll. After it
     * webOS 2 restarts the renderer at 16 bits whatever the caps say, so 24-bit
     * output has to go down to NULL. */
    if (gst_element_set_state(o->pipeline,o->stride==6 ? GST_STATE_NULL : GST_STATE_READY)==GST_STATE_CHANGE_FAILURE)
        return -1;
    o->epoch = o->frames = o->deadline = 0;
    return omx_play(o);
}

static int omx_poll(omx_audio_t *o, size_t *capacity, uint64_t *latency) {
    GstMessage *m;
    for (int i=0; i<32 && (m=gst_bus_pop(o->bus)); ++i) {
        int failed = GST_MESSAGE_TYPE(m)==GST_MESSAGE_ERROR || GST_MESSAGE_TYPE(m)==GST_MESSAGE_EOS;
        gst_message_unref(m);
        if (failed) return -1;
    }
    GstClock *clock = gst_element_get_clock(o->pipeline);
    if (!clock) { fprintf(stderr,"[buffered] OpenMAX missing clock\n"); return -1; }
    uint64_t base = gst_element_get_base_time(o->pipeline);
    uint64_t now = gst_clock_get_time(clock);
    gst_object_unref(clock);
    if (!GST_CLOCK_TIME_IS_VALID(base) || now < base) return -1;
    now -= base;
    /* Until the first write, keep the slot a constant 20 ms ahead. Letting it
     * expire made the delay jump by up to 20 ms and cut the start of a track. */
    if (!o->frames || o->deadline < now) {
        o->epoch = o->deadline = now + 20*GST_MSECOND;
        o->frames = 0;
    }
    /* Estimate queued time from the pipeline clock. Also enforce a byte
     * limit if the downstream element stops consuming despite clock ticks. */
    *latency = o->deadline-now;
    guint64 bytes = 0;
    g_object_get(o->source,"current-level-bytes",&bytes,NULL);
    unsigned limit = o->rate/8;
    if (*latency < GST_SECOND/8 && bytes/o->stride < limit) {
        size_t room = limit - bytes/o->stride;
        size_t timed = gst_util_uint64_scale(GST_SECOND/8-*latency,o->rate,GST_SECOND);
        *capacity = timed < room ? timed : room;
        /* Avoid waking up to push individual samples near the limit. */
        if (*capacity < o->rate/100) *capacity = 0;
    }
    *latency += OMX_SPEAKER_DELAY_NS;
    return 1;
}

static int omx_write(omx_audio_t *o, const void *pcm, size_t n, unsigned frame_bytes) {
    GstBuffer *b = gst_buffer_new_allocate(NULL,n*o->stride,NULL);
    if (!b) return -1;
    GstMapInfo map;
    if (!gst_buffer_map(b,&map,GST_MAP_WRITE)) { gst_buffer_unref(b); return -1; }
    if (frame_bytes==4) memcpy(map.data,pcm,n*o->stride);
    else if (o->stride == 6) {
        omx_pack_s24le(map.data, pcm, n);
    } else {
        const int32_t *src = pcm;
        int16_t *dst = (int16_t *)map.data;
        for (size_t i=0;i<2*n;i++) dst[i] = (int16_t)(src[i] >> 16);
    }
    gst_buffer_unmap(b,&map);
    uint64_t end = o->epoch + gst_util_uint64_scale(o->frames+n,GST_SECOND,o->rate);
    GST_BUFFER_PTS(b) = o->deadline;
    GST_BUFFER_DURATION(b) = end - o->deadline;
    if (gst_app_src_push_buffer(GST_APP_SRC(o->source),b)!=GST_FLOW_OK) return -1;
    o->frames += n;
    o->deadline = end;
    return 0;
}
#endif
