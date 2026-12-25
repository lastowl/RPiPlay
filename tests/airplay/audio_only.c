/* The bridge's way into the core: hybrid, open access, buffered and live
 * music, no video callbacks. Built with and without RPIPLAY_AUDIO_ONLY, never
 * with RPIPLAY_WEBOS. Requests go to the real dispatcher, records to nobody. */
#include <sys/socket.h>
#include <netdb.h>
#include <arpa/inet.h>
#define socket(...) (-1)
#include "dnssd_mdns.c"
#undef socket
#include "raop.c"
#include "hap_pairing.c"

#ifdef RPIPLAY_AUDIO_ONLY
enum { SPEAKER = 1 };
#define HYBRID_FEATURES 0x0381CB44007FCA40ULL
#define AP1_FEATURES 0x1C5A7FCE40ULL
#else
enum { SPEAKER = 0 };
#define HYBRID_FEATURES 0x0383CB46007FCAD0ULL
#define AP1_FEATURES 0x1E5A7FEFF7ULL
enum mirror_probe mirror_profile(void) { return MIRROR_NORMAL; }
#endif

static int opened, buffered;
static void *music_open(int codec, unsigned rate, unsigned spf, unsigned bits) {
    (void)rate; (void)spf; (void)bits;
    __sync_lock_test_and_set(&opened, codec);
    return &opened;
}
static void music_packet(void *c, const uint8_t *d, size_t n) { (void)c; (void)d; (void)n; }
static void music_tick(void *c) { (void)c; }
static void *buffered_begin(void *c, struct buffered_session *s, struct ptp_s *p) { (void)c; (void)s; (void)p; return &buffered; }
static void buffered_end(void *h) { (void)h; buffered++; }
static void audio(void *c, raop_ntp_t *n, aac_decode_struct *d) { (void)c; (void)n; (void)d; }
static void video(void *c, raop_ntp_t *n, h264_decode_struct *d) { (void)c; (void)n; (void)d; }

static const char *value(const uint8_t *txt, int len, const char *key) {
    static char out[8][256];
    static unsigned slot;
    char *text = out[slot++ % 8];
    size_t n = strlen(key);
    for (int i = 0; i < len; i += 1 + txt[i]) {
        if (txt[i] <= n || memcmp(txt + i + 1, key, n) || txt[i + 1 + n] != '=') continue;
        snprintf(text, 256, "%.*s", (int)(txt[i] - n - 1), (const char *)txt + i + n + 2);
        return text;
    }
    return "";
}
static uint64_t mask(const char *text) {
    unsigned lo = 0, hi = 0;
    assert(sscanf(text, "0x%x,0x%x", &lo, &hi) >= 1);
    return (uint64_t)hi << 32 | lo;
}
static int is(plist_t dict, const char *key, const char *text) {
    plist_t n = plist_dict_get_item(dict, key);
    return n && PLIST_IS_STRING(n) && !strcmp(plist_get_string_ptr(n, NULL), text);
}
static uint64_t number(plist_t dict, const char *key) {
    uint64_t v = 0;
    plist_t n = plist_dict_get_item(dict, key);
    if (n && PLIST_IS_UINT(n)) plist_get_uint_val(n, &v);
    return v;
}

/* Send one request. Returns the status and, if wanted, the body. */
static int ask(raop_conn_t *c, const char *line, int rtsp, plist_t body, plist_t *reply) {
    char head[512], *bin = NULL;
    uint32_t size = 0;
    if (body) plist_to_bin(body, &bin, &size), plist_free(body);
    int n = snprintf(head, sizeof(head), "%s %s/1.%d\r\n%sContent-Type: application/x-apple-binary-plist\r\n"
                     "Content-Length: %u\r\n\r\n", line, rtsp ? "RTSP" : "HTTP", !rtsp, rtsp ? "CSeq: 7\r\n" : "", size);
    http_request_t *r = http_request_init();
    assert(http_request_consume(r, head, n) == n);
    if (size) assert(http_request_consume(r, bin, size) == (int)size);
    if (bin) plist_mem_free(bin);
    http_response_t *response = NULL;
    conn_request(c, r, &response);
    http_request_destroy(r);
    assert(response && !http_response_get_disconnect(response));
    const char *wire = http_response_get_data(response, &n);
    int status = atoi(wire + 9), start = 0;
    while (start < n && memcmp(wire + start, "\r\n\r\n", 4)) start++;
    if (reply) {
        *reply = NULL;
        if (!memcmp(wire + start + 4, "bplist00", 8)) plist_from_bin(wire + start + 4, n - start - 4, reply);
        else plist_from_xml(wire + start + 4, n - start - 4, reply);
        assert(*reply);
    }
    http_response_destroy(response);
    return status;
}

static raop_conn_t *join(raop_t *raop) {
    unsigned char ip[] = {127, 0, 0, 1};
    raop_conn_t *c = conn_init(raop, ip, 4, ip, 4);
    hap_pairing_t *h = conn_hap_pairing(c);
    h->have_shared = 1;
    h->vshared_len = 32;
    c->hap_active = c->authenticated = 1;
    return c;
}
static plist_t stream(int type, unsigned format) {
    static const char key[32] = {3};
    plist_t s = plist_new_dict();
    plist_dict_set_item(s, "type", plist_new_uint(type));
    plist_dict_set_item(s, "streamConnectionID", plist_new_uint(77));
    if (format) plist_dict_set_item(s, "audioFormat", plist_new_uint(1u << format));
    plist_dict_set_item(s, "shk", plist_new_data(key, 32));
    return s;
}
/* The types in the reply that got a port, as bits: 1 mirror, 2 live, 4 buffered. */
static int setup(raop_conn_t *c, plist_t first, plist_t second) {
    plist_t root = plist_new_dict(), list = plist_new_array(), reply;
    plist_array_append_item(list, first);
    if (second) plist_array_append_item(list, second);
    plist_dict_set_item(root, "streams", list);
    assert(ask(c, "SETUP rtsp://localhost/1", 1, root, &reply) == 200);
    int got = 0;
    list = plist_dict_get_item(reply, "streams");
    for (unsigned i = 0; i < plist_array_get_size(list); i++) {
        plist_t s = plist_array_get_item(list, i);
        uint64_t type = number(s, "type");
        assert(number(s, "dataPort"));
        got |= type == 110 ? 1 : type == 96 ? 2 : type == 103 ? 4 : 8;
    }
    plist_free(reply);
    return got;
}

/* Discovery, /info and pairing tell the same story, for one hardware address. */
static void identity(raop_t *raop, const char hw[6], uint64_t features, char pi[37]) {
    int error, len;
    dnssd_t *d = dnssd_init("Test", 4, hw, 6, &error);
    raop_set_dnssd(raop, d);
    dnssd_set_features(d, raop_get_features_txt(raop));
    dnssd_set_buffered(d, 1);
    dnssd_set_profile(d, 0, raop_get_model(raop), "0x4", raop_get_srcvers(raop));
    dnssd_register_raop(d, 7000);
    dnssd_register_airplay(d, 7001);
    const uint8_t *txt = (const uint8_t *)dnssd_get_airplay_txt(d, &len);
    const uint8_t *old = d->raop_record.data;
    int oldlen = d->raop_record.len;

    raop_conn_t *c = join(raop);
    plist_t info, server;
    assert(ask(c, "GET /info", 1, NULL, &info) == 200);
    assert(ask(c, "GET /server-info", 0, NULL, &server) == 200);
    assert(raop_get_features(raop) == features && number(info, "features") == features);
    snprintf(pi, 37, "%s", value(txt, len, "pi"));
    assert(strlen(pi) == 36 && is(info, "pi", pi) && !strcmp(((hap_pairing_t *)c->hap)->acc_id, pi));
    const char *model = value(txt, len, "model"), *maker = value(txt, len, "manufacturer");
    assert(is(info, "model", model) && is(server, "model", model) && !strcmp(value(old, oldlen, "am"), model));
    assert(is(info, "manufacturer", maker));
    plist_t os = plist_dict_get_item(info, "OSInfo");
    assert(!!plist_dict_get_item(info, "displays") == !SPEAKER);
    assert(!!plist_dict_get_item(info, "playbackCapabilities") == !SPEAKER);
    if (SPEAKER) {
        assert(mask(value(txt, len, "features")) == features && mask(value(old, oldlen, "ft")) == features);
        assert(number(server, "features") == features);
        char *xml = NULL;
        uint32_t size = 0;
        plist_dict_remove_item(info, "txtAirPlay");
        plist_to_xml(info, &xml, &size);
        assert(!strstr(xml, "LG") && !strstr(xml, "webOS") && !strstr(xml, "AppleTV") && !strstr(xml, "NANO"));
        plist_mem_free(xml);
    } else {
        assert(!strcmp(model, "AppleTV2,1") && !strcmp(maker, "LG Electronics"));
        assert(is(os, "osName", "webOS") && is(os, "osVersion", "2.2.3") && is(server, "osBuildVersion", "12B435"));
        assert(!strcmp(pi, "2e388006-13ba-4041-9a67-25dd4a43d536") && number(server, "features") == 0x27F);
    }
    plist_free(info);
    plist_free(server);
    conn_destroy(c);
    raop->dnssd = NULL;
    dnssd_destroy(d);
}

static void streams(raop_t *raop) {
    raop_conn_t *c = join(raop);
    /* A mirror attempt gets no port and does not end the session. */
    assert(setup(c, stream(110, 0), NULL) == !SPEAKER);
    assert(c->realtime_video == !SPEAKER);
    conn_destroy(c);
    /* Its sound plays as music on a speaker, or goes with the picture. */
    opened = 0;
    c = join(raop);
    assert(setup(c, stream(110, 0), stream(96, LIVE_MIRROR)) == (SPEAKER ? 2 : 3));
    for (int i = 0; SPEAKER && i < 200 && !__sync_fetch_and_add(&opened, 0); i++) usleep(10000);
    conn_destroy(c);        /* without a video_flush callback */
    assert(opened == (SPEAKER ? RAOP_MUSIC_LIVE + LIVE_MIRROR : 0));

    c = join(raop);
    assert(setup(c, stream(103, 22), NULL) == 4 && c->buffered_session);
    conn_destroy(c);
    assert(buffered == 1);
    if (!SPEAKER) return;

    c = join(raop);
    for (int rtsp = 0; rtsp < 2; rtsp++) {
        static const char *const video[] = {"POST /play", "PUT /photo", "POST /reverse", "GET /slideshow-features",
                                            "PUT /slideshows/1", "GET /playback-info", "POST /rate?value=1"};
        for (unsigned i = 0; i < sizeof(video)/sizeof(*video); i++)
            /* the parser itself refuses PUT over RTSP */
            if (!rtsp || strncmp(video[i], "PUT", 3)) assert(ask(c, video[i], rtsp, NULL, NULL) == 404);
    }
    plist_t item = plist_new_dict(), root = plist_new_dict(), params = plist_new_dict(), outer = plist_new_dict();
    plist_dict_set_item(item, "Content-Location", plist_new_string("http://localhost/a.m3u8"));
    plist_dict_set_item(root, "type", plist_new_string("insertPlayQueueItem"));
    plist_dict_set_item(root, "item", item);
    char *bin = NULL;
    uint32_t size = 0;
    plist_to_bin(root, &bin, &size);
    plist_free(root);
    plist_dict_set_item(params, "data", plist_new_data(bin, size));
    plist_dict_set_item(outer, "params", params);
    plist_mem_free(bin);
    assert(ask(c, "POST /command", 1, outer, NULL) == 200 && !c->play_url[0] && !c->fcup_tries);
    conn_destroy(c);
}

/* The TV profile shows the TV's own model. The others never do. */
static void tv_model(raop_t *raop) {
    static const char *const bad[] = {NULL, "", "LG \"TV", "a b", "model=x\n",
                                      "1234567890123456789012345678901234567890"};
    raop_set_tv_model(raop, "49UF850V-ZB");
    assert(!strcmp(raop_get_model(raop), SPEAKER ? AIRPLAY_MODEL : "AppleTV2,1"));
    setenv("RPIPLAY_PROFILE", "tv", 1);
    assert(!strcmp(raop_get_model(raop), SPEAKER ? AIRPLAY_MODEL : "49UF850V-ZB"));
    for (unsigned i = 0; i < sizeof(bad)/sizeof(*bad); i++) {
        raop_set_tv_model(raop, bad[i]);
        assert(!strcmp(raop_get_model(raop), SPEAKER ? AIRPLAY_MODEL : "LG TV"));
    }
    unsetenv("RPIPLAY_PROFILE");
}

int main(void) {
    unsetenv("RPIPLAY_PROFILE");
    unsetenv("RPIPLAY_MUSIC_VERSION_TEST");
    unsetenv("RPIPLAY_PEERSX_TEST");
    raop_callbacks_t cb = {.audio_process = audio, .video_process = video,
        .buffered_start = buffered_begin, .buffered_stop = buffered_end, .buffered_formats = buffered_format_mask(),
        .buffered_device_volume = 1, .music_open = music_open, .music_packet = music_packet,
        .music_tick = music_tick, .music_flush = music_tick, .music_close = music_tick};
    raop_t *raop = raop_init(4, &cb);
    assert(raop);
    raop_set_log_level(raop, LOGGER_ERR);
    raop_set_access(raop, RAOP_ACCESS_OPEN, NULL, NULL);
    raop_set_mode(raop, RAOP_MODE_HYBRID);
    assert(!strcmp(raop_get_srcvers(raop), SPEAKER ? "377.25.06" : "220.68"));

    static const char one[6] = {2, 0, 0, 0, 0, 1}, two[6] = {2, 0, 0, 0, 0, (char)0xfe};
    char a[37], b[37], again[37];
    identity(raop, one, HYBRID_FEATURES, a);
    if (SPEAKER) setenv("RPIPLAY_PROFILE", "tv", 1);        /* must not bring the TV back */
    identity(raop, two, HYBRID_FEATURES, b);
    unsetenv("RPIPLAY_PROFILE");
    identity(raop, one, HYBRID_FEATURES, again);
    assert(!strcmp(a, again) && !strcmp(a, b) == !SPEAKER);
    if (SPEAKER) assert(!strcmp(b, "2e388006-13ba-4041-9a67-0200000000fe"));
    tv_model(raop);
    raop_set_mode(raop, RAOP_MODE_AP1);
    identity(raop, one, AP1_FEATURES, a);
    if (SPEAKER) assert(mask(RAOP_FT) == AP1_FEATURES && mask(AIRPLAY_FEATURES) == AP1_FEATURES);
    raop_set_mode(raop, RAOP_MODE_HYBRID);
    streams(raop);
    raop_destroy(raop);
    return 0;
}
