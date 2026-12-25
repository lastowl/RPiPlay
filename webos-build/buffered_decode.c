#include "buffered_decode.h"
#include "aacdecoder_lib.h"
#include <stdlib.h>

enum { LC_FRAMES = 1024 };
struct buffered_decoder {
    enum buffered_codec codec;
    unsigned rate;
    HANDLE_AACDECODER aac;
    unsigned delay;
};

int buffered_decoder_reset(buffered_decoder_t *d) {
    if (!d) return -1;
    d->delay = 0;
    if (d->codec != BUFFERED_AAC_LC) return 0;
    if (d->aac) aacDecoder_Close(d->aac);
    d->aac = aacDecoder_Open(TT_MP4_RAW, 1);
    if (!d->aac) return -1;

    /* AudioSpecificConfig: AAC-LC, frequency index 4 or 3, two channels,
     * frameLengthFlag=0. SBR and implicit channel changes are unsupported. */
    UCHAR asc[2] = {0x12, 0x10};
    if (d->rate == 48000) {
        asc[0] = 0x11;
        asc[1] = 0x90;
    }
    UCHAR *config = asc;
    UINT n = sizeof(asc);
    if (aacDecoder_ConfigRaw(d->aac, &config, &n) != AAC_DEC_OK) {
        aacDecoder_Close(d->aac);
        d->aac = NULL;
        return -1;
    }
    return 0;
}

buffered_decoder_t *buffered_decoder_new(enum buffered_codec codec, unsigned rate,
                                          unsigned channels) {
    if ((unsigned)codec > BUFFERED_AAC_LC || channels != 2 ||
        (rate != 44100 && rate != 48000)) return NULL;
    buffered_decoder_t *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->rate = rate;
    d->codec = codec;
    if (buffered_decoder_reset(d)) {
        free(d);
        return NULL;
    }
    return d;
}

void buffered_decoder_free(buffered_decoder_t *d) {
    if (!d) return;
    if (d->aac) aacDecoder_Close(d->aac);
    free(d);
}

unsigned buffered_decoder_delay(const buffered_decoder_t *d) {
    return d ? d->delay : 0;
}

int buffered_decoder_decode(buffered_decoder_t *d, const uint8_t *packet,
                            size_t size, int16_t *out, size_t capacity_frames) {
    if (!d || !packet || !size || size > UINT16_MAX || !out) return -1;
    if (d->codec == BUFFERED_AAC_LC) {
        if (!d->aac || capacity_frames < LC_FRAMES) return -1;
        /* FDK's Fill API takes a mutable pointer but only reads the input. */
        UCHAR *p = (UCHAR *)packet;
        UINT n = (UINT)size, left = n;
        if (aacDecoder_Fill(d->aac, &p, &n, &left) != AAC_DEC_OK || left != 0 ||
            aacDecoder_DecodeFrame(d->aac, out, 2 * LC_FRAMES, 0) != AAC_DEC_OK)
            return -1;
        const CStreamInfo *info = aacDecoder_GetStreamInfo(d->aac);
        if (!info || info->sampleRate != (int)d->rate || info->numChannels != 2 ||
            info->frameSize != LC_FRAMES || info->aot != AOT_AAC_LC) return -1;
        d->delay = info->outputDelay;
        return LC_FRAMES;
    }

    int little = d->codec == BUFFERED_S16LE || d->codec == BUFFERED_S24LE;
    size_t width = d->codec == BUFFERED_S24LE || d->codec == BUFFERED_S24BE ? 3 : 2;
    size_t frames = size / (2 * width);
    if (size % (2 * width) || frames > capacity_frames) return -1;
    /* Keep the most significant 16 bits, matching webOS's existing PCM ring. */
    for (size_t i = 0; i < 2 * frames; i++, packet += width) {
        int hi = packet[little ? width-1 : 0], lo = packet[little ? width-2 : 1];
        out[i] = (int16_t)((hi >= 128 ? hi - 256 : hi) * 256 + lo);
    }
    return (int)frames;
}
