#ifndef GUESS_LIMIT_H
#define GUESS_LIMIT_H

#include <stdint.h>
#include <string.h>

/* Slows down guessing of the access code or password, for the whole receiver.
 *
 * Back-off: 5 s from the 3rd failure in a row, doubling to a cap of 300 s.
 * Each address has its own count, so one guesser delays itself and not the
 * owner. Addresses are easy to change, so all failures also share one count
 * with the same back-off from the 15th. Counts drop by one for every 300 s
 * outside a back-off, so a single address held at the cap never reaches the
 * shared limit, while many addresses together end at one guess per 300 s. */
#define GUESS_FIRST_S   5
#define GUESS_CAP_S     300
#define GUESS_FREE      2       /* failures without a delay, one address */
#define GUESS_FREE_ALL  14      /* the same, all addresses together */
#define GUESS_PEERS     8

typedef struct {
    unsigned char addr[16];
    int addrlen;                /* 0 for an unused entry */
    unsigned fails;
    uint64_t since;             /* fails dropped up to here */
    uint64_t until;             /* no guess is looked at before this */
} guess_count_t;

/* All zero is the initial state. The caller holds a lock around each call and
 * supplies `now` in seconds from a monotonic clock. */
typedef struct {
    guess_count_t all;
    guess_count_t peer[GUESS_PEERS];
} guess_limit_t;

static inline unsigned
guess_delay(unsigned fails, unsigned free_fails) {
    unsigned delay = GUESS_FIRST_S;
    if (fails <= free_fails) return 0;
    while (--fails > free_fails && delay < GUESS_CAP_S) delay *= 2;
    return delay < GUESS_CAP_S ? delay : GUESS_CAP_S;
}

static inline void
guess_charge(guess_count_t *c, unsigned free_fails, uint64_t now) {
    uint64_t drop = now > c->since ? (now - c->since) / GUESS_CAP_S : 0;
    if (drop >= c->fails) {
        c->fails = 0;
        c->since = now;
    } else {
        c->fails -= (unsigned) drop;
        c->since += drop * GUESS_CAP_S;
    }
    if (guess_delay(c->fails, free_fails) < GUESS_CAP_S) c->fails++;
    c->until = now + guess_delay(c->fails, free_fails);
    if (c->until > now) c->since = c->until;
}

/* The entry for an address; else the one whose back-off ended first, emptied. */
static inline guess_count_t *
guess_peer(guess_limit_t *g, const unsigned char *addr, int addrlen) {
    guess_count_t *oldest = &g->peer[0];
    if (addrlen > (int) sizeof(oldest->addr)) addrlen = sizeof(oldest->addr);
    for (int i = 0; i < GUESS_PEERS; i++) {
        guess_count_t *p = &g->peer[i];
        if (p->addrlen == addrlen && !memcmp(p->addr, addr, addrlen)) return p;
        if (p->until < oldest->until) oldest = p;
    }
    memset(oldest, 0, sizeof(*oldest));
    memcpy(oldest->addr, addr, addrlen);
    oldest->addrlen = addrlen;
    return oldest;
}

/* Call before looking at a proof. Returns the seconds left to wait, or 0 to
 * go on. The guess is then already counted as a failure, so that connections
 * guessing in parallel cannot all get in before the first one is judged. */
static inline unsigned
guess_begin(guess_limit_t *g, const unsigned char *addr, int addrlen, uint64_t now) {
    guess_count_t *p;
    if (now < g->all.until) return (unsigned) (g->all.until - now);
    p = guess_peer(g, addr, addrlen);
    if (now < p->until) return (unsigned) (p->until - now);
    guess_charge(p, GUESS_FREE, now);
    guess_charge(&g->all, GUESS_FREE_ALL, now);
    return 0;
}

/* The code was right. Other addresses keep their own back-off. */
static inline void
guess_right(guess_limit_t *g, const unsigned char *addr, int addrlen) {
    memset(guess_peer(g, addr, addrlen), 0, sizeof(guess_count_t));
    memset(&g->all, 0, sizeof(g->all));
}

#endif
