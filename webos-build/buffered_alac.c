#include "buffered_alac.h"
#include <libavcodec/avcodec.h>
#include <libavutil/intreadwrite.h>
#include <stdlib.h>
#include <string.h>

struct buffered_alac {
    AVCodecContext *ctx;
    AVFrame *frame;
    AVPacket *packet;
    int rate, bits, frames;
};

void buffered_alac_free(buffered_alac_t *d) {
    if (!d) return;
    avcodec_free_context(&d->ctx);
    av_frame_free(&d->frame);
    av_packet_free(&d->packet);
    free(d);
}

void buffered_alac_reset(buffered_alac_t *d) {
    if (!d) return;
    avcodec_flush_buffers(d->ctx);
    av_packet_unref(d->packet);
    av_frame_unref(d->frame);
}

buffered_alac_t *buffered_alac_new(unsigned rate, unsigned channels, unsigned bits,
                                    unsigned frames_per_packet) {
    int supported_rate = rate == 44100 || rate == 48000;
#ifdef RPIPLAY_ALAC_LAB
    /* Decoder-only tests. No 96 kHz AirPlay offer or production output. */
    supported_rate |= rate == 96000;
#endif
    if (channels != 2 || !supported_rate ||
        (bits != 16 && bits != 24) || !frames_per_packet || frames_per_packet > 4096)
        return NULL;
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_ALAC);
    if (!codec) return NULL;
    buffered_alac_t *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->rate = (int)rate;
    d->bits = (int)bits;
    d->frames = (int)frames_per_packet;
    d->ctx = avcodec_alloc_context3(codec);
    d->frame = av_frame_alloc();
    d->packet = av_packet_alloc();
    if (!d->ctx || !d->frame || !d->packet) goto fail;

    /* Raw access units lack a container. Build a 12-byte ALAC atom
     * header followed by the 24-byte ALACSpecificConfig. */
    d->ctx->extradata_size = 36;
    uint8_t *cfg = av_mallocz(36 + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!cfg) goto fail;
    d->ctx->extradata = cfg;
    AV_WB32(cfg, 36);
    memcpy(cfg + 4, "alac", 4);
    AV_WB32(cfg + 12, frames_per_packet);
    cfg[17] = (uint8_t)bits;
    cfg[18] = 40;
    cfg[19] = 10;
    cfg[20] = 14;
    cfg[21] = 2;
    AV_WB32(cfg + 32, rate);
    d->ctx->thread_count = 1;
    d->ctx->err_recognition = AV_EF_EXPLODE;
    if (avcodec_open2(d->ctx, codec, NULL) < 0) goto fail;
    return d;

fail:
    buffered_alac_free(d);
    return NULL;
}

static int decode(buffered_alac_t *d, const uint8_t *packet, size_t size,
                  int16_t *out, int32_t *wide, size_t capacity_frames) {
    if (!d || !packet || !size || size > UINT16_MAX || (!out && !wide) || !capacity_frames)
        return -1;

    /* The transport queue has no FFmpeg input padding. */
    if (av_new_packet(d->packet, (int)size) < 0) return -1;
    memcpy(d->packet->data, packet, size);
    int ret = avcodec_send_packet(d->ctx, d->packet);
    av_packet_unref(d->packet);
    AVFrame *f = d->frame;
    if (ret < 0 || avcodec_receive_frame(d->ctx, f) < 0 ||
        f->sample_rate != d->rate || f->ch_layout.nb_channels != 2 ||
        f->nb_samples <= 0 || f->nb_samples > d->frames ||
        (size_t)f->nb_samples > capacity_frames ||
        f->format != (d->bits == 16 ? AV_SAMPLE_FMT_S16P : AV_SAMPLE_FMT_S32P) ||
        !f->data[0] || !f->data[1] || (f->flags & AV_FRAME_FLAG_CORRUPT)) {
        buffered_alac_reset(d);
        return -1;
    }
    int frames = f->nb_samples;
    for (int c = 0; c < 2; c++) {
        if (d->bits == 16) {
            const int16_t *src = (const int16_t *)f->data[c];
            if (wide) {
                for (int i = 0; i < frames; i++) wide[2*i+c] = (int32_t)src[i] * 65536;
            } else {
                for (int i = 0; i < frames; i++) out[2*i+c] = src[i];
            }
        } else if (wide) {
            /* S32P already stores the 24 significant bits left-aligned. */
            const int32_t *src = (const int32_t *)f->data[c];
            for (int i = 0; i < frames; i++) wide[2*i+c] = src[i];
        } else {
            const uint32_t *src = (const uint32_t *)f->data[c];
            for (int i = 0; i < frames; i++) {
                int value = src[i] >> 16;
                out[2*i+c] = (int16_t)(value >= 32768 ? value - 65536 : value);
            }
        }
    }
    av_frame_unref(f);
    return frames;
}

int buffered_alac_decode(buffered_alac_t *d, const uint8_t *packet,
                         size_t size, int16_t *out, size_t capacity_frames) {
    return decode(d, packet, size, out, NULL, capacity_frames);
}

int buffered_alac_decode_s32(buffered_alac_t *d, const uint8_t *packet,
                             size_t size, int32_t *out, size_t capacity_frames) {
    return decode(d, packet, size, NULL, out, capacity_frames);
}
