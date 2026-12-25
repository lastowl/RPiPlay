#ifndef RPIPLAY_BUFFERED_SINK_H
#define RPIPLAY_BUFFERED_SINK_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Single media worker. Open starts an asynchronous connection to the
 * existing PulseAudio server. Poll frequently, including during pause. */
typedef struct buffered_sink buffered_sink_t;
buffered_sink_t *buffered_sink_open(unsigned rate);
#ifdef RPIPLAY_OMX_AUDIO
/* A request for 24 bits falls back to 16 if the TV refuses it. */
buffered_sink_t *buffered_sink_open_omx(unsigned rate, int wide, unsigned bits);
#endif
/* Native interleaved stereo S32. Left-align 24-bit samples in each word.
 * PulseAudio may convert the stream to the server's output format. */
buffered_sink_t *buffered_sink_open_s32(unsigned rate);
/* 1 ready (capacity can be zero), 0 connecting/flushing/awaiting timing,
 * -1 failed. Latency includes queued audio. Both outputs required. */
int buffered_sink_poll(buffered_sink_t *s, size_t *capacity_frames, uint64_t *latency_ns);
/* Native stereo S16. Each successful write consumes the last poll's
 * allowance. Poll again before writing more. Returns 0 or -1. */
int buffered_sink_write(buffered_sink_t *s, const int16_t *pcm, size_t frames);
/* Same contract as buffered_sink_write, for sinks opened with _open_s32.
 * Using a mismatched write function fails without consuming the allowance. */
int buffered_sink_write_s32(buffered_sink_t *s, const int32_t *pcm, size_t frames);
/* Discard queued audio asynchronously. Returns 0 or -1. */
int buffered_sink_flush(buffered_sink_t *s);
/* Abandon pending operations and audio without draining. */
void buffered_sink_close(buffered_sink_t *s);

#ifdef __cplusplus
}
#endif
#endif
