#ifndef RPIPLAY_SLIDESHOW_H
#define RPIPLAY_SLIDESHOW_H

#include "logger.h"
#include "video_control.h"

/* AirPlay 1 slideshow. The sender starts it, then the receiver asks for each
 * picture over a connection the sender opened with POST /reverse. One show at
 * a time. All calls are safe from any connection thread. */
typedef struct slideshow_s slideshow_t;

enum slideshow_link { SLIDESHOW_EVENTS, SLIDESHOW_ASSETS };

/* Display one JPEG. first: open the photo view. Otherwise replace the picture
 * only while this owner's is still on screen. Zero ends the show. */
typedef int (*slideshow_show_t)(void *cls, const video_owner_t *owner, int first,
                                const char *jpeg, int size);

slideshow_t *slideshow_init(logger_t *logger, slideshow_show_t show, void *cls);
void slideshow_destroy(slideshow_t *s);
/* Takes ownership of fd, also on failure. */
void slideshow_link(slideshow_t *s, const video_owner_t *owner, enum slideshow_link kind, int fd);
/* Start, or start again. seconds: time per picture. Zero on success. */
int slideshow_play(slideshow_t *s, const video_owner_t *owner, double seconds);
/* Nothing is displayed after this returns. NULL ends anyone's show. */
void slideshow_stop(slideshow_t *s, const video_owner_t *owner);
/* Tell the sender about its video: "loading", "playing", "paused" or "stopped",
 * with a reason ("ended") or NULL. Never waits. Zero if it has no connection. */
int slideshow_video_event(slideshow_t *s, const video_owner_t *owner, const char *state, const char *reason);
/* Someone else takes the screen. End this owner's show, tell them that their
 * category ("slideshow", "photo", "video") stopped, and close their reverse
 * connections. Never waits for the sender. */
void slideshow_evict(slideshow_t *s, const video_owner_t *owner, const char *category);

#endif
