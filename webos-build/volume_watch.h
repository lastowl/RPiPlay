#ifndef RPIPLAY_VOLUME_WATCH_H
#define RPIPLAY_VOLUME_WATCH_H
#ifdef __cplusplus
extern "C" {
#endif
struct music_remote;
/* Report TV volume and mute changes to a sender while it plays.
 * Root only. NULL when unavailable. Stop joins the worker, so the mailbox
 * is no longer used once it returns. */
void *volume_watch_start(struct music_remote *remote);
void volume_watch_stop(void *watch);
#ifdef __cplusplus
}
#endif
#endif
