#ifndef RPIPLAY_MUSIC_VIEW_H
#define RPIPLAY_MUSIC_VIEW_H

#include "audio_metadata.h"
#include "music_remote.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* A sender that skips gives the picture some ms before the name it is for. */
#define MUSIC_ART_EARLY_MS 2000

/* Shared Now Playing state. The enclosing session serializes access.
 * Never lend artwork across unlock. A matching request owns its copy. */
typedef struct {
    int estimated;
    music_remote_t *remote; /* borrowed until the renderer drops its owner lock */
    uint32_t requested, version;
    unsigned char *copy;
    size_t size;
    const char *mime;
} music_art_t;

typedef struct {
    audio_track_t track;
    music_remote_t *remote;
    uint64_t written, anchor;
    unsigned rate;
    uint8_t *cover;
    size_t cover_size;
    int cover_hidden;
    uint64_t cover_at;  /* ms, when the sender last gave it */
    uint32_t revision;
    const char *mime;
} music_view_t;

static inline uint64_t music_view_now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

static inline void music_view_art(music_view_t *v, const void *data, size_t size) {
    const char *mime = NULL;
    if (data && size <= 4u*1024*1024) {
        if (size >= 3 && !memcmp(data,"\xff\xd8\xff",3)) mime = "image/jpeg";
        if (size >= 8 && !memcmp(data,"\x89PNG\r\n\x1a\n",8)) mime = "image/png";
    }
    /* A seek may clear then repeat the same image. Hide it until restored
     * and keep the revision stable for the page's in-flight request. */
    v->cover_hidden = !mime;
    if (mime) v->cover_at = music_view_now();
    if (!mime || (v->cover && v->cover_size == size && !memcmp(v->cover,data,size))) return;
    free(v->cover);
    v->cover = (uint8_t *)malloc(size);
    if (!v->cover) return;
    memcpy(v->cover,data,size);
    v->cover_size = size;
    v->mime = mime;
    if (++v->revision == 0) ++v->revision;
}

static inline int music_view_metadata(music_view_t *v, audio_metadata_t *next) {
    audio_metadata_t *old = &v->track.metadata;
    int changed = (old->title[0] && next->title[0] && strcmp(old->title,next->title)) ||
                  (old->artist[0] && next->artist[0] && strcmp(old->artist,next->artist));
    if (changed) {
        v->anchor = v->written;
        v->track.length_ms = 0;
        if (v->cover_hidden || music_view_now() - v->cover_at > MUSIC_ART_EARLY_MS) {
            free(v->cover);
            v->cover = NULL;
        }
    } else {
        /* iOS follows the full DMAP update with smaller ones without astm.
         * Keep omitted fields, but honor explicit empty strings and zero. */
        if (!(next->fields & AUDIO_METADATA_DURATION)) next->duration_ms = old->duration_ms;
        if (!(next->fields & AUDIO_METADATA_TITLE)) memcpy(next->title,old->title,sizeof(next->title));
        if (!(next->fields & AUDIO_METADATA_ARTIST)) memcpy(next->artist,old->artist,sizeof(next->artist));
        if (!(next->fields & AUDIO_METADATA_ALBUM)) memcpy(next->album,old->album,sizeof(next->album));
        next->truncated |= old->truncated & ~next->fields;
        next->fields |= old->fields;
    }
    *old = *next;
    return changed;
}

static inline void music_view_snapshot(const music_view_t *v, audio_metadata_t *track,
                                       int32_t *position, music_art_t *art) {
    uint32_t requested = art->requested;
    memset(art,0,sizeof(*art));
    art->requested = requested;
    art->remote = v->remote;
    audio_track_snapshot(&v->track, track, position);
    /* Only advance on successful writes. This holds through a pause, even
     * if the sender is still supplying compressed packets ahead of time. */
    if (position && v->rate) {
        uint64_t ms = (v->written - v->anchor) * 1000 / v->rate;
        if (*position >= 0) ms += (uint32_t)*position;
        else art->estimated = 1;
        if (track->duration_ms && ms > track->duration_ms) ms = track->duration_ms;
        *position = ms > INT32_MAX ? INT32_MAX : (int32_t)ms;
    }
    if (v->cover && !v->cover_hidden) {
        art->version = v->revision;
        if (requested == v->revision && (art->copy = (unsigned char *)malloc(v->cover_size))) {
            memcpy(art->copy,v->cover,v->cover_size);
            art->size = v->cover_size;
            art->mime = v->mime;
        }
    }
}

#endif
