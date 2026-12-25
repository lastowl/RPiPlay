#ifndef RPIPLAY_MIRROR_READY_H
#define RPIPLAY_MIRROR_READY_H

/* A rotation can briefly leave the old and new Miracast sockets bound.
 * Count settling time only for a continuously observed replacement. */
typedef struct {
    unsigned long inode;
    long long since_ms;
    int retried;
} mirror_ready_t;

enum mirror_readiness { MIRROR_WAIT, MIRROR_READY, MIRROR_RELAUNCH };

static inline enum mirror_readiness mirror_check_socket(
        mirror_ready_t *state, unsigned long inode, int stale_bound,
        long long now, long long launched, int has_gop) {
    if (inode != state->inode) {
        state->inode = inode;
        state->since_ms = now;
    }
    if (!inode) {
        /* A failed launch may never bind. Retry once while frames arrive,
         * preserving the current GOP and any newer geometry. */
        if (!state->retried && now - launched >= 10000) {
            state->retried = 1;
            return MIRROR_RELAUNCH;
        }
        return MIRROR_WAIT;
    }
    long long settle_ms = has_gop ? 300 : 1000;
    if (stale_bound) settle_ms += 3000;
    if (now - state->since_ms < settle_ms) return MIRROR_WAIT;
    state->retried = 0;
    return MIRROR_READY;
}
#endif
