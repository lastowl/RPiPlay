/* The newest sender that starts to play takes over. Synthetic senders on
 * loopback: the address the receiver sees is chosen by the test. */
#define RAOP_CLASSIC_PORT 35988
#define netutils_get_address seen_address
#include "httpd.c"
#include "raop.c"
#include "hap_pairing.c"
#include <signal.h>

static unsigned char next_peer = 1;         /* set before each connect */
static int remote_turn;
unsigned char *seen_address(void *storage, int *length) {
    static unsigned char ip[2][4] = {{127, 0, 0, 1}, {127, 0, 0, 1}};
    (void)storage;
    *length = 4;
    int n = __sync_fetch_and_xor(&remote_turn, 1);     /* local, then remote */
    if (n) ip[1][3] = next_peer;
    return ip[n];
}

/* The one output. Opening it while someone else holds it is the bug. */
static int output, overlaps, opens, resets, buffered, urls;
static char last_url[64];
static int take_output(void) {
    if (__sync_add_and_fetch(&output, 1) != 1) __sync_fetch_and_add(&overlaps, 1);
    __sync_fetch_and_add(&opens, 1);
    return 1;
}
static void *music_open(int codec, unsigned rate, unsigned spf, unsigned bits) {
    (void)codec; (void)rate; (void)spf; (void)bits;
    take_output();
    return &output;
}
static void music_packet(void *c, const uint8_t *d, size_t n) { (void)c; (void)d; (void)n; }
static void music_tick(void *c) { (void)c; }
static void music_close(void *c) { (void)c; __sync_fetch_and_sub(&output, 1); }
static void *buffered_start(void *c, struct buffered_session *s, struct ptp_s *p) {
    (void)c; (void)s; (void)p;
    take_output();
    buffered++;
    return &buffered;
}
static void buffered_end(void *h) { assert(h == &buffered); buffered--; __sync_fetch_and_sub(&output, 1); }
static void audio(void *c, raop_ntp_t *n, aac_decode_struct *d) { (void)c; (void)n; (void)d; }
static void video(void *c, raop_ntp_t *n, h264_decode_struct *d) { (void)c; (void)n; (void)d; }
static void flush(void *c) { (void)c; }
static void reset(void *c) { (void)c; resets++; last_url[0] = 0; }
static int refuse_cached;
static int control(void *c, video_control_t *cmd) {
    (void)c;
    if (cmd->command == PHOTO_CACHED) return !refuse_cached;
    if (cmd->command == VIDEO_OPEN) {
        urls++;
        snprintf(last_url, sizeof(last_url), "%s", cmd->url);
    }
    return 1;
}

static char reply[2048];
static int request(raop_conn_t *conn, int rtsp, const char *target, const char *headers, const void *body, int size) {
    char head[512];
    int n = snprintf(head, sizeof(head), "%s %s\r\n%s%sContent-Length: %d\r\n\r\n", target,
                     rtsp ? "RTSP/1.0" : "HTTP/1.1", rtsp ? "CSeq: 7\r\n" : "", headers, size);
    http_request_t *r = http_request_init();
    assert(http_request_consume(r, head, n) == n);
    if (size) assert(http_request_consume(r, body, size) == size);
    http_response_t *response = NULL;
    conn_request(conn, r, &response);
    http_request_destroy(r);
    if (!response) return 0;                /* httpd closes the connection */
    const char *wire = http_response_get_data(response, &n);
    assert(n < (int)sizeof(reply));
    memcpy(reply, wire, n);
    reply[n] = 0;
    http_response_destroy(response);
    return atoi(reply + 9);
}

#define ANN "ANNOUNCE rtsp://localhost/1"
#define SET "SETUP rtsp://localhost/1"
#define SDP_TYPE "Content-Type: application/sdp\r\n"
#define SDP "v=0\r\na=rtpmap:96 L16/44100/2\r\n"
#define PORTS "Transport: RTP/AVP/UDP;unicast;mode=record;control_port=9;timing_port=9\r\n"
#define PLIST "Content-Type: application/x-apple-binary-plist\r\n"

static raop_conn_t *join(raop_t *raop, int peer) {
    unsigned char local[] = {127, 0, 0, 1}, remote[] = {127, 0, 0, (unsigned char)peer};
    return conn_init(raop, local, 4, remote, 4);
}
static int classic(raop_conn_t *c, const char *headers) {
    char all[256];
    snprintf(all, sizeof(all), PORTS "%s", headers);
    int status = request(c, 1, ANN, SDP_TYPE, SDP, sizeof(SDP) - 1);
    return status == 200 ? request(c, 1, SET, all, NULL, 0) : status;
}
static int streams(raop_conn_t *c, const char *device, int a, int b) {
    plist_t root = plist_new_dict(), list = plist_new_array();
    if (device) plist_dict_set_item(root, "deviceID", plist_new_string(device));
    for (int i = 0; i < 2; i++) {
        int type = i ? b : a;
        if (!type) continue;
        plist_t s = plist_new_dict();
        static const char key[32] = {3};
        plist_dict_set_item(s, "type", plist_new_uint(type));
        plist_dict_set_item(s, "streamConnectionID", plist_new_uint(77));
        if (type == 96) {
            plist_dict_set_item(s, "ct", plist_new_uint(2));
            plist_dict_set_item(s, "sr", plist_new_uint(44100));
            plist_dict_set_item(s, "spf", plist_new_uint(352));
        }
        if (type == 103) {
            plist_dict_set_item(s, "audioFormat", plist_new_uint(1 << 22));
            plist_dict_set_item(s, "shk", plist_new_data(key, 32));
        }
        plist_array_append_item(list, s);
    }
    plist_dict_set_item(root, "streams", list);
    char *bin = NULL;
    uint32_t n = 0;
    plist_to_bin(root, &bin, &n);
    plist_free(root);
    int status = request(c, 1, SET, PLIST, bin, n);
    plist_mem_free(bin);
    return status;
}
/* What a finished pairing leaves behind. */
static raop_conn_t *join_paired(raop_t *raop, int peer) {
    raop_conn_t *c = join(raop, peer);
    hap_pairing_t *h = conn_hap_pairing(c);
    h->have_shared = 1;
    h->vshared_len = 32;
    memset(h->vshared, peer, 32);
    c->hap_active = c->authenticated = 1;
    return c;
}
static int play(raop_conn_t *c, const char *session, const char *url) {
    char headers[200], body[100];
    snprintf(headers, sizeof(headers), "Content-Type: text/parameters\r\nX-Apple-Session-ID: %s\r\n", session);
    int n = snprintf(body, sizeof(body), "Content-Location: %s\nStart-Position: 0\n", url);
    return request(c, 0, "POST /play", headers, body, n);
}
static int wait_for(int *value, int want) {
    for (int i = 0; i < 300 && __sync_fetch_and_add(value, 0) != want; i++) usleep(10000);
    return __sync_fetch_and_add(value, 0) == want;
}
static int at_end(int fd) {
    char c;
    struct timeval wait = {3, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
    return recv(fd, &c, 1, 0) == 0;
}

static void rules(raop_t *raop) {
    /* B takes over from A. A's late requests and clean-up change nothing. */
    raop_conn_t *a = join(raop, 1), *b = join(raop, 2), *a2 = join(raop, 1), *idle = join(raop, 9);
    int fds[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    conn_socket(a, fds[0]);
    assert(classic(a, "") == 200 && wait_for(&output, 1));
    assert(classic(b, "") == 200 && wait_for(&opens, 2) && output == 1 && !overlaps && resets == 1);
    assert(a->evicted && !conn_playing(a) && a2->evicted && !b->evicted && !idle->evicted);
    char c;
    assert(recv(fds[0], &c, 1, 0) == 0);    /* what A's server thread sees */
    assert(!request(a, 1, "TEARDOWN rtsp://localhost/1", "", NULL, 0));
    assert(!classic(a2, ""));
    conn_destroy(a);
    conn_destroy(a2);
    close(fds[0]);
    close(fds[1]);
    assert(conn_playing(b) && output == 1);
    assert(request(b, 1, "RECORD rtsp://localhost/1", "", NULL, 0) == 200);

    /* Looking around, and every refusal, leave B alone. */
    raop_conn_t *p = join(raop, 3);
    static const uint8_t fp[16] = {'F','P','L','Y',3,1,1,0,0,0,0,4,2,0,1,0xbb};
    assert(request(p, 1, "POST /fp-setup", "", fp, 16) == 200);
    assert(request(p, 1, "OPTIONS *", "", NULL, 0) == 200);
    conn_destroy(p);
    p = join(raop, 3);
    assert(request(p, 1, ANN, SDP_TYPE, SDP, sizeof(SDP) - 1) == 200);   /* not yet a stream */
    assert(request(p, 1, SET, "Transport: RTP/AVP/TCP;unicast\r\n", NULL, 0) == 461);
    conn_destroy(p);
    p = join(raop, 3);
    streams(p, NULL, 110, 96);              /* no key exchange */
    streams(p, NULL, 103, 0);
    assert(play(p, "x", "ftp://no/thing") == 400);
    assert(request(p, 0, "PUT /photo", "", "junk", 4) == 415);
    refuse_cached = 1;
    assert(request(p, 0, "PUT /photo", "X-Apple-AssetAction: displayCached\r\nX-Apple-AssetKey: k\r\n", NULL, 0) == 412);
    refuse_cached = 0;
    raop->access = RAOP_ACCESS_PIN;
    assert(classic(p, "") == 470 && streams(p, NULL, 110, 96) == 470 && play(p, "x", "http://h/v") == 470);
    raop->access = RAOP_ACCESS_OPEN;
    assert(!b->evicted && conn_playing(b) && output == 1 && resets == 1);

    /* A video link takes over from music, a cached picture from a video link. */
    assert(play(p, "x", "http://h/v") == 200 && b->evicted && !output && resets == 2);
    assert(!strcmp(last_url, "http://h/v"));
    raop_conn_t *q = join(raop, 3);         /* same device, another connection */
    assert(play(q, "y", "http://h/w") == 200 && !p->evicted && resets == 2);
    conn_destroy(q);                        /* the video outlives its connection */
    assert(request(idle, 0, "PUT /photo", "X-Apple-AssetAction: displayCached\r\nX-Apple-AssetKey: k\r\n", NULL, 0) == 200);
    assert(p->evicted && resets == 3);
    conn_destroy(p);
    conn_destroy(b);
    conn_destroy(idle);
    assert(!raop->conns && !raop->screen_category);
}

/* One device: any of address, session, deviceID or DACP-ID ties it together. */
static void one_device(raop_t *raop) {
    int start = resets;
    raop_conn_t *a = join(raop, 1), *b = join(raop, 1), *c = join(raop, 2), *d = join(raop, 3);
    assert(classic(a, "DACP-ID: 1234ABCD\r\nX-Apple-Session-ID: s1\r\n") == 200);
    assert(play(b, "other", "http://h/v") == 200);
    assert(request(c, 1, "OPTIONS *", "DACP-ID: 1234ABCD\r\n", NULL, 0) == 200);
    assert(play(c, "s2", "http://h/v") == 200);
    assert(play(d, "s1", "http://h/v") == 200);
    assert(!a->evicted && !b->evicted && !c->evicted && !d->evicted && conn_playing(a) && resets == start);
    conn_destroy(a);
    conn_destroy(b);
    conn_destroy(c);
    conn_destroy(d);
}

/* AirPlay 2: mirroring, its sound, buffered audio, the event connection. */
static void paired(raop_t *raop) {
    raop->mode = RAOP_MODE_AP2;
    raop->callbacks.buffered_start = buffered_start;
    raop->callbacks.buffered_stop = buffered_end;
    raop->callbacks.buffered_formats = 3 << 22;
    int start = resets;
    overlaps = output = opens = 0;
    raop_conn_t *a = join_paired(raop, 1), *b = join_paired(raop, 2), *again = join_paired(raop, 4);
    assert(streams(a, "AA:01", 110, 0) == 200 && streams(a, "AA:01", 130, 0) == 200);
    assert(streams(a, "AA:01", 96, 0) == 200 && wait_for(&output, 1));
    assert(streams(again, "AA:01", 110, 0) == 200);     /* a new address after a reconnect */
    assert(!a->evicted && !again->evicted && a->realtime_video && a->rcs_fd >= 0 && resets == start);
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(a->event_port),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int event = socket(AF_INET, SOCK_STREAM, 0);
    assert(!connect(event, (void *)&to, sizeof(to)));
    usleep(300000);
    assert(streams(b, "BB:02", 130, 0) == 200);         /* remote control is not media */
    assert(streams(b, "BB:02", 0, 0) == 200 && !a->evicted);
    assert(streams(b, "BB:02", 103, 0) == 200 && b->buffered_session);
    assert(a->evicted && again->evicted && output == 1 && buffered == 1 && !overlaps && resets == start + 1);
    conn_destroy(a);
    assert(at_end(event));                              /* A is told */
    conn_destroy(again);
    close(event);
    /* A comes back and wins again. */
    a = join_paired(raop, 1);
    assert(streams(a, "AA:01", 110, 96) == 200 && b->evicted && !buffered && wait_for(&output, 1) && !overlaps);
    conn_destroy(b);
    assert(conn_playing(a) && output == 1);
    conn_destroy(a);
    assert(!output);
    raop->mode = RAOP_MODE_AP1;
    raop->callbacks.buffered_start = NULL;
}

/* --- over the real servers --- */

static int ask(int fd, const char *target, const char *headers, const char *body) {
    char text[1024];
    int n = snprintf(text, sizeof(text), "%s%s\r\n%sContent-Length: %zu\r\n\r\n%s", target,
                     strstr(target, "HTTP") ? "" : " RTSP/1.0\r\nCSeq: 1", headers, strlen(body), body);
    int got = 0, part;
    if (send(fd, text, n, 0) != n) return 0;
    do {
        if ((part = recv(fd, text + got, sizeof(text) - 1 - got, 0)) <= 0) return 0;
        text[got += part] = 0;
    } while (!strstr(text, "\r\n\r\n"));
    return atoi(text + 9);
}

static int dial(unsigned short port, int peer) {
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    next_peer = peer;
    assert(!connect(fd, (void *)&to, sizeof(to)));
    assert(ask(fd, "OPTIONS *", "", "") == 200);     /* accepted: the address is taken */
    return fd;
}
static int start_music(int fd) {
    return ask(fd, ANN, SDP_TYPE, SDP) == 200 ? ask(fd, SET, PORTS, "") : 0;
}

static int go;
static void *racer(void *arg) {
    while (!__sync_fetch_and_add(&go, 0)) {}
    return (void *)(long)start_music(*(int *)arg);
}
static int playing(raop_t *raop) {
    int n = 0;
    MUTEX_LOCK(raop->session_mutex);
    for (raop_conn_t *c = raop->conns; c; c = c->next) n += conn_playing(c);
    MUTEX_UNLOCK(raop->session_mutex);
    return n;
}

static void servers(raop_t *raop) {
    unsigned short port = 0;
    output = overlaps = 0;
    assert(raop_start(raop, &port) > 0);
    unsigned short other = raop_get_airplay_port(raop);
    assert(other != port);
    /* From the other listener's thread, then from the same one. */
    int a = dial(port, 1);
    int b = dial(other, 2);
    assert(start_music(a) == 200 && start_music(b) == 200);
    assert(at_end(a) && playing(raop) == 1);
    close(a);
    int probe = dial(port, 3);              /* Mac Music does this before it plays */
    close(probe);
    usleep(100000);
    assert(ask(b, "POST /feedback", "", "") == 200 && playing(raop) == 1);
    a = dial(other, 1);
    assert(start_music(a) == 200 && at_end(b) && ask(a, "POST /feedback", "", "") == 200);
    close(a);
    close(b);
    for (int i = 0; i < 300 && playing(raop); i++) usleep(10000);

    /* A URL video is told on its reversed connection, which then closes. */
    int link = dial(other, 1), video = dial(other, 1);
    assert(ask(link, "POST /reverse HTTP/1.1", "Upgrade: PTTH/1.0\r\nX-Apple-Purpose: event\r\nX-Apple-Session-ID: v\r\n", "") == 101);
    assert(ask(video, "POST /play HTTP/1.1", "Content-Type: text/parameters\r\nX-Apple-Session-ID: v\r\n",
               "Content-Location: http://h/v\nStart-Position: 0\n") == 200);
    b = dial(port, 2);
    assert(start_music(b) == 200);
    char told[1024];
    int n = 0, got;
    while ((got = recv(link, told + n, sizeof(told) - 1 - n, 0)) > 0) n += got;
    told[n] = 0;
    assert(!got && !strncmp(told, "POST /event HTTP/1.1\r\n", 22) && strstr(told, "X-Apple-Session-ID: v\r\n"));
    assert(strstr(told, "<string>video</string>") && strstr(told, "<string>stopped</string>"));
    assert(at_end(video));
    close(video);
    close(link);
    close(b);

    for (int round = 0; round < 25; round++) {
        for (int i = 0; i < 300 && playing(raop); i++) usleep(10000);
        int fd[2];
        fd[0] = dial(port, 1);
        fd[1] = dial(other, 2);
        pthread_t t[2];
        void *status[2];
        go = 0;
        for (int i = 0; i < 2; i++) pthread_create(&t[i], NULL, racer, &fd[i]);
        go = 1;
        for (int i = 0; i < 2; i++) pthread_join(t[i], &status[i]);
        assert((long)status[0] == 200 && (long)status[1] == 200 && playing(raop) == 1);
        int alive = 0;
        for (int i = 0; i < 2; i++) alive += ask(fd[i], "POST /feedback", "", "") == 200;
        assert(alive == 1);
        close(fd[0]);
        close(fd[1]);
    }
    assert(!overlaps);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);               /* as the webOS renderer does */
    raop_callbacks_t cb = {.audio_process = audio, .video_process = video, .video_flush = flush,
        .output_reset = reset, .video_control = control, .music_open = music_open, .music_packet = music_packet,
        .music_tick = music_tick, .music_flush = music_tick, .music_close = music_close};
    raop_t *raop = raop_init(8, &cb);
    assert(raop);
    raop_set_log_level(raop, LOGGER_ERR);
    assert(raop_set_classic_audio(raop, 1));
    rules(raop);
    one_device(raop);
    paired(raop);
    servers(raop);
    raop_destroy(raop);
    puts("takeover: ok");
    return 0;
}
