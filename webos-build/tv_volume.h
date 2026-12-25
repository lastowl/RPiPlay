#ifndef RPIPLAY_TV_VOLUME_H
#define RPIPLAY_TV_VOLUME_H
/* Keeps a sender's slider and the TV's master volume in step. Pure state, no
 * bus calls. The TV side is compared with what both ends last agreed on, so a
 * change that came from the sender is never sent back to it. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define IOS_VOLUME_STEPS 16
#define IOS_VOLUME_STEP_DB (30.0f / IOS_VOLUME_STEPS)
#define IOS_MIN_DB -30.0f
#define IOS_MUTE_DB -144.0f
#define VOLUME_SETTLE_MS 400    /* a dragged slider or a held remote key */
#define VOLUME_ECHO_MS 1000     /* the sender may answer a report with SET_PARAMETER */

static const int tv_volume_curve[IOS_VOLUME_STEPS + 1] = {
    0, 1, 2, 4, 6, 8, 10, 13, 17, 22, 28, 35, 43, 54, 66, 82, 100
};

/* The point on the curve nearest to a TV volume */
static inline int curve_position(int tv_volume) {
    int best = 0;
    for (int i = 1; i <= IOS_VOLUME_STEPS; i++)
        if (abs(tv_volume_curve[i] - tv_volume) < abs(tv_volume_curve[best] - tv_volume))
            best = i;
    return best;
}

typedef struct {
    float ref;                  /* sender volume that matches the TV's */
    int ref_set, muted;
    int agreed, agreed_volume, agreed_muted;
    long long set_at, reported_at;
} tv_volume_t;

static inline void tv_volume_agree(tv_volume_t *v, int volume, int muted) {
    v->agreed = 1;
    v->agreed_volume = volume;
    v->agreed_muted = muted;
}

/* The sender's answer to our own report must not move the TV. One only: the
 * next message is the user's. After a mute, silence is never news: senders
 * send it more than once, as -30 or -144 dB. */
static inline int tv_volume_echo(tv_volume_t *v, float db, long long now) {
    if (!v->reported_at || now - v->reported_at > VOLUME_ECHO_MS) return 0;
    if (v->muted && db <= IOS_MIN_DB + 0.01f) return 1;
    v->reported_at = 0;
    if (v->muted || db <= IOS_MUTE_DB + 1.0f) return 0;
    v->ref = db;
    return 1;
}

/* The sender mutes. 1: mute the TV. A TV that is silent already, at volume 0,
 * is not touched, and has not agreed to a mute it will never report. */
static inline int tv_volume_mute(tv_volume_t *v) {
    if (v->muted) return 0;
    v->muted = v->agreed_muted = 1;
    return 1;
}

/* A TV state. 1: tell the sender *db. 0: nothing new. -1: ask again later. */
static inline int tv_volume_event(tv_volume_t *v, int volume, int muted, long long now, float *db) {
    if (v->set_at && now - v->set_at < VOLUME_SETTLE_MS) return -1;
    if (v->agreed && v->agreed_volume == volume && v->agreed_muted == muted) return 0;
    tv_volume_agree(v, volume, muted);
    v->ref = IOS_MIN_DB + curve_position(volume) * IOS_VOLUME_STEP_DB;
    v->ref_set = 1;
    v->muted = muted || volume <= 0;
    v->reported_at = now;
    *db = v->muted ? IOS_MUTE_DB : v->ref;
    return 1;
}

/* {"volume":9,"muted":false,...} from getVolume. The order varies. */
static inline int tv_volume_parse(const char *line, int *volume, int *muted) {
    const char *v = strstr(line, "\"volume\":"), *m = strstr(line, "\"muted\":");
    if (!v || !m) return 0;
    v += 9 + strspn(v + 9, " ");
    m += 8 + strspn(m + 8, " ");
    if (*v < '0' || *v > '9' || (strncmp(m, "true", 4) && strncmp(m, "false", 5))) return 0;
    long n = strtol(v, NULL, 10);
    if (n > 100) return 0;
    *volume = (int)n;
    *muted = *m == 't';
    return 1;
}
#endif
