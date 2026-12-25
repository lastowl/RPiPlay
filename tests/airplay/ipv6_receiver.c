/* A sender on ::1 against the real servers and media sockets. The system
 * without IPv6 is simulated by refusing its sockets. */
#define RAOP_CLASSIC_PORT 35989
#include "netutils.h"
static int no_ipv6;
static int open_socket(unsigned short *port, int ipv6, int udp) {
    return ipv6 && no_ipv6 ? -1 : netutils_init_socket(port, ipv6, udp);
}
#define netutils_init_socket open_socket
#include "httpd.c"
#include "raop.c"
#undef netutils_init_socket
#include "hap_pairing.c"
#include <signal.h>

static int output;
static void *music_open(int codec, unsigned rate, unsigned spf, unsigned bits) {
    (void)codec; (void)rate; (void)spf; (void)bits;
    __sync_add_and_fetch(&output, 1);
    return &output;
}
static void music_packet(void *c, const uint8_t *d, size_t n) { (void)c; (void)d; (void)n; }
static void music_tick(void *c) { (void)c; }
static void music_close(void *c) { (void)c; __sync_fetch_and_sub(&output, 1); }
static void *buffered_begin(void *c, struct buffered_session *s, struct ptp_s *p) { (void)c; (void)s; (void)p; return &output; }
static void buffered_end(void *h) { (void)h; }
static void audio(void *c, raop_ntp_t *n, aac_decode_struct *d) { (void)c; (void)n; (void)d; }
static void video(void *c, raop_ntp_t *n, h264_decode_struct *d) { (void)c; (void)n; (void)d; }
static void flush(void *c) { (void)c; }

/* --- the one form of each address --- */
static void addresses(void) {
    unsigned char a[16], b[16];
    char text[NETADDR_TEXT];
    struct sockaddr_storage s;
    int n;
    assert(netaddr_parse("192.0.2.7", a) == 4 && netaddr_parse("::ffff:192.0.2.7", b) == 4 && !memcmp(a, b, 4));
    assert(netaddr_sockaddr(&s, a, 4, 7000) == sizeof(struct sockaddr_in) && s.ss_family == AF_INET);

    /* What accept() gives for IPv4 on an IPv6 socket */
    struct sockaddr_in6 in6 = {.sin6_family = AF_INET6};
    assert(inet_pton(AF_INET6, "::ffff:192.0.2.7", &in6.sin6_addr) == 1);
    unsigned char *p = netutils_get_address(&in6, &n);
    assert(n == 4 && !memcmp(p, a, 4));
    assert(netaddr_sockaddr(&s, in6.sin6_addr.s6_addr, 16, 1) == sizeof(struct sockaddr_in));

    /* Link-local: the interface is part of the address, and comes back out */
    assert(inet_pton(AF_INET6, "fe80::1:2", &in6.sin6_addr) == 1);
    in6.sin6_scope_id = 0x102;
    p = netutils_get_address(&in6, &n);
    assert(n == 16 && netaddr_scope(p, n) == 0x102);
    assert(!strcmp(netaddr_text(p, n, text), "fe80::1:2%258"));
    assert(netaddr_parse(text, b) == 16 && !memcmp(p, b, 16));
    assert(!strcmp(netaddr_plain_text(p, n, text), "fe80::1:2"));
    assert(netaddr_sockaddr(&s, p, 16, 7000) == sizeof(in6));
    struct sockaddr_in6 *back = (void *)&s;
    assert(back->sin6_scope_id == 0x102 && ntohs(back->sin6_port) == 7000 && !back->sin6_addr.s6_addr[2] &&
           !back->sin6_addr.s6_addr[3]);
    assert(netaddr_parse("fe80::1:2%3", a) == 16 && memcmp(a, b, 16));     /* another interface */

    /* No index for others */
    assert(netaddr_parse("2001:db8::1", a) == 16 && !netaddr_scope(a, 16) && a[2] == 0x0d);
    const char *bad[] = {"", "tv.local", "fe80::1%", "fe80::1%en0", "fe80::1%70000", "1.2.3", "[::1]", "10.0.0.1%1"};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); i++) assert(!netaddr_parse(bad[i], a));
    assert(!netaddr_sockaddr(&s, a, 5, 1) && !netaddr_sockaddr(&s, NULL, 4, 1));
}

/* --- over the servers --- */
static int dial(int family, unsigned short port, int type) {
    struct sockaddr_storage to;
    unsigned char a[16];
    int n = netaddr_parse(family == AF_INET6 ? "::1" : "127.0.0.1", a);
    socklen_t size = netaddr_sockaddr(&to, a, n, port);
    int fd = socket(family, type, 0);
    struct timeval wait = {3, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
    if (!connect(fd, (void *)&to, size)) return fd;
    close(fd);
    return -1;
}
static int ask(int fd, const char *target, const char *headers, const void *body, int size, char *reply, int room) {
    char text[1024];
    int n = snprintf(text, sizeof(text), "%s RTSP/1.0\r\nCSeq: 1\r\n%sContent-Length: %d\r\n\r\n", target, headers, size);
    if (send(fd, text, n, 0) != n || (size && send(fd, body, size, 0) != size)) return 0;
    int got = 0, part;
    do {
        if ((part = recv(fd, reply + got, room - 1 - got, 0)) <= 0) return 0;
        reply[got += part] = 0;
    } while (!strstr(reply, "\r\n\r\n"));
    return atoi(reply + 9);
}
static int options(int fd) {
    char reply[2048];
    return ask(fd, "OPTIONS *", "", NULL, 0, reply, sizeof(reply));
}
static int udp6(unsigned short *port) {
    struct sockaddr_in6 a = {.sin6_family = AF_INET6, .sin6_addr = in6addr_loopback};
    socklen_t n = sizeof(a);
    int fd = socket(AF_INET6, SOCK_DGRAM, 0);
    struct timeval wait = {3, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
    assert(!bind(fd, (void *)&a, n) && !getsockname(fd, (void *)&a, &n));
    *port = ntohs(a.sin6_port);
    return fd;
}
static raop_conn_t *newest(raop_t *raop) {
    MUTEX_LOCK(raop->session_mutex);
    raop_conn_t *c = raop->conns;
    MUTEX_UNLOCK(raop->session_mutex);
    return c;
}

#define SDP "v=0\r\na=rtpmap:96 L16/44100/2\r\n"
static int start_music(int fd, unsigned short control, unsigned short timing, char *reply, int room) {
    char transport[160];
    snprintf(transport, sizeof(transport), "Transport: RTP/AVP/UDP;unicast;mode=record;control_port=%u;timing_port=%u\r\n",
             control, timing);
    if (ask(fd, "ANNOUNCE rtsp://localhost/1", "Content-Type: application/sdp\r\n", SDP, sizeof(SDP) - 1, reply, room) != 200)
        return 0;
    return ask(fd, "SETUP rtsp://localhost/1", transport, NULL, 0, reply, room);
}
static unsigned port_in(const char *reply, const char *name) {
    const char *p = strstr(reply, name);
    return p ? (unsigned)atoi(p + strlen(name)) : 0;
}

/* Timing requests and the request for lost packets go to the sender's IPv6
 * address, and its sound is taken there. */
static void classic(raop_t *raop, unsigned short port) {
    char reply[2048];
    unsigned short control, timing;
    int c = udp6(&control), t = udp6(&timing), fd = dial(AF_INET6, port, SOCK_STREAM);
    assert(fd >= 0 && start_music(fd, control, timing, reply, sizeof(reply)) == 200);
    raop_conn_t *conn = newest(raop);
    assert(conn->remotelen == 16 && conn->locallen == 16 && !memcmp(conn->remote, &in6addr_loopback, 16));
    assert(conn->sender.owner.length == 16 && !memcmp(conn->sender.owner.peer, &in6addr_loopback, 16));

    unsigned char pkt[2048];
    struct sockaddr_in6 from;
    socklen_t size = sizeof(from);
    assert(recvfrom(t, pkt, sizeof(pkt), 0, (void *)&from, &size) == 32 && pkt[1] == 0xd2);
    assert(IN6_IS_ADDR_LOOPBACK(&from.sin6_addr) && ntohs(from.sin6_port) == port_in(reply, "timing_port="));
    memmove(pkt + 8, pkt + 24, 8);
    pkt[1] = 0xd3;
    sendto(t, pkt, 32, 0, (void *)&from, size);

    int data = dial(AF_INET6, port_in(reply, "server_port="), SOCK_DGRAM);
    assert(data >= 0);
    int lost = 0;
    for (int seq = 1; seq < 40 && !lost; seq++) {
        if (seq == 3) continue;
        memset(pkt, 0, sizeof(pkt));
        pkt[0] = 0x80; pkt[1] = 0x60; pkt[3] = seq;
        uint32_t when = htonl(seq * 352);
        memcpy(pkt + 4, &when, 4);
        assert(send(data, pkt, 12 + 1408, 0) == 12 + 1408);
        struct pollfd p = {c, POLLIN, 0};
        if (poll(&p, 1, 50) <= 0) continue;
        assert(recv(c, pkt, sizeof(pkt), 0) == 8 && pkt[1] == (0x55 | 0x80) && pkt[5] == 3);
        lost = 1;
    }
    assert(lost);

    /* Someone on IPv4 is another sender and takes over. */
    int other = dial(AF_INET, port, SOCK_STREAM);
    assert(start_music(other, 9, 9, reply, sizeof(reply)) == 200 && newest(raop)->remotelen == 4);
    assert(recv(fd, reply, sizeof(reply), 0) == 0);
    close(other); close(fd); close(data); close(c); close(t);
    for (int i = 0; i < 300 && newest(raop); i++) usleep(10000);
    assert(!newest(raop));
}

static void servers(raop_t *raop) {
    for (int mode = 0; mode < 3; mode++) {          /* off, on, on without IPv6 */
        if (mode) setenv("RPIPLAY_IPV6", "1", 1); else unsetenv("RPIPLAY_IPV6");
        no_ipv6 = mode == 2;
        unsigned short port = 0;
        assert(raop_start(raop, &port) > 0);
        unsigned short ports[] = {port, raop_get_airplay_port(raop)};
        for (int i = 0; i < 2; i++) {
            int fd = dial(AF_INET, ports[i], SOCK_STREAM);
            assert(fd >= 0 && options(fd) == 200);
            close(fd);
            fd = dial(AF_INET6, ports[i], SOCK_STREAM);
            assert((fd >= 0) == (mode == 1));
            if (fd >= 0) assert(options(fd) == 200), close(fd);
        }
        for (int i = 0; i < 300 && newest(raop); i++) usleep(10000);
        if (mode == 1) classic(raop, port);
        raop_stop(raop);
    }
    no_ipv6 = 0;
}

/* --- AirPlay 2 streams --- */
static raop_conn_t *join(raop_t *raop, const char *text) {
    unsigned char a[16], b[16];
    int n = 16;
    assert(inet_pton(AF_INET6, text, a) == 1);
    memcpy(b, a, 16);
    raop_conn_t *c = conn_init(raop, a, n, b, n);
    hap_pairing_t *h = conn_hap_pairing(c);
    h->have_shared = 1;
    h->vshared_len = 32;
    c->hap_active = c->authenticated = 1;
    return c;
}
static plist_t setup(raop_conn_t *c, int type) {
    static const char key[32] = {3};
    plist_t root = plist_new_dict(), list = plist_new_array(), s = plist_new_dict();
    plist_dict_set_item(root, "deviceID", plist_new_string("AA:01"));
    plist_dict_set_item(s, "type", plist_new_uint(type));
    plist_dict_set_item(s, "streamConnectionID", plist_new_uint(77));
    plist_dict_set_item(s, "audioFormat", plist_new_uint(1 << 22));
    plist_dict_set_item(s, "shk", plist_new_data(key, 32));
    plist_array_append_item(list, s);
    plist_dict_set_item(root, "streams", list);
    char *bin = NULL, head[256];
    uint32_t size = 0;
    plist_to_bin(root, &bin, &size);
    plist_free(root);
    int n = snprintf(head, sizeof(head), "SETUP rtsp://localhost/1 RTSP/1.0\r\nCSeq: 7\r\n"
                     "Content-Type: application/x-apple-binary-plist\r\nContent-Length: %u\r\n\r\n", size);
    http_request_t *r = http_request_init();
    assert(http_request_consume(r, head, n) == n && http_request_consume(r, bin, size) == (int)size);
    plist_mem_free(bin);
    http_response_t *response = NULL;
    conn_request(c, r, &response);
    http_request_destroy(r);
    const char *wire = http_response_get_data(response, &n), *body = strstr(wire, "bplist00");
    assert(body);
    plist_from_bin(body, n - (body - wire), &root);
    http_response_destroy(response);
    assert(root);
    return root;
}
static unsigned data_port(plist_t reply) {
    uint64_t port = 0;
    plist_t s = plist_array_get_item(plist_dict_get_item(reply, "streams"), 0);
    assert(s);
    plist_get_uint_val(plist_dict_get_item(s, "dataPort"), &port);
    plist_free(reply);
    return (unsigned)port;
}
static void streams(raop_t *raop) {
    raop->mode = RAOP_MODE_AP2;
    raop->callbacks.buffered_start = buffered_begin;
    raop->callbacks.buffered_stop = buffered_end;
    raop->callbacks.buffered_formats = 3 << 22;
    /* 0: IPv6. 1: IPv4 that arrives on an IPv6 socket, the same as plain. */
    for (int mapped = 0; mapped < 2; mapped++) {
        raop_conn_t *c = join(raop, mapped ? "::ffff:127.0.0.1" : "::1");
        assert(c->remotelen == (mapped ? 4 : 16) && c->locallen == c->remotelen);
        int good = mapped ? AF_INET : AF_INET6, bad = mapped ? AF_INET6 : AF_INET;
        for (int i = 0; i < 4; i++) {
            static const int types[] = {130, 110, 103};
            unsigned port = i < 3 ? data_port(setup(c, types[i])) : c->event_port;
            assert(port);
            assert(dial(bad, port, SOCK_STREAM) < 0);
            int fd = dial(good, port, SOCK_STREAM);
            assert(fd >= 0);
            if (i == 2) {                       /* buffered sound checks who calls */
                buffered_session_pump(c->buffered_session, 100);
                assert(dial(good, port, SOCK_STREAM) < 0);
            }
            close(fd);
        }
        if (mapped) {
            unsigned char ip[] = {127, 0, 0, 1};
            raop_conn_t *plain = conn_init(raop, ip, 4, ip, 4);
            assert(same_sender(&plain->sender, &c->sender));
            conn_destroy(plain);
        }
        conn_destroy(c);
    }
    /* The same link-local address on two interfaces is two devices. */
    sender_t a = {.owner.length = 16}, b;
    assert(netaddr_parse("fe80::9%1", (unsigned char *)a.owner.peer) == 16);
    b = a;
    assert(same_sender(&a, &b));
    assert(netaddr_parse("fe80::9%2", (unsigned char *)b.owner.peer) == 16 && !same_sender(&a, &b));
    strcpy(a.device, "AA:01"); strcpy(b.device, "AA:01");   /* unless it says so */
    assert(same_sender(&a, &b));
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    addresses();
    raop_callbacks_t cb = {.audio_process = audio, .video_process = video, .video_flush = flush,
        .music_open = music_open, .music_packet = music_packet, .music_tick = music_tick,
        .music_flush = music_tick, .music_close = music_close};
    raop_t *raop = raop_init(8, &cb);
    assert(raop);
    raop_set_log_level(raop, LOGGER_ERR);
    assert(raop_set_classic_audio(raop, 1));
    servers(raop);
    streams(raop);
    raop_destroy(raop);
    puts("ipv6: ok");
    return 0;
}
