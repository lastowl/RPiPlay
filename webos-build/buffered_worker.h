#ifndef RPIPLAY_BUFFERED_WORKER_H
#define RPIPLAY_BUFFERED_WORKER_H
#include "buffered_session.h"
#include "ptp.h"
#include "video_renderer.h"
#ifdef __cplusplus
extern "C" {
#endif
/* The control connection owns all borrowed objects until stop returns. */
void *buffered_worker_start(video_renderer_t *video, buffered_session_t *session, ptp_t *clock);
void buffered_worker_stop(void *worker);
#ifdef __cplusplus
}
#endif
#endif
