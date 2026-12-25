#ifndef RPIPLAY_MUSIC_REMOTE_H
#define RPIPLAY_MUSIC_REMOTE_H

#include "threads.h"
#include <stdint.h>
#include <string.h>

/* MediaRemote command numbers. Never accept arbitrary numbers from the UI. */
enum music_key {
    MUSIC_NONE = -1, MUSIC_PLAY = 0, MUSIC_PAUSE, MUSIC_TOGGLE,
    MUSIC_NEXT = 4, MUSIC_PREVIOUS,
    MUSIC_FORWARD = 8, MUSIC_FORWARD_END, MUSIC_REWIND, MUSIC_REWIND_END,
    MUSIC_SEEK = 24,            /* carries a position, see music_remote_skip */
    /* ours, never sent: a tap on the TV's right or left button */
    MUSIC_SKIP_FORWARD = 1000, MUSIC_SKIP_BACK
};
enum { MUSIC_SKIP_MS = 10000 };

/* One mailbox per transport. The renderer borrows it only under its
 * owner lock. Only that transport's worker writes to the sender. */
typedef struct music_remote {
    mutex_handle_t lock;
    char group[37];
    int connected, legacy;
    enum music_key keys[8];
    unsigned count;
    enum music_key scanning;
    uint64_t deadline;
    int seek_set;               /* only the latest position matters */
    uint32_t seek_ms;
    uint64_t seek_at;           /* when it was asked for, 0 for never */
    int volume_set;             /* only the latest level matters */
    float volume;               /* sender scale: -30 to 0 dB, -144 muted */
    int key_wanted;             /* a full mirror picture */
    uint64_t key_sent;
} music_remote_t;

static inline void music_remote_init(music_remote_t *r) {
    memset(r, 0, sizeof(*r));
    MUTEX_CREATE(r->lock);
    r->scanning = MUSIC_NONE;
}

static inline void music_remote_connect(music_remote_t *r, int connected) {
    MUTEX_LOCK(r->lock);
    r->connected = connected;
    r->count = 0;
    r->seek_set = 0;
    r->seek_at = 0;
    r->scanning = MUSIC_NONE;
    MUTEX_UNLOCK(r->lock);
}

static inline void music_remote_clear(music_remote_t *r) {
    MUTEX_LOCK(r->lock);
    r->count = 0;
    r->seek_set = 0;
    r->seek_at = 0;
    r->deadline = 0; /* finish any active scan before the next command */
    MUTEX_UNLOCK(r->lock);
}

static inline int music_remote_ready(music_remote_t *r) {
    if (!r) return 0;
    MUTEX_LOCK(r->lock);
    int ready = r->connected && (r->legacy || r->group[0]);
    MUTEX_UNLOCK(r->lock);
    return ready;
}

static inline int music_remote_push(music_remote_t *r, enum music_key key) {
    if (!r || key == MUSIC_NONE) return 0;
    MUTEX_LOCK(r->lock);
    int ok = r->connected && (r->legacy || r->group[0]) &&
             r->count < sizeof(r->keys)/sizeof(r->keys[0]);
    if (ok) r->keys[r->count++] = key;
    if (ok) {
        r->seek_at = 0;         /* the position may change some other way */
        if (key == MUSIC_NEXT || key == MUSIC_PREVIOUS) r->seek_set = 0;
    }
    MUTEX_UNLOCK(r->lock);
    return ok;
}

/* Ten seconds on or back from the position on screen. The sender needs a
 * moment to report a jump, and there is no position at all until it does, so
 * taps in a row add to the last one asked for. Without either, scan briefly instead: the lease ends it. */
static inline int music_remote_skip(music_remote_t *r, enum music_key key, int32_t position,
                                    uint32_t duration, int playing, uint64_t now) {
    if (!r) return 0;
    MUTEX_LOCK(r->lock);
    int recent = r->seek_at && now - r->seek_at < 2000;
    if (position < 0 && !recent) {
        MUTEX_UNLOCK(r->lock);
        return music_remote_push(r, key == MUSIC_SKIP_BACK ? MUSIC_REWIND : MUSIC_FORWARD);
    }
    int ok = r->connected && (r->legacy || r->group[0]);
    if (ok) {
        int64_t at = position;
        if (recent)
            at = r->seek_ms + (playing ? (int64_t)(now - r->seek_at) : 0);
        at += key == MUSIC_SKIP_BACK ? -MUSIC_SKIP_MS : MUSIC_SKIP_MS;
        if (duration && at > (int64_t)duration - 1000) at = (int64_t)duration - 1000;
        r->seek_ms = at < 0 ? 0 : at > INT32_MAX ? INT32_MAX : (uint32_t)at;
        r->seek_at = now;
        r->seek_set = 1;
    }
    MUTEX_UNLOCK(r->lock);
    return ok;
}

/* After every waiting key, so a scan has ended first. */
static inline int music_remote_take_seek(music_remote_t *r, uint32_t *ms) {
    MUTEX_LOCK(r->lock);
    int set = r->seek_set && !r->count && r->scanning == MUSIC_NONE;
    if (set) {
        *ms = r->seek_ms;
        r->seek_set = 0;
    }
    MUTEX_UNLOCK(r->lock);
    return set;
}

/* Kept while the sender is still being found, unlike a key press. */
static inline void music_remote_volume(music_remote_t *r, float db) {
    MUTEX_LOCK(r->lock);
    r->volume = db;
    r->volume_set = 1;
    MUTEX_UNLOCK(r->lock);
}

static inline int music_remote_take_volume(music_remote_t *r, float *db) {
    MUTEX_LOCK(r->lock);
    int set = r->volume_set;
    *db = r->volume;
    r->volume_set = 0;
    MUTEX_UNLOCK(r->lock);
    return set;
}

static inline void music_remote_want_key(music_remote_t *r, int want) {
    MUTEX_LOCK(r->lock);
    r->key_wanted = want;
    MUTEX_UNLOCK(r->lock);
}

/* At most one request a second. The mirror asks again while it still waits. */
static inline int music_remote_take_key(music_remote_t *r, uint64_t now) {
    MUTEX_LOCK(r->lock);
    int send = r->key_wanted && (!r->key_sent || now - r->key_sent >= 1000);
    if (send) {
        r->key_wanted = 0;
        r->key_sent = now;
    }
    MUTEX_UNLOCK(r->lock);
    return send;
}

/* A lost key-up, closed page or full mailbox must never leave the sender
 * scanning indefinitely. Repeats renew the lease without another begin. */
static inline enum music_key music_remote_take(music_remote_t *r, uint64_t now) {
    enum music_key key = MUSIC_NONE;
    MUTEX_LOCK(r->lock);
    enum music_key head = r->count ? r->keys[0] : MUSIC_NONE;
    if (r->scanning != MUSIC_NONE && (now >= r->deadline ||
            (head != MUSIC_NONE && head != r->scanning))) {
        key = r->scanning == MUSIC_FORWARD ? MUSIC_FORWARD_END : MUSIC_REWIND_END;
        r->scanning = MUSIC_NONE;
    } else if (head != MUSIC_NONE) {
        memmove(r->keys, r->keys+1, --r->count * sizeof(*r->keys));
        if (head == MUSIC_FORWARD || head == MUSIC_REWIND) {
            if (head != r->scanning) key = head;
            r->scanning = head;
            r->deadline = now + 900;
        } else if (head != MUSIC_FORWARD_END && head != MUSIC_REWIND_END) {
            key = head;
        }
    }
    MUTEX_UNLOCK(r->lock);
    return key;
}
#endif
