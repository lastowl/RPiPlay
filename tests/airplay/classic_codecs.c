/* PCM and AAC through the real-time player with the real decoder and a
 * device-free sink. stdin: 16-bit length + packet. stdout: PCM as played. */
#include "realtime_music.h"
#include "raop_classic.h"
#include "buffered_sink.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct buffered_sink { int live; };
static buffered_sink_t sink;
buffered_sink_t *buffered_sink_open(unsigned hz) { assert(hz == 44100); sink.live = 1; return &sink; }
buffered_sink_t *buffered_sink_open_s32(unsigned hz) { (void)hz; abort(); }
int buffered_sink_poll(buffered_sink_t *s, size_t *frames, uint64_t *latency) {
    assert(s->live);
    *frames = 1024;
    *latency = 0;
    return 1;
}
int buffered_sink_write(buffered_sink_t *s, const int16_t *src, size_t n) {
    assert(s->live && fwrite(src, 4, n, stdout) == n);
    return 0;
}
int buffered_sink_write_s32(buffered_sink_t *s, const int32_t *src, size_t n) { (void)s; (void)src; (void)n; abort(); }
int buffered_sink_flush(buffered_sink_t *s) { assert(s->live); return 0; }
void buffered_sink_close(buffered_sink_t *s) { assert(s->live); s->live = 0; }

int main(int argc, char **argv) {
    assert(argc == 3);
    int codec = !strcmp(argv[1], "aac") ? RAOP_MUSIC_AAC : RAOP_MUSIC_PCM;
    int header = atoi(argv[2]);
    unsigned spf = codec == RAOP_MUSIC_AAC ? 1024 : 352;
    assert(!realtime_music_open_codec(codec, 44100, spf + 1, 16));
    assert(!realtime_music_open_codec(codec, 44100, spf, 24));
    assert(!realtime_music_open_codec(3, 44100, 352, 16));
    void *m = realtime_music_open_codec(codec, 44100, spf, 16);
    assert(m);
    static uint8_t packet[65540];
    realtime_music_packet(m, packet, 3);            /* rejected, then carries on */
    realtime_music_reserve(m, 44100 * 5 / 2);
    int hi;
    while ((hi = getchar()) != EOF) {
        size_t size = hi * 256 + getchar(), at = header ? 4 : 0;
        assert(fread(packet + at, 1, size, stdin) == size);
        if (header) {
            packet[0] = 0;
            packet[1] = 16;
            packet[2] = size >> 5;
            packet[3] = size << 3;
        }
        realtime_music_packet(m, packet, size + at);
    }
    for (int i = 0; i < 400; i++) realtime_music_tick(m);
    realtime_music_close(m);
    return 0;
}
