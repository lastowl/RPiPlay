#ifndef RPIPLAY_BUFFERED_PLAYER_H
#define RPIPLAY_BUFFERED_PLAYER_H
#include "buffered_session.h"
#include "buffered_output.h"
#ifdef __cplusplus
extern "C" {
#endif

/* The media worker owns this player and pumps its borrowed session.
 * Supply the control snapshot used to calculate the write deadline.
 * A control change while decoding returns UNSYNCED without pulling PCM.
 * BUFFERED_OUTPUT_ERROR is terminal. Free before closing the session. */
typedef struct buffered_player buffered_player_t;
buffered_player_t *buffered_player_new(buffered_session_t *session);
/* Both can change during a read that returns UNSYNCED, when the sender changes
 * format. Open a matching output before reading again. */
unsigned buffered_player_rate(buffered_player_t *player);
/* Supply capacity_frames of stereo S32 if true, S16 otherwise. */
int buffered_player_s32(const buffered_player_t *player);
buffered_playout_t buffered_player_read(buffered_player_t *player,
    const buffered_anchor_t *expected, uint64_t expected_generation, uint64_t now_ns,
    void *dst, size_t capacity_frames);
void buffered_player_free(buffered_player_t *player);

#ifdef __cplusplus
}
#endif
#endif
