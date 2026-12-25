#ifndef RPIPLAY_MUSIC_DACP_H
#define RPIPLAY_MUSIC_DACP_H

#include "music_remote.h"

/* Owned by a single RTSP connection. Never persist or log the header pair.
 * Stop after the audio renderer has released its borrowed mailbox. */
typedef struct {
    music_remote_t mailbox;
    char id[17], active[11];
    unsigned char local[16], peer[16];  /* see netaddr.h */
    int length;                         /* of both, 4 or 16 */
    thread_handle_t worker;
    int started, stopping;
} music_dacp_t;

void music_dacp_headers(music_dacp_t *d, const char *id, const char *active);
music_remote_t *music_dacp_start(music_dacp_t *d, const unsigned char *local,
                                const unsigned char *peer, int length);
void music_dacp_stop(music_dacp_t *d);
#endif
