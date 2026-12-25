#include "realtime_view.h"
#include "realtime_music.h"
#include "video_renderer_webos.h"
#include "volume_watch.h"
#include "music_remote.h"
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    video_renderer_t *video;
    void *music;
    pthread_t thread;
    int launched;
    pthread_mutex_t lock;
    music_view_t view;
    int playing, silent;
    enum audio_player_state player;
    uint64_t sink_written;
    void *volume;               /* TV volume watcher, DACP senders only */
} view_t;

static int clock_running(const view_t *v) {
    /* macOS system output reports caps=2 even while Spotify plays. Only
     * use this ambiguous value to hold the display when PCM agrees. */
    if (v->player == AUDIO_PLAYER_PAUSED) return 0;
    if (!v->silent) return 1;
    if (v->player == AUDIO_PLAYER_STOPPED) return 0;
    /* Legacy system output can omit both caps and track details. Hold
     * only its estimated clock during sustained digital silence. */
    return !(v->player == AUDIO_PLAYER_UNKNOWN && v->view.remote &&
             v->view.remote->legacy && !v->view.track.length_ms &&
             !v->view.track.metadata.fields);
}

/* Renderer polls while holding its own lock. Never enter the renderer
 * with the track lock held, including when stopping the session. */
static int snapshot(void *ctx, audio_metadata_t *track, int32_t *position, webos_art_t *art) {
    view_t *v = ctx;
    pthread_mutex_lock(&v->lock);
    music_view_snapshot(&v->view,track,position,art);
    if (art->copy) fprintf(stderr, "[realtime] serving artwork revision %u\n", art->version);
    int playing = v->playing && clock_running(v);
    pthread_mutex_unlock(&v->lock);
    return playing;
}

static void *launch(void *ctx) {
    view_t *v = ctx;
    int attached = webos_music_attach(v->video, v, snapshot);
    fprintf(stderr, "[realtime] Now Playing %s\n", attached ? "requested" : "unavailable");
    return NULL;
}

void realtime_view_bind_remote(void *ctx, struct music_remote *remote) {
    /* Called by the RTP thread before its first packet or UI launch. */
    view_t *v = ctx;
    v->view.remote = remote;
    /* A legacy sender learns the TV's volume through DACP, for as long as this
     * audio lasts. The event connection reports it to the others. */
    if (remote && remote->legacy && !v->volume) v->volume = volume_watch_start(remote);
}

void *realtime_view_open(video_renderer_t *video, int codec, unsigned rate, unsigned spf, unsigned bits) {
    view_t *v = calloc(1,sizeof(*v));
    if (!v) return NULL;
    if (pthread_mutex_init(&v->lock,NULL)) { free(v); return NULL; }
    v->music = realtime_music_open_codec(codec,rate,spf,bits);
    if (!v->music) {
        pthread_mutex_destroy(&v->lock);
        free(v);
        return NULL;
    }
    v->view.rate = rate;
    v->video = video;
    return v;
}

void realtime_view_reserve(void *ctx, unsigned frames) {
    realtime_music_reserve(((view_t *)ctx)->music, frames);
}

void realtime_view_coverart(void *ctx, const void *data, size_t size) {
    view_t *v = ctx;
    pthread_mutex_lock(&v->lock);
    music_view_art(&v->view,data,size);
    pthread_mutex_unlock(&v->lock);
}

void realtime_view_metadata(void *ctx, const void *data, size_t size) {
    view_t *v = ctx;
    audio_metadata_t next;
    enum audio_player_state state;
    if (!audio_metadata_parse_state(data,size,&next,&state)) return;
    pthread_mutex_lock(&v->lock);
    int changed = next.fields && music_view_metadata(&v->view,&next);
    if (state != AUDIO_PLAYER_UNKNOWN || changed) {
#ifdef RPIPLAY_MUSIC_TEST
        if (state != v->player) fprintf(stderr, "[realtime] player state=%d\n", state);
#endif
        v->player = state;
    }
    pthread_mutex_unlock(&v->lock);
}

void realtime_view_progress(void *ctx, const uint32_t ticks[3]) {
    view_t *v = ctx;
    if (!ticks) return;
    uint32_t normalized[3] = { ticks[0], ticks[1], ticks[2] };
    /* Senders may report the playout cursor just before the track starts. */
    if (ticks[0] - ticks[1] < 3u * v->view.rate) normalized[1] = ticks[0];
    pthread_mutex_lock(&v->lock);
    audio_track_t candidate = v->view.track;
    audio_track_progress(&candidate, v->view.rate, normalized);
    if (candidate.length_ms) {
        if (!v->view.track.length_ms) fprintf(stderr, "[realtime] sender progress anchored\n");
        v->view.track = candidate;
        v->view.anchor = v->view.written;
    }
    pthread_mutex_unlock(&v->lock);
}

void realtime_view_packet(void *ctx, const uint8_t *data, size_t size) {
    view_t *v = ctx;
    realtime_music_packet(v->music,data,size);
}

void realtime_view_packet_at(void *ctx, const uint8_t *data, size_t size, uint32_t rtp) {
    realtime_music_packet_at(((view_t *)ctx)->music,data,size,rtp);
}

void realtime_view_clock(void *ctx, uint32_t rtp, int64_t due_ns) {
    realtime_music_clock(((view_t *)ctx)->music,rtp,due_ns);
}

void realtime_view_tick(void *ctx) {
    view_t *v = ctx;
    realtime_music_tick(v->music);
    int playing = realtime_music_playing(v->music);
    pthread_mutex_lock(&v->lock);
    v->playing = playing;
    int silent = realtime_music_silent(v->music);
#ifdef RPIPLAY_MUSIC_TEST
    if (silent != v->silent)
        fprintf(stderr, "[realtime] digital silence=%d state=%d\n", silent, v->player);
#endif
    v->silent = silent;
    /* macOS keeps sending system audio when the foreground app pauses.
     * Drain it normally but do not add those samples to the track clock. */
    uint64_t total = realtime_music_written(v->music);
    if (clock_running(v) && total >= v->sink_written)
        v->view.written += total - v->sink_written;
    v->sink_written = total;
    pthread_mutex_unlock(&v->lock);
    if (playing && v->video && !v->launched) {
        if (!pthread_create(&v->thread,NULL,launch,v)) v->launched = 1;
        else v->video = NULL;
    }
}

void realtime_view_flush(void *ctx) {
    view_t *v = ctx;
    realtime_music_flush(v->music);
    pthread_mutex_lock(&v->lock);
    v->playing = 0;
    /* Keep the last position until new progress or a track change. */
    pthread_mutex_unlock(&v->lock);
}

void realtime_view_close(void *ctx) {
    view_t *v = ctx;
    if (!v) return;
    volume_watch_stop(v->volume);
    realtime_music_close(v->music);
    if (v->launched) {
        pthread_join(v->thread,NULL);
        webos_music_detach(v->video,v);
    }
    free(v->view.cover);
    pthread_mutex_destroy(&v->lock);
    free(v);
}
