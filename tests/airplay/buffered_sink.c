/* Export a fake libpulse ABI from this executable. No sound device, daemon
 * or PulseAudio development package is required. */
#define BUFFERED_PULSE_LIBRARY NULL
#include "../../webos-build/buffered_sink.c"
#include <assert.h>
#include <string.h>

static char token;
static unsigned expected_ms = 50;
static int expect_media;
static int context, stream, ready, canceled, writes, flushes, updates, refs;
static int refreshes, refuse_refresh, refuse_flush;
static int success = 1, connect_result, negative, write_result;
static unsigned rate, frame_bytes = 4;
static size_t writable;
static uint64_t usec;
static stream_cb callback;
static void *userdata;
static const int16_t samples[] = { 1234, -4321, 5678, -8765 };
static const int32_t wide_samples[] = { INT32_MIN, 0x7fffff00, 0x01020300, -256 };
#define HANDLE(type) ((type *)(void *)&token)

pa_mainloop *pa_mainloop_new(void) { ++refs; return HANDLE(pa_mainloop); }
pa_mainloop_api *pa_mainloop_get_api(pa_mainloop *m) {
    assert(m); return HANDLE(pa_mainloop_api);
}
int pa_mainloop_iterate(pa_mainloop *m, int block, int *result) {
    assert(m && !block && !result);
    if (callback) {
        stream_cb cb = callback;
        callback = NULL;
        cb(HANDLE(pa_stream), success, userdata);
    }
    return 0;
}
void pa_mainloop_free(pa_mainloop *m) { assert(m && refs == 1); --refs; }

pa_context *pa_context_new(pa_mainloop_api *api, const char *name) {
    assert(api && name); ++refs; return HANDLE(pa_context);
}
int pa_context_connect(pa_context *c, const char *server, int flags, const pa_spawn_api *api) {
    assert(c && !server && flags == 1 && !api);
    return connect_result;
}
int pa_context_get_state(const pa_context *c) { assert(c); return context; }
void pa_context_disconnect(pa_context *c) { assert(c && refs == 2); }
void pa_context_unref(pa_context *c) { assert(c); --refs; }

pa_stream *pa_stream_new(pa_context *c, const char *name, const pa_sample_spec *spec,
                         const pa_channel_map *map) {
    uint16_t one = 1;
    int expected = (frame_bytes == 8 ? 7 : 3) + !*(uint8_t *)&one;
    assert(c && name && !map && spec->format == expected && spec->channels == 2 && spec->rate == rate);
    ++refs;
    return HANDLE(pa_stream);
}
int pa_stream_connect_playback(pa_stream *s, const char *dev, const pa_buffer_attr *attr,
                               int flags, const pa_cvolume *vol, pa_stream *sync) {
    assert(s && !vol && !sync && flags == 0x200a);
    assert(expect_media ? dev && !strcmp(dev,"pmedia") : !dev);
    assert(attr->tlength == rate*expected_ms/1000*frame_bytes && attr->minreq == rate/100*frame_bytes &&
           attr->prebuf == frame_bytes);
    return 0;
}
int pa_stream_get_state(const pa_stream *s) { assert(s); return stream; }
size_t pa_stream_writable_size(const pa_stream *s) { assert(s); return writable; }
int pa_stream_get_latency(pa_stream *s, uint64_t *t, int *neg) {
    assert(s); *t = usec; *neg = negative;
    return ready ? 0 : -1;
}
int pa_stream_write(pa_stream *s, const void *buf, size_t n, void (*release)(void *),
                    int64_t offset, int seek) {
    assert(s && !release && !offset && !seek && n == 2*frame_bytes);
    if (frame_bytes == 8) assert(!memcmp(wide_samples, buf, n));
    else assert(!memcmp(samples, buf, n));
    ++writes;
    return write_result;
}
pa_operation *pa_stream_flush(pa_stream *s, stream_cb cb, void *user) {
    assert(s && !callback); ++flushes;
    if (refuse_flush) return NULL;
    callback = cb; userdata = user; ++refs;
    return HANDLE(pa_operation);
}
pa_operation *pa_stream_update_timing_info(pa_stream *s, stream_cb cb, void *user) {
    assert(s && !callback);
    if (!cb) {
        assert(!user);
        refreshes++;
        if (refuse_refresh) return NULL;
        ++refs;
        return HANDLE(pa_operation);
    }
    ++updates;
    callback = cb; userdata = user; ++refs;
    return HANDLE(pa_operation);
}
int pa_stream_disconnect(pa_stream *s) { assert(s && !callback && refs == 3); return 0; }
void pa_stream_unref(pa_stream *s) { assert(s); --refs; }
void pa_operation_cancel(pa_operation *op) { assert(op && callback); ++canceled; callback = NULL; }
void pa_operation_unref(pa_operation *op) { assert(op); --refs; }

int main(int argc, char **argv) {
    if (argc >= 2) expected_ms = (unsigned)atoi(argv[1]);
    expect_media = argc == 3 && !strcmp(argv[2],"pmedia");
    size_t cap = 123;
    uint64_t ns = 123;
    buffered_sink_close(NULL);
    assert(!buffered_sink_open(32000));
    connect_result = -1;
    assert(!buffered_sink_open(44100) && refs == 0);
    connect_result = 0;
    rate = 44100;
    buffered_sink_t *s = buffered_sink_open(rate);
    context = 1;
    assert(s && !buffered_sink_poll(s,&cap,&ns) && !cap && !ns);
    assert(!buffered_sink_flush(s) && !flushes);
    assert(buffered_sink_write(s,samples,2) == -1);
    context = 4; stream = 1;
    assert(!buffered_sink_poll(s,&cap,&ns));
    stream = 2;
    assert(!buffered_sink_poll(s,&cap,&ns));
    assert(!refreshes);
    writable = 12;
    for (unsigned i=0; i<50; ++i)
        assert(!buffered_sink_poll(s,&cap,&ns) && !cap && !ns);
    assert(refreshes == 1 && refs == 3);
    assert(buffered_sink_write(s,samples,2) == -1);
    ready = 1; usec = 12345;
    writable = 0;
    assert(buffered_sink_poll(s,&cap,&ns) == 1 && cap == 0 && ns == 12345000);
    writable = 11;
    assert(buffered_sink_poll(s,&cap,&ns) == 1 && cap == 2);
    assert(buffered_sink_write_s32(s,wide_samples,2) == -1);
    assert(buffered_sink_write(s,samples,3) == -1);
    assert(!buffered_sink_write(s,samples,2) && writes == 1);
    assert(buffered_sink_write(s,samples,2) == -1);
    assert(buffered_sink_poll(s,&cap,&ns) == 1);
    assert(!buffered_sink_flush(s) && !buffered_sink_flush(s) && flushes == 1);
    assert(buffered_sink_write(s,samples,2) == -1);
    assert(!buffered_sink_poll(s,&cap,&ns) && !cap && !ns && updates == 1);
    negative = 1;
    assert(buffered_sink_poll(s,&cap,&ns) == 1 && cap == 2 && ns == 0);
    assert(!buffered_sink_flush(s));
    buffered_sink_close(s);
    assert(canceled == 1 && !refs);

    assert(!buffered_sink_open_s32(96000));
    frame_bytes = 8;
    for (int i=0; i<2; ++i) {
        rate = i ? 48000 : 44100;
        negative = 0;
        writable = 23;
        s = buffered_sink_open_s32(rate);
        assert(s && buffered_sink_poll(s,&cap,&ns) == 1 && cap == 2 && ns == 12345000);
        assert(buffered_sink_write(s,samples,2) == -1);
        assert(buffered_sink_write_s32(s,wide_samples,3) == -1);
        assert(!buffered_sink_write_s32(s,wide_samples,2) && writes == i+2);
        assert(buffered_sink_write_s32(s,wide_samples,2) == -1);
        assert(!buffered_sink_flush(s));
        assert(!buffered_sink_poll(s,&cap,&ns) && !cap && !ns);
        assert(buffered_sink_poll(s,&cap,&ns) == 1 && cap == 2);
        buffered_sink_close(s);
        assert(!refs);
    }
    /* A rejected update must not spin, block flush or reuse an old latency. */
    ready = 0; refuse_refresh = 1;
    s = buffered_sink_open_s32(rate);
    for (unsigned i=0; i<10; ++i)
        assert(!buffered_sink_poll(s,&cap,&ns) && !cap && !ns);
    assert(refreshes == 2 && !buffered_sink_flush(s));
    assert(!buffered_sink_poll(s,&cap,&ns));
    ready = 1;
    assert(buffered_sink_poll(s,&cap,&ns)==1 && ns==12345000);
    buffered_sink_close(s);
    assert(!refs);
    frame_bytes = 4;
    writable = 8;
    rate = 48000;
    for (int i=0; i<7; ++i) {
        s = buffered_sink_open(rate);
        assert(s && buffered_sink_poll(s,&cap,&ns) == 1);
        switch (i) {
        case 0: context = 5; break;
        case 1: stream = 3; break;
        case 2: writable = (size_t)-1; break;
        case 3: success = 0; assert(!buffered_sink_flush(s)); break;
        case 4: write_result = -1; assert(buffered_sink_write(s,samples,2) == -1); break;
        case 5: refuse_flush = 1; assert(buffered_sink_flush(s) == -1); break;
        case 6: usec = UINT64_MAX; break;
        }
        assert(buffered_sink_poll(s,&cap,&ns) == -1 && !cap && !ns);
        assert(buffered_sink_write(s,samples,2) == -1 && buffered_sink_flush(s) == -1);
        buffered_sink_close(s);
        assert(!refs);
        context = 4; stream = 2; writable = 8; success = 1;
    }
}
