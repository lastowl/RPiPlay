/* Classic music uses the same webOS 2 PulseAudio sink as the main player. */
#include "audio.h"
#include "common.h"
#include "buffered_sink.h"
#include <unistd.h>
#include <stdio.h>

static buffered_sink_t *sink;
static uint64_t frames;
static unsigned peak;

static int init(int argc, char **argv) {
    config.audio_backend_buffer_desired_length = 0.10;
    config.audio_backend_latency_offset = 0;
    parse_audio_options("pa", 1 << SPS_FORMAT_S16_LE, 1 << SPS_RATE_44100, 1 << 2);
    return 0;
}

static void stop(void) {
    if (sink) buffered_sink_close(sink);
    sink = NULL;
}

static void flush(void) {
    frames = peak = 0;
    if (sink && buffered_sink_flush(sink) < 0) stop();
}

static int32_t choose(unsigned channels, unsigned rate, unsigned format) {
    return search_for_suitable_configuration(channels, rate, format, NULL);
}

static int configure(int32_t encoded, char **map) {
    if (map) *map = NULL;
    flush();
    if (RATE_FROM_ENCODED_FORMAT(encoded) != 44100 ||
        FORMAT_FROM_ENCODED_FORMAT(encoded) != SPS_FORMAT_S16_LE ||
        CHANNELS_FROM_ENCODED_FORMAT(encoded) != 2) return -1;
    if (!sink) sink = buffered_sink_open(44100);
    if (!sink) fprintf(stderr, "[classic] open failed\n");
    return sink ? 0 : -1;
}

static int play(void *data, int count, int type, uint32_t ts, uint64_t time) {
    if (!data || count <= 0) return -1;
    if (!sink) sink = buffered_sink_open(44100);
    if (!sink) return -1;
    const int16_t *pcm = data;
    /* Startup silence and post-seek refills can exceed one write allowance. */
    unsigned waits = 0;
    for (size_t sent = 0; sent < (size_t)count;) {
        size_t available;
        uint64_t latency;
        int ready = buffered_sink_poll(sink, &available, &latency);
        if (ready < 0 || waits >= 1000) goto failed;
        if (!ready || !available) {
            ++waits;
            usleep(1000);
            continue;
        }
        if (available > count - sent) available = count - sent;
        if (buffered_sink_write(sink, pcm + 2 * sent, available)) goto failed;
        sent += available;
        waits = 0;
    }
    for (int i = 0; i < count * 2; i++) {
        unsigned magnitude = pcm[i] < 0 ? -pcm[i] : pcm[i];
        if (magnitude > peak) peak = magnitude;
    }
    uint64_t before = frames;
    frames += count;
    /* Startup/seek evidence, then one line per minute for long sessions. */
    if (!before || (before < 441000 && frames / 44100 != before / 44100) ||
        frames / 2646000 != before / 2646000) {
        fprintf(stderr, "[classic] written=%llu peak=%u\n", (unsigned long long)frames, peak);
        peak = 0;
    }
    return 0;
failed:
    fprintf(stderr, "[classic] PulseAudio stalled or disconnected\n");
    stop();
    return -1;
}

audio_output audio_pa = { .name = "pa", .init = init, .configure = configure,
                          .get_configuration = choose,
                          .play = play, .stop = stop, .flush = flush };
