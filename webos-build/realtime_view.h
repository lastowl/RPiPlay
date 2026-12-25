#ifndef RPIPLAY_REALTIME_VIEW_H
#define RPIPLAY_REALTIME_VIEW_H
#include "video_renderer.h"
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
void *realtime_view_open(video_renderer_t *video, int codec, unsigned rate, unsigned spf, unsigned bits);
struct music_remote;
void realtime_view_bind_remote(void *ctx, struct music_remote *remote);
void realtime_view_reserve(void *ctx, unsigned frames);
void realtime_view_coverart(void *ctx, const void *data, size_t size);
void realtime_view_metadata(void *ctx, const void *data, size_t size);
void realtime_view_progress(void *ctx, const uint32_t ticks[3]);
void realtime_view_packet(void *ctx, const uint8_t *data, size_t size);
void realtime_view_packet_at(void *ctx, const uint8_t *data, size_t size, uint32_t rtp);
void realtime_view_clock(void *ctx, uint32_t rtp, int64_t due_ns);
void realtime_view_tick(void *ctx);
void realtime_view_flush(void *ctx);
void realtime_view_close(void *ctx);
#ifdef __cplusplus
}
#endif
#endif
