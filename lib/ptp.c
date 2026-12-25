/*
 * AirPlay 2 PTP passive follower. See ptp.h.
 */
#include "ptp.h"
#include "buffered_clock.h"
#include "netaddr.h"
#include <time.h>

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "compat.h"

#define PTP_EVENT_PORT   319
#define PTP_GENERAL_PORT 320
#define PTP_MCAST_ADDR   "224.0.1.129"
/* The same group on IPv6, for each scope up to the site */
static const char *const PTP_MCAST6[] = {"ff02::181", "ff05::181", "ff0e::181"};

typedef struct {
    uint64_t master, announced;
    unsigned samples;
} clock_trace_t;

typedef struct {
    clock_trace_t trace;
    ptp_address_t address;
    buffered_clock_t clock;
} timing_peer_t;

struct ptp_s {
    logger_t *logger;
    int fd_event;
    int fdg;
    int ipv6;                   /* the next two are open as well */
    int fd6_event, fd6_general;
    int running;
    pthread_mutex_t lock;
    ptp_address_t peer;
    unsigned delay_ns;
    int trace_enabled, bridge_enabled, bridging;
    uint64_t base_media, base_peer, base_time, base_master;
    ptp_address_t base_address;
    clock_trace_t trace;
    uint64_t trace_anchor, trace_next, trace_start;
    buffered_clock_t clock;
    timing_peer_t extra[PTP_MAX_PEERS];
    unsigned long long samples;
    /* Written only by the PTP thread, read after join. No peer addresses
     * or clock identifiers are included in the diagnostic. */
    unsigned sync_packets, follow_packets, announce_packets, other_packets, foreign_packets;
    thread_handle_t thread;
};

static uint64_t monotonic_ns(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return 0;
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static int same_address(const ptp_address_t *a, const ptp_address_t *b) {
    return a->length == b->length && !memcmp(a->bytes, b->bytes, a->length);
}

static int valid_address(const ptp_address_t *a) {
    static const uint8_t zero[16];
    return (a->length == 4 || a->length == 16) && memcmp(a->bytes, zero, a->length);
}

/* Preserve locks on unchanged members even if the sender reordered the
 * list. Clearing a slot also discards half-pairs from its previous owner. */
void ptp_set_peers(ptp_t *p, const ptp_address_t *addresses, size_t count) {
    if (!p || count > PTP_MAX_PEERS || (count && !addresses)) return;
    for (size_t i = 0; i < count; i++)
        if (!valid_address(&addresses[i])) return;
    pthread_mutex_lock(&p->lock);
    for (size_t i = 0; i < PTP_MAX_PEERS; i++) {
        timing_peer_t *slot = &p->extra[i];
        if (!slot->address.length) continue;
        size_t j = 0;
        while (j < count && !same_address(&addresses[j], &slot->address)) j++;
        if (j == count) {
            if (same_address(&p->base_address, &slot->address)) p->base_time = 0;
            memset(slot, 0, sizeof(*slot));
        }
    }
    for (size_t i = 0; i < count; i++) {
        if (same_address(&addresses[i], &p->peer)) continue;
        timing_peer_t *empty = NULL;
        size_t j;
        for (j = 0; j < PTP_MAX_PEERS; j++) {
            if (same_address(&p->extra[j].address, &addresses[i])) break;
            if (!p->extra[j].address.length) empty = &p->extra[j];
        }
        if (j == PTP_MAX_PEERS && empty) empty->address = addresses[i];
    }
    pthread_mutex_unlock(&p->lock);
}

/* Lab diagnostics only. Compare identities in memory without logging
 * addresses, clock IDs or absolute presentation times. */
static void trace_source(ptp_t *p, unsigned slot, buffered_clock_t *c,
                         clock_trace_t *trace, uint64_t now) {
    uint64_t value;
    int fresh = buffered_clock_now(c,c->source.id,now,&value);
    logger_log(p->logger, LOGGER_INFO,
        "ptp: trace ms=%llu slot=%u samples=%u fresh=%d source_anchor=%d gm_anchor=%d gm_self=%d control_gm=%d",
        (unsigned long long)((now-p->trace_start)/1000000), slot, trace->samples,
        fresh, c->source.id && c->source.id == p->trace_anchor,
        trace->master && trace->master == p->trace_anchor,
        trace->master && trace->master == c->source.id,
        p->trace.master && p->trace.master == c->source.id);
}

/* Temporary group experiment. Only translate an existing control anchor
 * across a measured overlap, with both Announce sources in agreement. */
static int bridge_media(ptp_t *p, uint64_t id, uint64_t now, int direct, uint64_t *value) {
    uint64_t master = p->trace.master, peer = 0;
    timing_peer_t *leader = NULL;
    if (!id || id != p->clock.source.id || !master || master == id ||
        now - p->trace.announced > UINT64_C(3000000000)) goto invalid;
    for (unsigned i = 0; i < PTP_MAX_PEERS; i++) {
        timing_peer_t *s = &p->extra[i];
        if (!s->address.length || s->clock.source.id != master) continue;
        if (leader || s->trace.master != master ||
            now - s->trace.announced > UINT64_C(3000000000) ||
            !buffered_clock_original(&s->clock,master,now,&peer)) goto invalid;
        leader = s;
    }
    if (!leader) goto invalid;
    if (direct) {
        p->base_master = master;
        p->base_address = leader->address;
        p->base_media = *value;
        p->base_peer = peer;
        p->base_time = now;
        p->bridging = 0;
        return 1;
    }
    if (!p->base_time || master != p->base_master || !same_address(&leader->address, &p->base_address) ||
        peer < p->base_peer || now - p->base_time > UINT64_C(30000000000)) goto invalid;
    uint64_t elapsed = now - p->base_time, delta = peer - p->base_peer;
    if ((elapsed > delta ? elapsed-delta : delta-elapsed) > UINT64_C(20000000) ||
        delta > UINT64_MAX - p->base_media) goto invalid;
    *value = p->base_media + delta;
    if (!p->bridging && p->logger)
        logger_log(p->logger, LOGGER_INFO, "ptp: using measured group clock offset");
    p->bridging = 1;
    return 1;
invalid:
    p->base_time = 0;
    return 0;
}

/* Caller holds lock. Never average clocks or substitute another timeline.
 * Prefer the control sender. Ambiguous secondary identities fail closed. */
static int estimate_media_locked(ptp_t *p, uint64_t id, uint64_t now,
                                  const uint64_t *anchor, uint64_t *ns) {
    if (p->trace_enabled && p->trace_anchor != id) {
        p->base_time = 0;
        p->trace_anchor = id;
        p->trace_next = 0;
        logger_log(p->logger, LOGGER_INFO, "ptp: trace requested timeline changed");
    }
    uint64_t value = 0;
    buffered_clock_t *selected = NULL;
    if (buffered_clock_now(&p->clock,id,now,&value)) {
        selected = &p->clock;
        /* Only the control sender shares the measured TCP path. */
        if (value > UINT64_MAX - p->delay_ns) return 0;
        value += p->delay_ns;
    } else {
        for (size_t i = 0; i < PTP_MAX_PEERS; i++) {
            timing_peer_t *slot = &p->extra[i];
            if (slot->address.length && buffered_clock_now(&slot->clock,id,now,&value)) {
                if (selected) return 0;
                selected = &slot->clock;
            }
        }
    }
    if (!selected) return p->bridge_enabled && bridge_media(p,id,now,0,ns);
    if (selected != &p->clock) p->base_time = 0;
    if (anchor) {
        /* Some macOS senders schedule audio in the original Follow_Up
         * epoch despite an hours-long correction. Require a matching
         * media time and a clearly distinct epoch before switching. */
        uint64_t raw;
        if (!buffered_clock_original(selected, id, now, &raw)) return 0;
        if (selected == &p->clock) raw += p->delay_ns;
        if (!selected->media_selected) {
            uint64_t gap = raw > value ? raw-value : value-raw;
            uint64_t seconds = raw / UINT64_C(1000000000);
            uint64_t distance = seconds > *anchor ? seconds-*anchor : *anchor-seconds;
            if (gap >= UINT64_C(60000000000)) {
                uint64_t corrected = value / UINT64_C(1000000000);
                uint64_t delta = corrected > *anchor ? corrected-*anchor : *anchor-corrected;
                /* An unrelated anchor must not consume the entire queue
                 * as late audio or permanently select the wrong epoch. */
                if (distance > 10 && delta > 10) return 0;
                selected->use_original = distance <= 10;
            }
            selected->media_selected = 1;
            if (selected->use_original && p->logger)
                logger_log(p->logger, LOGGER_INFO, "ptp: media anchor selected original Follow_Up epoch");
        }
        if (selected->use_original) value = raw;
        if (p->bridge_enabled && selected == &p->clock)
            bridge_media(p,id,now,1,&value);
    }
    *ns = value;
    return 1;
}

static int estimate_locked(ptp_t *p, uint64_t id, uint64_t now, uint64_t *ns) {
    return estimate_media_locked(p,id,now,NULL,ns);
}

int ptp_now(ptp_t *p, uint64_t id, uint64_t *ns) {
    if (!p || !ns) return 0;
    pthread_mutex_lock(&p->lock);
    int ok = estimate_locked(p,id,monotonic_ns(),ns);
    pthread_mutex_unlock(&p->lock);
    return ok;
}

int ptp_media_now(ptp_t *p, uint64_t id, uint64_t anchor, uint64_t *ns) {
    if (!p || !ns) return 0;
    pthread_mutex_lock(&p->lock);
    int ok = estimate_media_locked(p,id,monotonic_ns(),&anchor,ns);
    pthread_mutex_unlock(&p->lock);
    return ok;
}

static buffered_clock_t *source_locked(ptp_t *p, const ptp_address_t *address) {
    if (!valid_address(address)) return NULL;
    if (same_address(address, &p->peer)) return &p->clock;
    for (size_t i = 0; i < PTP_MAX_PEERS; i++)
        if (same_address(&p->extra[i].address, address)) return &p->extra[i].clock;
    return NULL;
}

static void receive_sample(ptp_t *p, int fd, int type) {
    unsigned char packet[1501];
    struct sockaddr_storage from = {0};
    ptp_address_t source = {{0}, 0};
    socklen_t len = sizeof(from);
    ssize_t n = recvfrom(fd, packet, sizeof(packet), 0, (struct sockaddr *)&from, &len);
    uint64_t arrival = monotonic_ns();
    if (n <= 0) return;
    const uint8_t *bytes = netaddr_bytes((struct sockaddr *)&from, &source.length);
    if (bytes) memcpy(source.bytes, bytes, source.length);
    pthread_mutex_lock(&p->lock);
    buffered_clock_t *clock = source_locked(p,&source);
    if (!clock) {
        pthread_mutex_unlock(&p->lock);
        p->foreign_packets++;
        return;
    }
    clock_trace_t *trace = NULL;
    if (p->trace_enabled) {
        trace = &p->trace;
        for (size_t i = 0; i < PTP_MAX_PEERS; ++i)
            if (clock == &p->extra[i].clock) trace = &p->extra[i].trace;
        if ((packet[0] & 15) == 11 && n >= 64 && type == 8 &&
            n == (packet[2] << 8 | packet[3])) {
            uint64_t master = 0;
            for (int i = 53; i < 61; ++i) master = (master << 8) | packet[i];
            if (master != trace->master) p->base_time = 0;
            trace->master = master;
            trace->announced = arrival;
        }
    }
    switch (packet[0] & 15) {
    case 0: p->sync_packets++; break;
    case 8: p->follow_packets++; break;
    case 11: p->announce_packets++; break;
    default: p->other_packets++; break;
    }
    if (n >= 44 && n < (ssize_t)sizeof(packet) && (packet[0] & 15) == type && arrival)
        if (buffered_clock_feed(clock, packet, (size_t)n, arrival)) {
            p->samples++;
            if (trace) trace->samples++;
        }
    pthread_mutex_unlock(&p->lock);
}

static int
ptp_open(unsigned short port)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in addr;
    struct ip_mreq mreq;
    int one = 1;

    if (fd < 0) return -1;
    if (fd >= FD_SETSIZE) { close(fd); return -1; }
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *) &addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    memset(&mreq, 0, sizeof(mreq));
    inet_pton(AF_INET, PTP_MCAST_ADDR, &mreq.imr_multiaddr);
    mreq.imr_interface.s_addr = htonl(INADDR_ANY);
    setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
    return fd;
}

/* interface: that of a link-local sender, else 0 for all of them */
static int
ptp_open6(unsigned short port, unsigned interface)
{
    struct sockaddr_in6 addr = {.sin6_family = AF_INET6, .sin6_port = htons(port)};
    struct ipv6_mreq mreq;
    int one = 1, fd = socket(AF_INET6, SOCK_DGRAM, 0);

    if (fd < 0) return -1;
    if (fd >= FD_SETSIZE) { close(fd); return -1; }
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif
    if (setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one)) ||
        bind(fd, (struct sockaddr *) &addr, sizeof(addr))) {
        close(fd);
        return -1;
    }
    struct if_nameindex *all = interface ? NULL : if_nameindex();
    for (size_t i = 0; i < sizeof(PTP_MCAST6)/sizeof(*PTP_MCAST6); i++) {
        inet_pton(AF_INET6, PTP_MCAST6[i], &mreq.ipv6mr_multiaddr);
        mreq.ipv6mr_interface = interface;
        if (interface) setsockopt(fd, IPPROTO_IPV6, IPV6_JOIN_GROUP, &mreq, sizeof(mreq));
        for (struct if_nameindex *n = all; n && n->if_index; n++) {
            mreq.ipv6mr_interface = n->if_index;
            setsockopt(fd, IPPROTO_IPV6, IPV6_JOIN_GROUP, &mreq, sizeof(mreq));
        }
    }
    if (all) if_freenameindex(all);
    return fd;
}

static void
ptp_close(ptp_t *ptp)
{
    if (ptp->fd_event >= 0) close(ptp->fd_event);
    if (ptp->fdg >= 0) close(ptp->fdg);
    if (ptp->ipv6 && ptp->fd6_event >= 0) close(ptp->fd6_event);
    if (ptp->ipv6 && ptp->fd6_general >= 0) close(ptp->fd6_general);
}

static THREAD_RETVAL
ptp_thread(void *arg)
{
    ptp_t *ptp = arg;
    int locked = 0;
    for (;;) {
        uint64_t estimate;
        pthread_mutex_lock(&ptp->lock);
        int running = ptp->running;
        uint64_t now = monotonic_ns();
        if (ptp->trace_enabled && now >= ptp->trace_next) {
            ptp->trace_next = now + 1000000000;
            trace_source(ptp,0,&ptp->clock,&ptp->trace,now);
            for (unsigned i = 0; i < PTP_MAX_PEERS; ++i) {
                timing_peer_t *slot = &ptp->extra[i];
                if (slot->address.length) trace_source(ptp,i+1,&slot->clock,&slot->trace,now);
            }
        }
        /* Check on select timeout too so a silent sender loses lock. */
        int fresh = buffered_clock_now(&ptp->clock, ptp->clock.source.id,
                                       monotonic_ns(), &estimate);
        pthread_mutex_unlock(&ptp->lock);
        if (!running) break;
        if (fresh != locked) {
            logger_log(ptp->logger, LOGGER_INFO, "ptp: clock %s, samples=%llu",
                       fresh ? "locked" : "stale", ptp->samples);
            locked = fresh;
        }
        fd_set rfds;
        struct timeval tv;
        int maxfd = ptp->fd_event > ptp->fdg ? ptp->fd_event : ptp->fdg;

        FD_ZERO(&rfds);
        if (ptp->fd_event >= 0) FD_SET(ptp->fd_event, &rfds);
        if (ptp->fdg >= 0) FD_SET(ptp->fdg, &rfds);
        if (ptp->ipv6) {
            FD_SET(ptp->fd6_event, &rfds);
            FD_SET(ptp->fd6_general, &rfds);
            if (ptp->fd6_event > maxfd) maxfd = ptp->fd6_event;
            if (ptp->fd6_general > maxfd) maxfd = ptp->fd6_general;
        }
        tv.tv_sec = 0;
        tv.tv_usec = 200000;
        if (select(maxfd + 1, &rfds, NULL, NULL, &tv) <= 0)
            continue;

        if (ptp->fd_event >= 0 && FD_ISSET(ptp->fd_event, &rfds))
            receive_sample(ptp, ptp->fd_event, 0);
        if (ptp->fdg >= 0 && FD_ISSET(ptp->fdg, &rfds))
            receive_sample(ptp, ptp->fdg, 8);
        if (ptp->ipv6 && FD_ISSET(ptp->fd6_event, &rfds))
            receive_sample(ptp, ptp->fd6_event, 0);
        if (ptp->ipv6 && FD_ISSET(ptp->fd6_general, &rfds))
            receive_sample(ptp, ptp->fd6_general, 8);
    }
    return 0;
}

ptp_t *
ptp_start(logger_t *logger, const char *peer_ip, unsigned delay_ns)
{
    ptp_t *ptp = calloc(1, sizeof(ptp_t));
    if (!ptp) {
        logger_log(logger, LOGGER_ERR, "ptp: allocation failed");
        return NULL;
    }
    ptp->peer.length = netaddr_parse(peer_ip, ptp->peer.bytes);
    if (!valid_address(&ptp->peer) || pthread_mutex_init(&ptp->lock, NULL)) {
        logger_log(logger, LOGGER_ERR, "ptp: invalid peer or mutex initialization failed");
        free(ptp);
        return NULL;
    }
    ptp->logger = logger;
    const char *trace = getenv("RPIPLAY_PTP_TRACE");
    ptp->trace_enabled = trace && !strcmp(trace,"1");
    const char *bridge = getenv("RPIPLAY_PTP_BRIDGE_TEST");
    ptp->bridge_enabled = ptp->trace_enabled && bridge && !strcmp(bridge,"1");
    ptp->trace_start = monotonic_ns();
    ptp->delay_ns = delay_ns <= 5000000u ? delay_ns : 0;
    if (ptp->delay_ns)
        logger_log(logger, LOGGER_INFO, "ptp: estimated control delay=%u ns", ptp->delay_ns);
    ptp->fd_event = ptp_open(PTP_EVENT_PORT);
    ptp->fdg = ptp_open(PTP_GENERAL_PORT);
    if (ptp->fd_event < 0 || ptp->fdg < 0) {
        logger_log(logger, LOGGER_ERR, "ptp: could not bind 319/320");
        goto fail;
    }
    ptp->ipv6 = ptp->peer.length == 16;
    if (ptp->ipv6) {
        unsigned interface = netaddr_scope(ptp->peer.bytes, 16);
        ptp->fd6_event = ptp_open6(PTP_EVENT_PORT, interface);
        ptp->fd6_general = ptp_open6(PTP_GENERAL_PORT, interface);
        if (ptp->fd6_event < 0 || ptp->fd6_general < 0) {
            logger_log(logger, LOGGER_ERR, "ptp: could not bind 319/320 on IPv6");
            goto fail;
        }
    }
    ptp->running = 1;
    if (pthread_create(&ptp->thread, NULL, ptp_thread, ptp)) {
        logger_log(logger, LOGGER_ERR, "ptp: receiver thread failed");
        goto fail;
    }
    logger_log(logger, LOGGER_INFO, "ptp: listening on UDP 319/320");
    return ptp;
fail:
    ptp_close(ptp);
    pthread_mutex_destroy(&ptp->lock);
    free(ptp);
    return NULL;
}

void
ptp_stop(ptp_t *ptp)
{
    if (!ptp)
        return;
    pthread_mutex_lock(&ptp->lock);
    ptp->running = 0;
    pthread_mutex_unlock(&ptp->lock);
    THREAD_JOIN(ptp->thread);
    logger_log(ptp->logger, LOGGER_INFO,
               "ptp: sync=%u follow=%u announce=%u other=%u foreign=%u",
               ptp->sync_packets, ptp->follow_packets, ptp->announce_packets,
               ptp->other_packets, ptp->foreign_packets);
    logger_log(ptp->logger, LOGGER_INFO, "ptp: stopped, samples=%llu", ptp->samples);
    pthread_mutex_destroy(&ptp->lock);
    ptp_close(ptp);
    free(ptp);
}
