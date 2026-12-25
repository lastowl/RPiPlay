#include "buffered_alac.h"
#include "omx_pcm.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    int packed = argc == 5 && !strcmp(argv[4], "s24le");
    assert(argc == 4 || packed || (argc == 5 && !strcmp(argv[4], "s32")));
    int wide = argc == 5;
#ifndef RPIPLAY_ALAC_LAB
    assert(!buffered_alac_new(96000, 2, 24, 4096));
#endif
    assert(!buffered_alac_new(192000, 2, 24, 4096));
    assert(!buffered_alac_new(32000, 2, 16, 4096));
    assert(!buffered_alac_new(44100, 1, 16, 4096));
    assert(!buffered_alac_new(44100, 2, 8, 4096));
    assert(!buffered_alac_new(48000, 2, 24, 0));
    assert(!buffered_alac_new(48000, 2, 24, 4097));
    unsigned rate = atoi(argv[1]), bits = atoi(argv[2]), spf = atoi(argv[3]);
    buffered_alac_t *d = buffered_alac_new(rate, 2, bits, spf);
    assert(d);
    static int16_t out[8192], copy[8192];
    static int32_t out32[8192];
    static uint8_t packet[UINT16_MAX];
    assert(buffered_alac_decode(d, packet, 0, out, spf) == -1);
    assert(buffered_alac_decode(d, packet, UINT16_MAX+1u, out, spf) == -1);
    assert(buffered_alac_decode_s32(d, packet, 1, NULL, spf) == -1);
    int hi, count = 0;
    while ((hi = getchar()) != EOF) {
        int lo = getchar();
        assert(lo >= 0);
        size_t size = hi*256 + lo;
        assert(size && fread(packet, 1, size, stdin) == size);
        if (!count) {
            assert(buffered_alac_decode(d, packet, 1, out, spf) == -1);
            assert(buffered_alac_decode(d, packet, size, out, spf-1) == -1);
        }
        if (wide) {
            if (!count) assert(buffered_alac_decode_s32(d, packet, size, out32, spf-1) == -1);
            int frames = buffered_alac_decode_s32(d, packet, size, out32, spf);
            assert(frames > 0 && (unsigned)frames <= spf);
            if (packed) {
                uint8_t samples[4096*6];
                omx_pack_s24le(samples, out32, frames);
                assert(fwrite(samples,6,frames,stdout) == (size_t)frames);
            } else {
                assert(fwrite(out32, 2 * sizeof(*out32), frames, stdout) == (size_t)frames);
            }
            count++;
            continue;
        }
        int frames = buffered_alac_decode(d, packet, size, out, spf);
        assert(frames > 0 && (unsigned)frames <= spf);
        if (!count++) {
            buffered_alac_reset(d);
            assert(buffered_alac_decode(d, packet, size, copy, spf) == frames);
            assert(!memcmp(out, copy, 2 * frames * sizeof(*out)));
        }
        assert(fwrite(out, 2 * sizeof(*out), frames, stdout) == (size_t)frames);
    }
    assert(count && !ferror(stdin));
    buffered_alac_free(d);
    return 0;
}
