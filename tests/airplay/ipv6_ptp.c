/* The AirPlay 2 clock over IPv6, on private ::1 sockets. */
#include <assert.h>
#include "../../lib/ptp.c"

static int udp6(struct sockaddr_in6 *a) {
    int fd = socket(AF_INET6, SOCK_DGRAM, 0);
    socklen_t n = sizeof(*a);
    *a = (struct sockaddr_in6){.sin6_family = AF_INET6, .sin6_addr = in6addr_loopback};
    assert(fd >= 0 && !bind(fd, (void *)a, n) && !getsockname(fd, (void *)a, &n));
    return fd;
}
static ptp_address_t address(const char *text) {
    ptp_address_t a = {{0}, 0};
    assert((a.length = netaddr_parse(text, a.bytes)));
    return a;
}
/* Sync, then its Follow_Up with the time the Sync left: 50 s and counting. */
static uint32_t left;
static void send_time(int fd, const struct sockaddr_in6 *to, int kind, unsigned id, unsigned seq) {
    uint8_t msg[44] = {kind, 2, 0, 44};
    if (!kind) msg[6] = 2;
    msg[27] = id; msg[29] = 1; msg[31] = seq;
    static uint64_t start;
    if (!start) start = monotonic_ns();
    if (!kind) left = htonl((uint32_t)(monotonic_ns() - start));
    msg[39] = 50;
    memcpy(msg + 40, &left, 4);
    assert(sendto(fd, msg, 44, 0, (const void *)to, sizeof(*to)) == 44);
}

/* The receive thread with the sender as control peer, then as group peer. */
static void clocks(int secondary) {
    ptp_t *p = calloc(1, sizeof(*p));
    struct sockaddr_in6 event, general, source;
    p->logger = logger_init();
    logger_set_level(p->logger, LOGGER_ERR);
    p->fd_event = p->fdg = -1;
    p->ipv6 = 1;
    p->fd6_event = udp6(&event);
    p->fd6_general = udp6(&general);
    p->peer = address(secondary ? "2001:db8::5" : "::1");
    p->running = 1;
    assert(!pthread_mutex_init(&p->lock, NULL));
    if (secondary) {
        ptp_address_t list[] = {address("fe80::1%3"), address("::1"), address("10.0.0.9")};
        ptp_set_peers(p, list, 3);
    }
    int fd = udp6(&source);
    assert(!pthread_create(&p->thread, NULL, ptp_thread, p));
    uint64_t now;
    for (unsigned i = 1; i <= 4; i++) {
        send_time(fd, &event, 0, 12, i);
        usleep(20000);
        send_time(fd, &general, 8, 12, i);
        usleep(20000);
    }
    assert(ptp_now(p, 12, &now) && now / 1000000000 == 50);
    if (secondary) {
        ptp_set_peers(p, NULL, 0);
        assert(!ptp_now(p, 12, &now));
        send_time(fd, &event, 0, 12, 9);
        usleep(50000);
    }
    close(fd);
    ptp_stop(p);
}

static void sources(void) {
    ptp_t p = {0};
    p.peer = address("fe80::7%4");
    assert(!pthread_mutex_init(&p.lock, NULL));
    ptp_address_t a = address("fe80::7%4"), other = address("fe80::7%5"), v4 = address("::ffff:10.0.0.2"), none = {{0}, 16};
    assert(source_locked(&p, &a) == &p.clock && !source_locked(&p, &other) && !source_locked(&p, &none));
    ptp_set_peers(&p, (ptp_address_t[]){other, v4, a}, 3);
    ptp_address_t plain = address("10.0.0.2");
    assert(source_locked(&p, &other) && source_locked(&p, &plain) && source_locked(&p, &a) == &p.clock);
    ptp_set_peers(&p, &none, 1);                    /* invalid: the group stays */
    assert(source_locked(&p, &other));
    pthread_mutex_destroy(&p.lock);
}

int main(void) {
    sources();
    clocks(0);
    clocks(1);
    int fd = ptp_open6(0, 0);                       /* any port: joins only */
    assert(fd >= 0);
    close(fd);
    return 0;
}
