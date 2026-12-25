#ifndef RPIPLAY_AUDIO_METADATA_H
#define RPIPLAY_AUDIO_METADATA_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AUDIO_METADATA_MAX_BYTES 65536u
#define AUDIO_METADATA_MAX_DEPTH 8u
#define AUDIO_METADATA_TEXT_SIZE 256u

enum audio_metadata_field {
    AUDIO_METADATA_TITLE    = 1u << 0,
    AUDIO_METADATA_ARTIST   = 1u << 1,
    AUDIO_METADATA_ALBUM    = 1u << 2,
    AUDIO_METADATA_DURATION = 1u << 3
};

typedef struct {
    char title[AUDIO_METADATA_TEXT_SIZE];
    char artist[AUDIO_METADATA_TEXT_SIZE];
    char album[AUDIO_METADATA_TEXT_SIZE];
    uint32_t duration_ms;
    unsigned fields;     /* Present fields, including explicit empty strings and zero. */
    unsigned truncated;  /* Text shortened at a UTF-8 character boundary. */
} audio_metadata_t;

/* Decode a single application/x-dmap-tagged track update. The caller owns
 * the result, which contains no pointers into the request. A valid update
 * returns 1. Empty and unknown-only updates have fields == 0. Repeated
 * fields use the last value. Invalid lengths, UTF-8, embedded NULs, and
 * limit violations return 0 with a cleared result. */
int audio_metadata_parse(const void *buffer, size_t size, audio_metadata_t *out);

/* DMAP caps describes the current player, independently of track fields. */
enum audio_player_state {
    AUDIO_PLAYER_UNKNOWN = 0, AUDIO_PLAYER_STOPPED = 2,
    AUDIO_PLAYER_PAUSED = 3, AUDIO_PLAYER_PLAYING = 4
};
int audio_metadata_parse_state(const void *buffer, size_t size, audio_metadata_t *out,
                               enum audio_player_state *state);

/* Diagnostic field names only. Up to 32 four-character tags, with a
 * trailing + on overflow. No values, separators in tags or control bytes. */
#define AUDIO_TAG_LIST_SIZE 161
int audio_metadata_tags(const void *buffer, size_t size, char tags[AUDIO_TAG_LIST_SIZE]);

/* Zero-initialize per stream. The caller serializes updates and snapshots. */
typedef struct {
    audio_metadata_t metadata;
    uint32_t elapsed_ms, length_ms; /* zero length means no valid progress */
} audio_track_t;

/* Return 1 after replacing metadata. Invalid or unknown-only DMAP leaves
 * the previous state unchanged. A different track clears old progress. */
int audio_track_metadata(audio_track_t *t, const void *data, size_t size);
/* Supply the RTP sample rate and start/current/end ticks. NULL clears progress. */
void audio_track_progress(audio_track_t *t, unsigned rate, const uint32_t ticks[3]);
/* Copy metadata with duration fallback. Optional position is -1 when absent. */
void audio_track_snapshot(const audio_track_t *t, audio_metadata_t *track, int32_t *position);

#ifdef __cplusplus
}
#endif
#endif
