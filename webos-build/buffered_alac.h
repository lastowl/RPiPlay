#ifndef RPIPLAY_BUFFERED_ALAC_H
#define RPIPLAY_BUFFERED_ALAC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct buffered_alac buffered_alac_t;

/* One stream per instance. Stereo 16/24-bit ALAC, 44100 or 48000 Hz.
 * Supply the negotiated maximum number of frames per packet (1..4096).
 * The default Rice parameters are 40, 10, 14. */
buffered_alac_t *buffered_alac_new(unsigned rate, unsigned channels, unsigned bits,
                                    unsigned frames_per_packet);
void buffered_alac_free(buffered_alac_t *decoder);
void buffered_alac_reset(buffered_alac_t *decoder);

/* One authenticated raw access unit. Returns stereo frames written at
 * source rate as interleaved native signed S16, or -1 on error. For
 * 24-bit audio this entry point retains only the high 16 bits. */
int buffered_alac_decode(buffered_alac_t *decoder, const uint8_t *packet,
                         size_t size, int16_t *out, size_t capacity_frames);

/* Same contract with native interleaved S32 output. All source bits
 * are preserved, left-aligned with 8 or 16 low bits of zero padding. */
int buffered_alac_decode_s32(buffered_alac_t *decoder, const uint8_t *packet,
                             size_t size, int32_t *out, size_t capacity_frames);

#ifdef __cplusplus
}
#endif
#endif
