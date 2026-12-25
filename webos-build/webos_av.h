/*
 * Shared between the webOS video and audio renderers: audio is muxed into the
 * video renderer's MPEG-TS stream so the TV's Miracast pipeline plays both.
 */
#ifndef WEBOS_AV_H
#define WEBOS_AV_H

#include "video_renderer.h"

#define WEBOS_AUDIO_RATE 44100
#define WEBOS_AAC_BITRATE 192000
#define WEBOS_AUDIO_CHANNELS 2

/* Push one ADTS AAC-LC frame. Dropped unless a mirroring session is streaming. */
void video_renderer_webos_push_audio(video_renderer_t *renderer, const unsigned char *adts, int len);

/* Forget the session's volume reference (the next iOS volume is the new baseline). */
void audio_renderer_webos_session_end(void);

/*
 * One luna bus call (webos_bus.c): luna-send when rooted, or through the app's
 * JS service when it started rpiplay with RPIPLAY_BUS_FD (no root). The first
 * line of the reply goes in out. Returns 1 when a reply came.
 */
int webos_bus_call(const char *uri, const char *payload, char *out, int out_len, int timeout_ms);

/* The TV reports this volume. 1: tell the sender *db, 0: it knows, -1: retry. */
int webos_volume_changed(int volume, int muted, float *db);

/* 1 when rpiplay runs under the app's service, without root. */
int webos_bus_helper(void);

#endif
