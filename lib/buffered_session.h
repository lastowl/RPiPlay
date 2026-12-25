#ifndef RPIPLAY_BUFFERED_SESSION_H
#define RPIPLAY_BUFFERED_SESSION_H

#include <plist/plist.h>
#include "buffered_audio.h"
#include "buffered_control.h"
#include "music_view.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The control connection owns the session. A single media worker pumps
 * input and consumes frames. Stop and join it before closing the session. */
typedef struct buffered_session buffered_session_t;

enum buffered_io {
    BUFFERED_WAIT, BUFFERED_RECEIVED, BUFFERED_DRAIN, BUFFERED_EOF,
    BUFFERED_TRUNCATED, BUFFERED_INVALID, BUFFERED_IO_ERROR
};

/* Takes a type 103 dictionary from an authenticated SETUP. Both addresses
 * are raw network-order bytes from the same RTSP connection. Caller owns
 * the returned response dictionary and appends it only after sink startup. */
buffered_session_t *buffered_session_open(plist_t stream, const uint8_t *local,
    const uint8_t *peer, int address_size, plist_t *response);
unsigned buffered_session_spf(const buffered_session_t *s);
/* Bind once, before starting the renderer. */
void buffered_session_bind_remote(buffered_session_t *s, music_remote_t *remote);
/* Changes on immediate flush or discard at a deferred flush boundary. */
int buffered_session_peek(buffered_session_t *s, const buffered_frame_t **frame,
                          buffered_anchor_t *anchor, uint64_t *generation);
uint64_t buffered_session_format(const buffered_session_t *s);
uint64_t buffered_session_id(const buffered_session_t *s);
/* Control thread updates. Merge partial DMAP updates for the same track. */
enum buffered_control_result buffered_session_command(buffered_session_t *s,
    const char *method, const void *data, size_t size);
int buffered_session_metadata(buffered_session_t *s, const void *data, size_t size);
void buffered_session_coverart(buffered_session_t *s, const void *data, size_t size);
/* Local attenuation for a grouped stream. Zero dB is unity, -144 mute. */
void buffered_session_set_volume(buffered_session_t *session, float db);
float buffered_session_volume(buffered_session_t *session);

/* Media worker reports only frames successfully written to the sink. */
void buffered_session_written(buffered_session_t *s, size_t frames);
/* UI snapshot with advancing progress and optional caller-owned art copy. */
int buffered_session_view(buffered_session_t *s, audio_metadata_t *track, int32_t *position_ms,
                          music_art_t *art);
/* Parse one progress line from text/parameters. 1 = start/current/end RTP
 * ticks, 0 = absent, -1 = malformed or duplicate. NULL ticks clear progress. */
int audio_progress_parse(const char *data, size_t size, uint32_t ticks[3]);
void buffered_session_progress(buffered_session_t *s, const uint32_t ticks[3]);
/* Return playing state, metadata and last sender position (-1 if absent)
 * from the same snapshot. Pass NULL to skip the position. */
int buffered_session_track(buffered_session_t *s, audio_metadata_t *track, int32_t *position_ms);
/* Media thread only. Apply queued flushes even while paused. Returns 1
 * and a borrowed frame until pop, 0 while waiting, -1 for ambiguous order.
 * A ready frame still needs scheduling against the returned anchor. */
int buffered_session_front(buffered_session_t *s, const buffered_frame_t **frame,
                           buffered_anchor_t *anchor);
void buffered_session_pop(buffered_session_t *s);
/* Publish completion only after the worker has given up its output.
 * The control thread still owns the join and session cleanup. */
void buffered_session_worker_finished(buffered_session_t *s);
int buffered_session_can_replace(buffered_session_t *s);
/* Worker thread only. Unlike peek, includes paused and unanchored data. */
int buffered_session_drained(buffered_session_t *s);
/* Bounded poll, including while waiting for the sender. Drain the queue
 * before re-entering after BUFFERED_DRAIN. Terminal states are sticky. */
enum buffered_io buffered_session_pump(buffered_session_t *s, int timeout_ms);
void buffered_session_close(buffered_session_t *s);
#ifdef __cplusplus
}
#endif
#endif
