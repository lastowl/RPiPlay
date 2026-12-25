/* For tests that never open an AAC stream, so they need not build FDK. */
#include "buffered_decode.h"

buffered_decoder_t *buffered_decoder_new(enum buffered_codec codec, unsigned rate, unsigned channels) {
    (void)codec; (void)rate; (void)channels;
    return 0;
}
void buffered_decoder_free(buffered_decoder_t *d) { (void)d; }
int buffered_decoder_reset(buffered_decoder_t *d) { (void)d; return -1; }
int buffered_decoder_decode(buffered_decoder_t *d, const uint8_t *packet, size_t size,
                            int16_t *out, size_t frames) {
    (void)d; (void)packet; (void)size; (void)out; (void)frames;
    return -1;
}
unsigned buffered_decoder_delay(const buffered_decoder_t *d) { (void)d; return 0; }

#include "live_audio.h"
live_audio_t *live_audio_new(unsigned number, unsigned spf, unsigned out_rate) {
    (void)number; (void)spf; (void)out_rate;
    return NULL;
}
void live_audio_free(live_audio_t *a) { (void)a; }
void live_audio_reset(live_audio_t *a) { (void)a; }
int live_audio_decode(live_audio_t *a, const uint8_t *p, size_t n, int16_t *out, size_t c) {
    (void)a; (void)p; (void)n; (void)out; (void)c;
    return -1;
}
int live_audio_decode_s32(live_audio_t *a, const uint8_t *p, size_t n, int32_t *out, size_t c) {
    (void)a; (void)p; (void)n; (void)out; (void)c;
    return -1;
}
unsigned live_audio_delay(const live_audio_t *a) { (void)a; return 0; }
