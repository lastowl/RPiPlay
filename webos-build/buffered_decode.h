#ifndef RPIPLAY_BUFFERED_DECODE_H
#define RPIPLAY_BUFFERED_DECODE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Internal formats only. The caller must map the negotiated wire format.
 * S24 is signed packed PCM, three bytes per sample. AAC-LC uses a single
 * raw MPEG-4 access unit per packet with 1024 samples per channel. */
enum buffered_codec {
    BUFFERED_S16LE, BUFFERED_S16BE, BUFFERED_S24LE, BUFFERED_S24BE,
    BUFFERED_AAC_LC
};
typedef struct buffered_decoder buffered_decoder_t;

/* One decoder per stream. Call serially. Stereo at 44100 or 48000 Hz. */
buffered_decoder_t *buffered_decoder_new(enum buffered_codec codec, unsigned rate,
                                          unsigned channels);
void buffered_decoder_free(buffered_decoder_t *decoder);
/* Discard codec history after a seek or flush. Zero on success, -1 on error. */
int buffered_decoder_reset(buffered_decoder_t *decoder);
/* Native signed 16-bit interleaved stereo at the original rate. Capacity
 * and return value are in stereo frames, each occupying two int16_t values.
 * Discard output on -1. Reset after a corrupt AAC packet before resuming. */
int buffered_decoder_decode(buffered_decoder_t *decoder, const uint8_t *packet,
                            size_t size, int16_t *out, size_t capacity_frames);
/* Additional decoder delay in sample frames, valid after successful decode. */
unsigned buffered_decoder_delay(const buffered_decoder_t *decoder);

#ifdef __cplusplus
}
#endif
#endif
