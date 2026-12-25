#ifndef RPIPLAY_VIDEO_RENDERER_WEBOS_H
#define RPIPLAY_VIDEO_RENDERER_WEBOS_H

#include "video_renderer.h"
#include "buffered_session.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Borrow owner until detach. Snapshot runs under the renderer lock and
 * returns the playing flag. Set position_ms to -1 when unknown. Do not
 * re-enter the renderer or hold the snapshot's own lock during detach.
 * A new music owner can replace music, never video, photos or mirroring. */
typedef music_art_t webos_art_t;

typedef int (*webos_music_snapshot_t)(void *owner, audio_metadata_t *track,
                                     int32_t *position_ms, webos_art_t *art);
int webos_music_attach(video_renderer_t *r, void *owner, webos_music_snapshot_t snapshot);
void webos_music_detach(video_renderer_t *r, void *owner);

/* Buffered-session adapters. Stop before closing the session. */
int webos_music_start(video_renderer_t *r, buffered_session_t *owner);
void webos_music_stop(video_renderer_t *r, buffered_session_t *owner);

#ifdef __cplusplus
}
#endif
#endif
