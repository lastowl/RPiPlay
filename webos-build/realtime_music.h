#ifndef RPIPLAY_REALTIME_MUSIC_H
#define RPIPLAY_REALTIME_MUSIC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Single RTP thread. Type 96, ct=2: 44100 or 48000 Hz stereo ALAC, spf=352.
 * Feed authenticated, decrypted access units in playback order. Opening
 * the sink is asynchronous. Tick about every 2 ms even without packets. */
void *realtime_music_open_bits(unsigned rate, unsigned spf, unsigned bits);
/* codec is RAOP_MUSIC_*. PCM is big-endian 16-bit, spf=352. AAC-LC is
 * 16-bit, spf=1024, with or without the 4-byte RFC 3640 header. */
void *realtime_music_open_codec(int codec, unsigned rate, unsigned spf, unsigned bits);
/* Default to the original 16-bit path. */
void *realtime_music_open(unsigned rate, unsigned spf);
/* Before the first packet: queue at least this many frames. */
void realtime_music_reserve(void *ctx, unsigned frames);
void realtime_music_packet(void *ctx, const uint8_t *data, size_t size);
/* Classic RAOP: the packet's RTP time, and the time the sender wants a frame
 * heard (CLOCK_MONOTONIC). Frames then wait for their time, less the audio
 * output delay. Without a clock they play as they arrive, like _packet. */
void realtime_music_packet_at(void *ctx, const uint8_t *data, size_t size, uint32_t rtp);
void realtime_music_clock(void *ctx, uint32_t rtp, int64_t due_ns);
void realtime_music_tick(void *ctx);
uint64_t realtime_music_written(void *ctx);
/* At least half a second of digital silence at the PCM sink. */
int realtime_music_silent(void *ctx);
int realtime_music_playing(void *ctx);
void realtime_music_flush(void *ctx);
void realtime_music_close(void *ctx);

#ifdef __cplusplus
}
#endif
#endif
