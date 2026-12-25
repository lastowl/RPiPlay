#ifndef RPIPLAY_LIVE_AUDIO_H
#define RPIPLAY_LIVE_AUDIO_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Decode any format of live_format.h to interleaved stereo at out_rate
 * (44100 or 48000), mixing down or doubling channels. One per stream. */
typedef struct live_audio live_audio_t;

/* The most frames one packet can become. */
enum { LIVE_AUDIO_FRAMES = 4096*6 + 64 };

live_audio_t *live_audio_new(unsigned number, unsigned spf, unsigned out_rate);
void live_audio_free(live_audio_t *a);
/* Forget what came before a flush. The format of the stream stays known. */
void live_audio_reset(live_audio_t *a);
/* Frames written, 0 while the resampler fills, or -1 for a bad packet. */
int live_audio_decode(live_audio_t *a, const uint8_t *packet, size_t size, int16_t *out, size_t capacity);
/* The same as left-aligned 32-bit samples, for formats above 16 bits. */
int live_audio_decode_s32(live_audio_t *a, const uint8_t *packet, size_t size, int32_t *out, size_t capacity);

/* Frames by which the output trails the packet, known once one is decoded. */
unsigned live_audio_delay(const live_audio_t *a);

#ifdef __cplusplus
}
#endif
#endif
