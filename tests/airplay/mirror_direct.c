/* Standalone, video-only LG playback experiment. Never started by the receiver.
 * stdin: big-endian uint32 length followed by one Annex B access unit, or a VP9 IVF file.
 * Only use low-delay fixtures in display order (no B frames). */
#include <gst/app/gstappsrc.h>
#include <gst/app/gstappsink.h>
#include <stdio.h>
#include <string.h>

/* LG exposes window-id and resource-info as write-only properties.
 * Read mute without changing the window or taking a display resource. */
static void report_mute(GstElement *pipeline, const char *stage)
{
    GstElement *display = gst_bin_get_by_name(GST_BIN(pipeline), "display");
    if (!display) return;
    GParamSpec *spec = g_object_class_find_property(G_OBJECT_GET_CLASS(display), "mute");
    if (spec && (spec->flags & G_PARAM_READABLE) && G_PARAM_SPEC_VALUE_TYPE(spec) == G_TYPE_BOOLEAN) {
        gboolean mute = FALSE;
        g_object_get(display, "mute", &mute, NULL);
        fprintf(stderr, "mvsink %s mute=%d\n", stage, !!mute);
    }
    gst_object_unref(display);
}

static int verify_sample(GstElement *sink, const guint8 *bytes, gsize size,
                         GstClockTime pts, GstClockTime duration, const char *mime,
                         unsigned rate, int suggest)
{
    GstSample *sample = gst_app_sink_pull_sample(GST_APP_SINK(sink));
    if (!sample) return 0;
    GstBuffer *buf = gst_sample_get_buffer(sample);
    GstCaps *caps = gst_sample_get_caps(sample);
    GstMapInfo map;
    int ok = 0;
    if (buf && caps && gst_buffer_map(buf, &map, GST_MAP_READ)) {
        const GstStructure *s = gst_caps_get_structure(caps, 0);
        int num = -1, den = -1;
        const char *container = gst_structure_get_string(s, "container");
        ok = gst_structure_has_name(s, mime) &&
             gst_structure_get_fraction(s, "framerate", &num, &den) &&
             num == (int)rate && den == 1 &&
             (suggest ? container && !strcmp(container, "ISO MP4/M4A") : !container) &&
             GST_BUFFER_PTS(buf) == pts && GST_BUFFER_DTS(buf) == pts &&
             GST_BUFFER_DURATION(buf) == duration && map.size == size &&
             !memcmp(map.data, bytes, size);
        gst_buffer_unmap(buf, &map);
    }
    gst_mini_object_unref(GST_MINI_OBJECT(sample));
    return ok;
}

/* One streaming pad writes these fields. Read only after stopping the pipeline.
 * Opaque MStar buffers must never be mapped as a CPU video surface. */
typedef struct {
    unsigned count;
    GstClockTime start, first, last, max_gap;
} OutputStats;

static GstPadProbeReturn count_frame(GstPad *pad, GstPadProbeInfo *info, gpointer user)
{
    (void)info;
    OutputStats *stats = user;
    GstClockTime now = gst_util_get_timestamp();
    if (!stats->count) {
        stats->first = now;
        GstCaps *caps = gst_pad_get_current_caps(pad);
        if (caps) {
            gchar *description = gst_caps_to_string(caps);
            fprintf(stderr, "Output caps %s\n", description);
            g_free(description);
            gst_caps_unref(caps);
        }
    } else if (now - stats->last > stats->max_gap) {
        stats->max_gap = now - stats->last;
    }
    stats->last = now;
    stats->count++;
    return GST_PAD_PROBE_OK;
}

/* Filtered bus reads discard unrelated messages. Observe the sink's geometry
 * before that happens. Do not log identifiers or touch opaque frame memory. */
static GstBusSyncReply media_info(GstBus *bus, GstMessage *msg, gpointer user)
{
    (void)bus;
    (void)user;
    const GstStructure *s = gst_message_get_structure(msg);
    gint w, h, num = 0, den = 1;
    if (s && gst_structure_has_name(s, "media-info") &&
        gst_structure_get_int(s, "width", &w) && gst_structure_get_int(s, "height", &h) &&
        w > 0 && h > 0) {
        gst_structure_get_fraction(s, "framerate", &num, &den);
        fprintf(stderr, "Sink media-info width=%d height=%d rate=%d/%d\n", w, h, num, den);
    }
    return GST_BUS_PASS;
}

int main(int argc, char **argv)
{
    int variable = argc == 5 && !strcmp(argv[4], "variable") && !strcmp(argv[2], "vp9");
    int hint30 = argc == 5 && !strcmp(argv[4], "hint30") &&
                 !strcmp(argv[2], "vp9") && !strcmp(argv[3], "60");
    /* Model the metadata that follows MP4 demuxing, with identical ES bytes. */
    int suggest = argc == 5 && !strcmp(argv[4], "suggest") && !strcmp(argv[2], "vp9");
    if ((argc != 4 && !variable && !hint30 && !suggest) ||
        (strcmp(argv[1], "check") && strcmp(argv[1], "display") &&
         strcmp(argv[1], "preroll") && strcmp(argv[1], "buffered")) ||
        (strcmp(argv[2], "h264") && strcmp(argv[2], "hevc") && strcmp(argv[2], "vp9")) ||
        (strcmp(argv[3], "30") && strcmp(argv[3], "60"))) {
        fprintf(stderr, "usage: mirror-direct check|display|preroll|buffered h264|hevc|vp9 30|60 [variable|hint30|suggest] < frames\n");
        return 2;
    }
    int check = !strcmp(argv[1], "check"), hevc = !strcmp(argv[2], "hevc");
    unsigned fps = !strcmp(argv[3], "60") ? 60 : 30;
    /* Change only the negotiated rate for the VP9 controls.
     * Keep all timestamps and durations at the original rate. */
    unsigned caps_fps = variable ? 0 : hint30 ? 30 : fps;
    /* Control for startup drops only. Keep the unmodified display path
     * available to compare latency and cadence on the same fixture. */
    GstClockTime lead = !strcmp(argv[1], "buffered") ? 300 * GST_MSECOND :
                        !strcmp(argv[1], "preroll") ? 100 * GST_MSECOND : 0;
    int vp9 = !strcmp(argv[2], "vp9");
    unsigned expected = 0;
    int width = 0, height = 0;
    OutputStats stats = {0};
    char caps[128] = "stream-format=byte-stream,alignment=au";
    if (vp9) {
        guint8 h[32];
        if (fread(h, 1, sizeof h, stdin) != sizeof h ||
            memcmp(h, "DKIF", 4) || GST_READ_UINT16_LE(h+4) || GST_READ_UINT16_LE(h+6) != 32 ||
            memcmp(h+8, "VP90", 4) || GST_READ_UINT32_LE(h+16) != fps ||
            GST_READ_UINT32_LE(h+20) != 1) return 1;
        width = GST_READ_UINT16_LE(h+12);
        height = GST_READ_UINT16_LE(h+14);
        expected = GST_READ_UINT32_LE(h+24);
        if (!width || !height || width > 3840 || height > 2160 || !expected || expected > 16*fps) return 1;
        snprintf(caps, sizeof caps, "width=%d,height=%d", width, height);
    }
    const char *mime = vp9 ? "video/x-vp9" : hevc ? "video/x-h265" : "video/x-h264";
    const char *tail = check ? "appsink name=verify sync=false async=false" :
        vp9 ? "omxvp9dec name=decoder ! mvsink name=display" :
        hevc ? "h265parse ! omxhevcdec name=decoder ! mvsink name=display" : "h264parse ! omxh264dec name=decoder ! mvsink name=display";
    char launch[384];
    snprintf(launch, sizeof launch,
             "appsrc name=feed is-live=true format=time block=true max-bytes=4194304 ! "
             "%s,%s,framerate=%u/1 ! %s", mime, caps, caps_fps, tail);
    fprintf(stderr, "%s\n", launch);
    gst_init(NULL, NULL);
    GError *err = NULL;
    GstElement *pipeline = gst_parse_launch(launch, &err);
    if (err || !pipeline) {
        fprintf(stderr, "Cannot build pipeline: %s\n", err ? err->message : "unknown error");
        if (err) g_error_free(err);
        if (pipeline) gst_object_unref(pipeline);
        return 1;
    }
    GstElement *feed = gst_bin_get_by_name(GST_BIN(pipeline), "feed");
    GstElement *sink = check ? gst_bin_get_by_name(GST_BIN(pipeline), "verify") : NULL;
    GstBus *bus = gst_element_get_bus(pipeline);
    int rc = 1;
    unsigned frames = 0;
    static guint8 data[4 * 1024 * 1024];
    if (feed && vp9) {
        GstCaps *input = gst_caps_new_simple(mime, "width", G_TYPE_INT, width,
            "height", G_TYPE_INT, height, "framerate", GST_TYPE_FRACTION, (int)caps_fps, 1, NULL);
        if (suggest) {
            gst_caps_set_simple(input, "container", G_TYPE_STRING, "ISO MP4/M4A", NULL);
            fprintf(stderr, "VP9 MP4 rate suggestion control, original timestamps\n");
        }
        gst_app_src_set_caps(GST_APP_SRC(feed), input);
        gst_caps_unref(input);
    }
    {
        /* Exercise the same counter on the input verifier during offline checks. */
        GstElement *dec = gst_bin_get_by_name(GST_BIN(pipeline), check ? "feed" : "decoder");
        if (!dec) goto done;
        GstPad *out = gst_element_get_static_pad(dec, "src");
        gst_object_unref(dec);
        if (!out) goto done;
        gulong id = gst_pad_add_probe(out, GST_PAD_PROBE_TYPE_BUFFER, count_frame, &stats, NULL);
        gst_object_unref(out);
        if (!id) goto done;
    }
    if (bus && !check) gst_bus_set_sync_handler(bus, media_info, NULL, NULL);
    stats.start = gst_util_get_timestamp();
    if (!feed || !bus || (check && !sink) ||
        gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
        goto done;
    for (;;) {
        if (!check) {
            GstMessage *error = gst_bus_timed_pop_filtered(bus, 0, GST_MESSAGE_ERROR);
            if (error) {
                gst_message_parse_error(error, &err, NULL);
                fprintf(stderr, "Video pipeline failed after %u inputs: %s\n", frames,
                        err ? err->message : "unknown error");
                if (err) g_error_free(err);
                gst_mini_object_unref(GST_MINI_OBJECT(error));
                goto done;
            }
        }
        guint8 header[12];
        size_t bytes = vp9 ? 12 : 4;
        size_t n = fread(header, 1, bytes, stdin);
        if (!n && feof(stdin) && !ferror(stdin)) break;
        if (n != bytes) goto done;
        guint32 len = vp9 ? GST_READ_UINT32_LE(header) : GST_READ_UINT32_BE(header);
        if (len < 4 || len > sizeof data || fread(data, 1, len, stdin) != len) goto done;
        if (vp9) {
            /* Generated profile 0, shown frames, no hidden or repeated pictures. */
            if (frames >= expected || GST_READ_UINT64_LE(header+4) != frames ||
                (data[0] & 0xfa) != 0x82 ||
                (!frames && ((data[0] & 4) || memcmp(data+1, "\x49\x83\x42", 3)))) goto done;
        } else if (data[0] || data[1] || (data[2] != 1 && (len < 5 || data[2] || data[3] != 1)))
            goto done;
        GstClockTime pts = gst_util_uint64_scale(frames, GST_SECOND, fps);
        GstClockTime duration = gst_util_uint64_scale(frames + 1, GST_SECOND, fps) - pts;
        GstBuffer *buf = gst_buffer_new_allocate(NULL, len, NULL);
        if (!buf) goto done;
        if (gst_buffer_fill(buf, 0, data, len) != len) {
            gst_mini_object_unref(GST_MINI_OBJECT(buf));
            goto done;
        }
        GST_BUFFER_PTS(buf) = GST_BUFFER_DTS(buf) = pts + lead;
        GST_BUFFER_DURATION(buf) = duration;
        if (vp9 && (data[0] & 4)) GST_BUFFER_FLAG_SET(buf, GST_BUFFER_FLAG_DELTA_UNIT);
        if (gst_app_src_push_buffer(GST_APP_SRC(feed), buf) != GST_FLOW_OK) goto done;
        if (check && !verify_sample(sink, data, len, pts, duration, mime, caps_fps, suggest)) goto done;
        frames++;
    }
    if (!frames || (vp9 && expected != frames) || gst_app_src_end_of_stream(GST_APP_SRC(feed)) != GST_FLOW_OK) goto done;
    if (!check) report_mute(pipeline, "queued");
    GstMessage *msg = gst_bus_timed_pop_filtered(bus, 20 * GST_SECOND,
                                                GST_MESSAGE_EOS | GST_MESSAGE_ERROR);
    if (msg) {
        if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS) {
            if (!check) report_mute(pipeline, "eos");
            rc = 0;
        }
        else {
            gst_message_parse_error(msg, &err, NULL);
            if (err) {
                fprintf(stderr, "%s\n", err->message);
                g_error_free(err);
            }
        }
        gst_mini_object_unref(GST_MINI_OBJECT(msg));
    }
done:
    gst_element_set_state(pipeline, GST_STATE_NULL);
    if (bus) gst_object_unref(bus);
    if (sink) gst_object_unref(sink);
    if (feed) gst_object_unref(feed);
    gst_object_unref(pipeline);
    fprintf(stderr, "Probe codec=%s stage=%s fps=%u inputs=%u outputs=%u "
            "first_us=%" G_GUINT64_FORMAT " span_us=%" G_GUINT64_FORMAT
            " max_gap_us=%" G_GUINT64_FORMAT "\n",
            argv[2], check ? "input" : "decoder", fps, frames, stats.count,
            stats.count ? (stats.first - stats.start) / GST_USECOND : (guint64)0,
            (stats.last - stats.first) / GST_USECOND, stats.max_gap / GST_USECOND);
    if (stats.count != frames) rc = 1;
    fprintf(stderr, "%s %s frames=%u\n",
            rc ? "FAIL" : check ? "PASS" : "DECODE_COMPLETE", argv[1], frames);
    return rc;
}
