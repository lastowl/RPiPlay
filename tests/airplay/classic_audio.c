/* Mac Music's classic route end to end, in memory: FairPlay version 2,
 * ANNOUNCE, text SETUP, then encrypted packets over loopback UDP. The sender
 * is synthetic. It proves our two halves agree, not that Apple's does. */
#define RAOP_CLASSIC_PORT 35987   /* macOS itself listens on 5000 */
#include "raop.c"
#include "fairplay_v2.c"

static char reply[2048], *reply_body;
static int reply_len, opened, closed, packets;
static unsigned char heard[64];
static size_t heard_len;

static void flush_video(void *cls) { (void)cls; }
static int wanted;                          /* RAOP_MUSIC_* */
static void *music_open(int codec, unsigned rate, unsigned spf, unsigned bits) {
    assert(codec == wanted && rate == 44100 && bits == 16);
    assert(spf == (codec == RAOP_MUSIC_AAC ? 1024 : 352));
    opened++;
    return heard;
}
static void music_packet(void *ctx, const uint8_t *data, size_t n) {
    assert(ctx == heard && n <= sizeof(heard));
    memcpy(heard, data, n);
    heard_len = n;
    __sync_fetch_and_add(&packets, 1);
}
static int reserved;
static void music_reserve(void *ctx, unsigned frames) { assert(ctx == heard && frames > 2 * 44100); reserved++; }
static void music_tick(void *ctx) { (void)ctx; }
static void music_flush(void *ctx) { (void)ctx; }
static void music_close(void *ctx) { (void)ctx; closed++; }

static int rtsp(raop_conn_t *conn, const char *target, const char *headers, const void *body, int size) {
    char head[512];
    int n = snprintf(head, sizeof(head), "%s RTSP/1.0\r\nCSeq: 7\r\n%sContent-Length: %d\r\n\r\n",
                     target, headers, size);
    http_request_t *request = http_request_init();
    assert(http_request_consume(request, head, n) == n);
    if (size) assert(http_request_consume(request, body, size) == size);
    assert(http_request_is_complete(request));
    http_response_t *response = NULL;
    conn_request(conn, request, &response);
    const char *wire = http_response_get_data(response, &n);
    assert(n < (int)sizeof(reply));
    memcpy(reply, wire, n);
    reply[n] = 0;
    reply_body = strstr(reply, "\r\n\r\n") + 4;
    reply_len = n - (int)(reply_body - reply);
    http_request_destroy(request);
    http_response_destroy(response);
    return atoi(reply + 9);
}
#define FP "POST /fp-setup"
#define ANN "ANNOUNCE rtsp://localhost/1"
#define SET "SETUP rtsp://localhost/1"
#define SDP_TYPE "Content-Type: application/sdp\r\n"

/* Sender half of the exchange. Leaves both session values for wrap(). */
static uint8_t sent[128], received[128], handshake[164];
static void exchange(raop_conn_t *conn, int mode) {
    uint8_t first[16] = {'F','P','L','Y',2,1,1,0,0,0,0,4,2,0,(uint8_t)mode,0xbb}, *last = handshake;
    assert(rtsp(conn, FP, "", first, 16) == 200 && reply_len == 142 && reply_body[4] == 2);
    assert(!fairplay_v2_decrypt_sap(mode, (uint8_t *)reply_body + 14, received));
    RAND_bytes(sent, sizeof(sent));
    sent[0] = 0;
    sent[1] = 1;
    record_header(last, 3, 152);
    last[12] = mode;
    memcpy(last + 13, "\x8f\x1a\x9c", 3);
    assert(!fairplay_v2_encrypt_sap(mode, sent, last + 16) && !confirmation(sent, received, last + 144));
    assert(rtsp(conn, FP, "", last, 164) == 200 && reply_len == 32 && reply_body[4] == 2);
}

static void wrap(const uint8_t key[16], uint8_t e[72]) {
    uint8_t w[16], mk[20], a[52], x[16];
    unsigned l;
    int n;
    memset(e, 0, 72);
    memcpy(e, "FPLY\1\2\1\0", 8);
    store_be32(e + 8, 60);
    RAND_bytes(e + 16, 16);
    store_be32(e + 32, 16);
    derive_wrapping_key(sent, received, w);
    derive_mac_key(sent, received, mk);
    memcpy(a, e, 36);
    memcpy(a + 36, key, 16);
    HMAC(EVP_sha1(), mk, 20, a, 52, e + 36, &l);
    for (int i = 0; i < 16; i++) x[i] = key[i] ^ e[16 + i];
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    EVP_EncryptInit_ex(c, EVP_aes_128_ecb(), 0, w, 0);
    EVP_CIPHER_CTX_set_padding(c, 0);
    EVP_EncryptUpdate(c, e + 56, &n, x, 16);
    EVP_CIPHER_CTX_free(c);
}

#define AAC "a=fmtp:96 mode=AAC-hbr; sizeLength=13; constantDuration=1024\r\n"
#define FMTP "96 352 0 16 40 10 14 2 255 0 0 44100"
static int make_sdp(char *out, const uint8_t e[72], const uint8_t iv[16], const char *fmtp, int padded) {
    char k[100], v[28];
    EVP_EncodeBlock((uint8_t *)k, e, 72);
    EVP_EncodeBlock((uint8_t *)v, iv, 16);
    if (!padded) *strchr(v, '=') = 0;
    return sprintf(out, "v=0\r\no=iTunes 1 0 IN IP4 127.0.0.1\r\ns=iTunes\r\nm=audio 0 RTP/AVP 96\r\n"
                   "a=rtpmap:96 AppleLossless\r\na=fmtp:%s\r\na=fpaeskey:%s\r\na=aesiv:%s\r\n", fmtp, k, v);
}

static int udp(unsigned short *port) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t n = sizeof(a);
    assert(!bind(fd, (void *)&a, n) && !getsockname(fd, (void *)&a, &n));
    *port = ntohs(a.sin_port);
    return fd;
}

static void play(raop_conn_t *conn, int data_port, const uint8_t key[16], const uint8_t iv[16], int seq) {
    /* 40 bytes: two whole blocks encrypted, the 8-byte tail sent in clear. */
    uint8_t plain[40], packet[52] = {0x80, 0x60, seq >> 8, seq, 0, 0, 1, 96};
    int n, before = packets;
    RAND_bytes(plain, sizeof(plain));
    memcpy(packet + 12, plain, 40);
    if (key) {
        EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
        EVP_EncryptInit_ex(c, EVP_aes_128_cbc(), 0, key, iv);
        EVP_CIPHER_CTX_set_padding(c, 0);
        EVP_EncryptUpdate(c, packet + 12, &n, plain, 32);
        EVP_CIPHER_CTX_free(c);
    }
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(data_port),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    unsigned short unused;
    int fd = udp(&unused);
    /* Redundant copies: each packet is heard once. */
    for (int i = 0; i < 3; i++)
        assert(sendto(fd, packet, sizeof(packet), 0, (void *)&to, sizeof(to)) == sizeof(packet));
    for (int i = 0; i < 200 && packets == before; i++) usleep(10000);
    usleep(20000);
    close(fd);
    assert(packets == before + 1 && heard_len == 40 && !memcmp(heard, plain, 40));
    assert(conn->raop_rtp);
}

static void sdp_cases(void) {
    uint8_t e[72] = {1}, iv[16] = {2};
    char sdp[1024], bad[1100];
    raop_classic_audio_t a;
    for (int padded = 0; padded < 2; padded++) {
        int n = make_sdp(sdp, e, iv, FMTP, padded);
        assert(!raop_classic_parse_sdp(sdp, n, &a) && !memcmp(a.ekey, e, 72) && !memcmp(a.iv, iv, 16));
    }
    int n = make_sdp(sdp, e, iv, FMTP, 0);
    for (int i = 0; i < n; i++) (void)raop_classic_parse_sdp(sdp, i, &a);  /* every truncation */
    assert(raop_classic_parse_sdp(sdp, n - 8, &a) == RAOP_CLASSIC_INVALID);
    sprintf(bad, "%sa=aesiv:AAAA\r\n", sdp);
    assert(raop_classic_parse_sdp(bad, strlen(bad), &a) == RAOP_CLASSIC_INVALID);
    sprintf(bad, "%s", sdp);
    *strstr(bad, "fpaeskey") = 'x';         /* an IV without its key */
    assert(raop_classic_parse_sdp(bad, strlen(bad), &a) == RAOP_CLASSIC_INVALID);
    sprintf(bad, "%sa=rsaaeskey:AAAA\r\n", sdp);
    assert(raop_classic_parse_sdp(bad, strlen(bad), &a) == RAOP_CLASSIC_UNSUPPORTED);
    const struct { const char *lines; int result, codec; } plain[] = {
        {"a=rtpmap:96 AppleLossless\r\na=fmtp:" FMTP "\r\n", 0, RAOP_MUSIC_ALAC},
        {"a=rtpmap:96 L16/44100/2\r\n", 0, RAOP_MUSIC_PCM},
        {"a=rtpmap:96 mpeg4-generic/44100/2\r\n" AAC, 0, RAOP_MUSIC_AAC},
        {"a=rtpmap:96 mpeg4-generic/44100/2\r\na=fmtp:96 mode=AAC-eld; constantDuration=480\r\n", RAOP_CLASSIC_UNSUPPORTED, 0},
        {"a=rtpmap:96 mpeg4-generic/44100/2\r\na=fmtp:96 mode=AAC-hbr; constantDuration=960\r\n", RAOP_CLASSIC_UNSUPPORTED, 0},
        {"a=rtpmap:96 mpeg4-generic/48000/2\r\n" AAC, RAOP_CLASSIC_UNSUPPORTED, 0},
        {"a=rtpmap:96 mpeg4-generic/44100/2\r\na=fmtp:96\r\n", 0, RAOP_MUSIC_AAC},
        {"a=rtpmap:96 L16/44100/1\r\n", RAOP_CLASSIC_UNSUPPORTED, 0},
        {"a=rtpmap:96 AppleLossless\r\n", RAOP_CLASSIC_INVALID, 0}, {"v=0\r\n", RAOP_CLASSIC_INVALID, 0}};
    for (unsigned i = 0; i < sizeof(plain) / sizeof(*plain); i++) {
        assert(raop_classic_parse_sdp(plain[i].lines, strlen(plain[i].lines), &a) == plain[i].result);
        if (!plain[i].result) assert(!a.encrypted && a.codec == plain[i].codec);
    }
    const char *formats[] = {"96 352 0 24 40 10 14 2 255 0 0 44100", "96 352 0 16 40 10 14 2 255 0 0 48000",
                             "96 4096 0 16 40 10 14 2 255 0 0 44100"};
    for (int i = 0; i < 3; i++) {
        n = make_sdp(sdp, e, iv, formats[i], 0);
        assert(raop_classic_parse_sdp(sdp, n, &a) == RAOP_CLASSIC_UNSUPPORTED);
    }
    n = make_sdp(sdp, e, iv, "96 352 0 16", 0);
    assert(raop_classic_parse_sdp(sdp, n, &a) == RAOP_CLASSIC_INVALID);
    unsigned short c, t;
    assert(!raop_classic_parse_transport("RTP/AVP/UDP;unicast;control_port=6001; timing_port=6002", &c, &t) &&
           c == 6001 && t == 6002);
    const char *bad_transport[] = {"RTP/AVP/UDP;control_port=6001", "RTP/AVP/UDP;control_port=0;timing_port=1",
        "RTP/AVP/UDP;control_port=70000;timing_port=1", "RTP/AVP/UDP;control_port=1x;timing_port=1",
        "RTP/AVP/UDP;control_port=1;control_port=2;timing_port=1", "RTP/AVP/TCP;control_port=1;timing_port=1", NULL};
    for (int i = 0; i < 7; i++) assert(raop_classic_parse_transport(bad_transport[i], &c, &t));
}

static void audio(void *c, raop_ntp_t *n, aac_decode_struct *d) { (void)c; (void)n; (void)d; }
static void video(void *c, raop_ntp_t *n, h264_decode_struct *d) { (void)c; (void)n; (void)d; }

/* The extra listener exists only in this mode, and serves the same requests. */
static void listener(int enabled) {
    raop_callbacks_t cb = {.audio_process = audio, .video_process = video,
                           .video_flush = flush_video, .music_open = music_open};
    raop_t *raop = raop_init(4, &cb);
    assert(raop);
    raop_set_log_level(raop, LOGGER_ERR);
    assert(raop_set_classic_audio(raop, enabled) == enabled);
    unsigned short port = 0;
    assert(raop_start(raop, &port) > 0);
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(RAOP_CLASSIC_PORT),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int fd = socket(AF_INET, SOCK_STREAM, 0), n = 0, got;
    assert(!connect(fd, (void *)&to, sizeof(to)) == enabled);
    if (enabled) {
        const char ask[] = "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\n\r\n";
        assert(send(fd, ask, sizeof(ask) - 1, 0) == sizeof(ask) - 1);
        do {
            got = recv(fd, reply + n, sizeof(reply) - 1 - n, 0);
            assert(got > 0);
            reply[n += got] = 0;
        } while (!strstr(reply, "\r\n\r\n"));
        assert(!strncmp(reply, "RTSP/1.0 200", 12) && strstr(reply, "ANNOUNCE"));
    }
    close(fd);
    raop_destroy(raop);
}

/* Clear and encrypted PCM and AAC, from a sender that just asks. */
static void other_formats(raop_t *server, int fp) {
    static const char *const map[] = {NULL, "a=rtpmap:96 L16/44100/2\r\n",
                                      "a=rtpmap:96 mpeg4-generic/44100/2\r\n" AAC};
    unsigned char ip[] = {127, 0, 0, 1};
    char sdp[1024], transport[160];
    uint8_t key[16], iv[16], e[72];
    raop_conn_t *conn = conn_init(server, ip, 4, ip, 4);
    for (int i = 0; i < 6; i++) {
        unsigned short cport, tport;
        int control = udp(&cport), timing = udp(&tport), data_port, encrypted = i / 3, n, before = opened;
        if (encrypted && !fp) { close(control); close(timing); break; }
        wanted = i % 3;
        if (encrypted) {
            RAND_bytes(key, 16);
            RAND_bytes(iv, 16);
            exchange(conn, 1);
            wrap(key, e);
        }
        n = make_sdp(sdp, e, iv, FMTP, 0);
        if (wanted) {                       /* swap the codec lines */
            char *key_lines = strstr(sdp, "a=fpaeskey"), rest[400];
            strcpy(rest, key_lines);
            strcpy(strstr(sdp, "a=rtpmap"), map[wanted]);
            strcat(sdp, rest);
        }
        if (!encrypted) *strstr(sdp, "a=fpaeskey") = 0;
        n = strlen(sdp);
        sprintf(transport, "Transport: RTP/AVP/UDP;unicast;mode=record;control_port=%d;timing_port=%d\r\n", cport, tport);
        assert(rtsp(conn, ANN, SDP_TYPE, sdp, n) == 200);
        assert(rtsp(conn, SET, transport, NULL, 0) == 200);
        assert(sscanf(strstr(reply, "server_port="), "server_port=%d", &data_port) == 1);
        assert(rtsp(conn, "RECORD rtsp://localhost/1", "", NULL, 0) == 200);
        play(conn, data_port, encrypted ? key : NULL, iv, 100);
        assert(rtsp(conn, "TEARDOWN rtsp://localhost/1", "", NULL, 0) == 200);
        assert(opened == before + 1 && closed == opened);
        close(control);
        close(timing);
    }
    conn_destroy(conn);
    wanted = 0;
}

static music_remote_t *watched;
static int unwatched;
static void *watch_start(struct music_remote *r) { watched = r; return heard; }
static void watch_stop(void *w) { assert(w == heard); unwatched++; }

/* TV volume over the encrypted AirPlay 2 event connection. */
static void event_volume(raop_t *server) {
    unsigned char ip[] = {127, 0, 0, 1}, shared[32] = {9}, in[2048], plain[1024], nonce[12] = {0};
    server->callbacks.volume_watch_start = watch_start;
    server->callbacks.volume_watch_stop = watch_stop;
    raop_conn_t *conn = conn_init(server, ip, 4, ip, 4);
    assert(!event_start(conn, shared, sizeof(shared)));
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(conn->event_port),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int fd = socket(AF_INET, SOCK_STREAM, 0), n = 0, got;
    assert(!connect(fd, (void *)&to, sizeof(to)));
    usleep(300000);
    assert(!watched);                       /* connected, but nothing plays */
    conn->realtime_audio = 1;
    for (int i = 0; i < 100 && !watched; i++) usleep(10000);
    assert(watched == &conn->music_remote);
    music_remote_volume(watched, -15);
    struct timeval wait = {2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
    do {
        assert((got = recv(fd, in + n, sizeof(in) - n, 0)) > 0);
        n += got;
    } while (n < 2 || n < 18 + (in[0] | in[1] << 8));
    int size = in[0] | in[1] << 8;
    assert(size < (int)sizeof(plain) && chacha20_poly1305_decrypt_aad(conn->event_out_key, nonce,
        in, 2, in + 2, size, in + 2 + size, plain) >= 0);
    plain[size] = 0;
    char *body = strstr((char *)plain, "\r\n\r\n") + 4;
    assert(!strncmp((char *)plain, "POST /command RTSP/1.0\r\n", 24));
    plist_t root = NULL;
    double level = 0;
    plist_from_bin(body, size - (int)(body - (char *)plain), &root);
    plist_get_real_val(plist_dict_get_item(root, "volume"), &level);
    assert(level == 0.5);
    plist_free(root);
    conn->realtime_audio = 0;
    for (int i = 0; i < 100 && !unwatched; i++) usleep(10000);
    assert(unwatched == 1);
    conn->realtime_audio = 1;               /* closed while playing */
    usleep(300000);
    conn_destroy(conn);
    assert(unwatched == 2);
    close(fd);
    server->callbacks.volume_watch_start = NULL;
}

int main(void) {
    listener(0);
    listener(1);
    int generated, n;
    unsigned char ip[] = {127, 0, 0, 1};
    char sdp[1024], transport[160];
    uint8_t key[16], iv[16], e[72];
    sdp_cases();

    raop_t server = {0};
    server.logger = logger_init();
    logger_set_level(server.logger, LOGGER_ERR);
    server.pairing = pairing_init_generate("", "", &generated);
    server.callbacks.video_flush = flush_video;

    /* Off, the default: nothing new is offered or accepted. */
    raop_conn_t *off = conn_init(&server, ip, 4, ip, 4);
    uint8_t first[16] = {'F','P','L','Y',2,1,1,0,0,0,0,4,2,0,1,0xbb};
    assert(!raop_set_classic_audio(&server, 1));    /* no music output */
    assert(rtsp(off, FP, "", first, 16) == 501);
    assert(rtsp(off, "OPTIONS *", "", NULL, 0) == 200 && !strstr(reply, "ANNOUNCE"));
    assert(rtsp(off, ANN, SDP_TYPE, "v=0\r\n", 5) == 501);
    assert(rtsp(off, "DESCRIBE rtsp://localhost/1", "", NULL, 0) == 501);
    assert(rtsp(off, "POST /audioMode", "", NULL, 0) == 200);
    assert(raop_get_features(&server) & 0x11);
    conn_destroy(off);
    event_volume(&server);

    server.callbacks.music_open = music_open;
    server.callbacks.music_packet = music_packet;
    server.callbacks.music_tick = music_tick;
    server.callbacks.music_reserve = music_reserve;
    server.callbacks.music_flush = music_flush;
    server.callbacks.music_close = music_close;
    server.mode = RAOP_MODE_AP2;
    assert(!raop_set_classic_audio(&server, 1));
    server.mode = RAOP_MODE_AP1;
    assert(raop_set_classic_audio(&server, 1));
    /* Video links stay on offer beside the music route. */
    assert((raop_get_features(&server) & 0x11) == 0x11);

    raop_conn_t *conn = conn_init(&server, ip, 4, ip, 4);
    assert(rtsp(conn, "OPTIONS *", "Apple-Challenge: AAAA\r\n", NULL, 0) == 200 && strstr(reply, "Public: ANNOUNCE"));

    /* Sequencing: the version 3 rules hold for version 2 as well. */
    uint8_t last[164] = {'F','P','L','Y',2,1,3,0,0,0,0,152};
    assert(rtsp(conn, FP, "", last, 164) == 455);
    assert(rtsp(conn, FP, "", first, 16) == 200);
    assert(rtsp(conn, FP, "", last, 164) == 400);   /* bad confirmation resets */
    assert(rtsp(conn, FP, "", last, 164) == 455);
    first[4] = 3;
    assert(rtsp(conn, FP, "", first, 16) == 200);
    assert(rtsp(conn, FP, "", last, 164) == 455);   /* versions cannot be mixed */

    exchange(conn, 1);
    assert(rtsp(conn, FP, "", handshake, 164) == 455);   /* a replay ends the exchange */

    RAND_bytes(key, 16);
    RAND_bytes(iv, 16);
    for (int mode = 0; mode < 4; mode++) {
        unsigned short cport, tport;
        int control = udp(&cport), timing = udp(&tport), data_port;
        exchange(conn, mode);
        wrap(key, e);
        n = make_sdp(sdp, e, iv, FMTP, mode & 1);
        assert(rtsp(conn, ANN, "Content-Type: text/plain\r\n", sdp, n) == 415);
        sprintf(transport, "Transport: RTP/AVP/UDP;unicast;interleaved=0-1;mode=record;"
                "control_port=%d;timing_port=%d\r\n", cport, tport);
        assert(!conn->classic_announced);
        assert(rtsp(conn, ANN, SDP_TYPE, sdp, n) == 200 && !memcmp(conn->classic_key, key, 16));
        assert(rtsp(conn, SET, "Transport: RTP/AVP/TCP;unicast\r\n", NULL, 0) == 461);
        assert(rtsp(conn, SET, transport, NULL, 0) == 200);
        assert(sscanf(strstr(reply, "server_port="), "server_port=%d", &data_port) == 1 && data_port);
        assert(rtsp(conn, SET, transport, NULL, 0) == 455);
        assert(rtsp(conn, ANN, SDP_TYPE, sdp, n) == 455);
        assert(rtsp(conn, "RECORD rtsp://localhost/1", "", NULL, 0) == 200 && strstr(reply, "Audio-Latency: 11025\r\n"));
        play(conn, data_port, key, iv, 100);
        assert(rtsp(conn, "FLUSH rtsp://localhost/1", "RTP-Info: seq=200;rtptime=0\r\n", NULL, 0) == 200);
        usleep(50000);
        play(conn, data_port, key, iv, 200);
        assert(rtsp(conn, "TEARDOWN rtsp://localhost/1", "", NULL, 0) == 200);
        assert(!conn->raop_rtp && !conn->raop_ntp && !conn->classic_announced);
        assert(opened == mode + 1 && closed == mode + 1);
        assert(rtsp(conn, ANN, SDP_TYPE, sdp, n) == 455);   /* the old exchange is spent */
        close(control);
        close(timing);
    }

    /* A damaged key never reaches the audio path, and access control applies. */
    exchange(conn, 1);
    wrap(key, e);
    e[60] ^= 1;
    n = make_sdp(sdp, e, iv, FMTP, 0);
    assert(rtsp(conn, ANN, SDP_TYPE, sdp, n) == 455 && !conn->classic_announced);
    server.access = RAOP_ACCESS_PIN;
    assert(rtsp(conn, ANN, SDP_TYPE, sdp, n) == 470);
    server.access = RAOP_ACCESS_OPEN;

    /* Disconnecting mid-stream releases everything. */
    exchange(conn, 1);
    wrap(key, e);
    n = make_sdp(sdp, e, iv, FMTP, 0);
    assert(rtsp(conn, ANN, SDP_TYPE, sdp, n) == 200 && rtsp(conn, SET, transport, NULL, 0) == 200);
    conn_destroy(conn);
    assert(opened == 5 && closed == 5 && reserved == 5);
    other_formats(&server, 1);

    /* Hybrid takes such a session, but never invites one. */
    server.mode = RAOP_MODE_HYBRID;
    assert(!raop_set_classic_audio(&server, 1));
    conn = conn_init(&server, ip, 4, ip, 4);
    first[4] = 2;
    assert(rtsp(conn, FP, "", first, 16) == 501);
    assert(rtsp(conn, "OPTIONS *", "", NULL, 0) == 200 && !strstr(reply, "ANNOUNCE"));
    conn_destroy(conn);
    other_formats(&server, 0);
    server.access = RAOP_ACCESS_PIN;
    conn = conn_init(&server, ip, 4, ip, 4);
    assert(rtsp(conn, ANN, SDP_TYPE, "v=0\r\n", 5) != 200 && !conn->classic_announced);
    conn_destroy(conn);
    pairing_destroy(server.pairing);
    logger_destroy(server.logger);
    puts("classic audio: ok");
    return 0;
}
