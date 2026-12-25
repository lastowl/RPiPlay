#include "buffered_decode.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void pcm(unsigned rate) {
    static const uint8_t packets[][12] = {
        {0,128, 255,127, 255,255, 0x34,0x12},
        {128,0, 127,255, 255,255, 0x12,0x34},
        {0,0,128, 255,255,127, 255,255,255, 0x56,0x34,0x12},
        {128,0,0, 127,255,255, 255,255,255, 0x12,0x34,0x56}
    };
    const int16_t expected[] = {INT16_MIN, INT16_MAX, -1, 0x1234};
    assert(!buffered_decoder_new(BUFFERED_S16LE, 44100, 6));
    assert(!buffered_decoder_new(BUFFERED_AAC_LC, 32000, 2));
    assert(!buffered_decoder_new((enum buffered_codec)99, 44100, 2));
    for (int i = 0; i < 4; i++) {
        buffered_decoder_t *d = buffered_decoder_new((enum buffered_codec)i, rate, 2);
        int16_t out[4] = {0};
        size_t size = i < 2 ? 8 : 12;
        assert(d && !buffered_decoder_delay(d));
        assert(buffered_decoder_decode(d, packets[i], size, out, 1) == -1);
        assert(buffered_decoder_decode(d, packets[i], size-1, out, 2) == -1);
        assert(buffered_decoder_decode(d, packets[i], 0, out, 2) == -1);
        assert(buffered_decoder_decode(d, packets[i], UINT16_MAX+1u, out, 2) == -1);
        assert(buffered_decoder_decode(d, packets[i], size, out, 2) == 2);
        assert(!memcmp(out, expected, sizeof(out)));
        assert(buffered_decoder_reset(d) == 0);
        buffered_decoder_free(d);
    }
}

int main(int argc, char **argv) {
    assert(argc == 2);
    pcm(atoi(argv[1]));
    buffered_decoder_t *d = buffered_decoder_new(BUFFERED_AAC_LC, atoi(argv[1]), 2);
    static uint8_t packet[UINT16_MAX];
    int16_t out[2048], first[2048];
    int index = 0;
    assert(d);
    packet[0] = 255;
    assert(buffered_decoder_decode(d, packet, 1, out, 1024) == -1);
    assert(buffered_decoder_reset(d) == 0);
    int hi;
    while ((hi = getchar()) != EOF) {
        int lo = getchar();
        assert(lo >= 0);
        size_t size = hi * 256 + lo;
        assert(fread(packet, 1, size, stdin) == size);
        assert(buffered_decoder_decode(d, packet, size, out, 1023) == -1);
        assert(buffered_decoder_decode(d, packet, size, out, 1024) == 1024);
        if (!index++) {
            memcpy(first, out, sizeof(out));
            assert(buffered_decoder_reset(d) == 0);
            assert(buffered_decoder_decode(d, packet, size, out, 1024) == 1024);
            assert(!memcmp(first, out, sizeof(out)));
        }
        assert(fwrite(out, sizeof(out), 1, stdout) == 1);
    }
    assert(index && !ferror(stdin));
    fprintf(stderr, "FDK delay %u frames\n", buffered_decoder_delay(d));
    buffered_decoder_free(d);
    return 0;
}
