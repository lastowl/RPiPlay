#ifndef RPIPLAY_BUFFERED_AUDIO_H
#define RPIPLAY_BUFFERED_AUDIO_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One reader per encrypted type 103 TCP stream. Caller serializes access.
 * The caller supplies the negotiated stream key, never the pairing secret. */
typedef struct buffered_audio buffered_audio_t;
typedef struct {
    uint32_t sequence; /* low 24 bits, supplied by sender outside the AAD */
    uint32_t timestamp, ssrc;
    size_t size;
    const uint8_t *payload;
} buffered_frame_t;

enum buffered_result {
    BUFFERED_OK, BUFFERED_FULL, BUFFERED_FORMAT, BUFFERED_AUTH, BUFFERED_MEMORY
};

/* max_bytes limits queued payload, in addition to the record count limit.
 * Reserve room for any single 16-bit length-prefixed record. */
buffered_audio_t *buffered_audio_new(const uint8_t key[32], size_t max_bytes, size_t max_frames);
void buffered_audio_free(buffered_audio_t *stream);
/* FULL means drain at least one queued frame then retry the unconsumed
 * suffix (possibly empty). Other failures are terminal for this stream. */
enum buffered_result buffered_audio_feed(buffered_audio_t *stream, const uint8_t *data,
                                         size_t size, size_t *consumed);
int buffered_audio_complete(const buffered_audio_t *stream);
/* Borrowed until pop, clear or free. */
const buffered_frame_t *buffered_audio_front(const buffered_audio_t *stream);
void buffered_audio_pop(buffered_audio_t *stream);
/* Clears queued audio only. Preserves partial TCP framing. */
void buffered_audio_clear(buffered_audio_t *stream);
#ifdef __cplusplus
}
#endif
#endif
