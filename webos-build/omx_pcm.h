#ifndef RPIPLAY_OMX_PCM_H
#define RPIPLAY_OMX_PCM_H
#include <stdint.h>
#include <stddef.h>

/* The ALAC decoder puts 24 significant bits at the top of each S32 word.
 * OpenMAX S24LE takes three consecutive bytes per channel, without padding. */
static inline void omx_pack_s24le(uint8_t *dst, const int32_t *pcm, size_t frames) {
    for (size_t i = 0; i < frames * 2; i++) {
        uint32_t word = (uint32_t)pcm[i];
        *dst++ = (uint8_t)(word >> 8);
        *dst++ = (uint8_t)(word >> 16);
        *dst++ = (uint8_t)(word >> 24);
    }
}
#endif
