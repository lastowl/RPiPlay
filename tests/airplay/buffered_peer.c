/* Compile the private handlers, discard unrelated receiver sections at link time. */
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
/* This receiver's interface: 3, with a link-local, a routed and an IPv4 address */
static int own_addresses(struct ifaddrs **);
#define getifaddrs own_addresses
#define freeifaddrs(x) ((void)(x))
#define if_nametoindex(x) 3
#include "raop.c"

static struct sockaddr_storage own[3];
static struct ifaddrs links[3];
static int own_addresses(struct ifaddrs **out) {
    static const char *const text[] = {"fe80::fe%3", "2001:db8:0:1::fe", "10.1.2.254"};
    for (int i = 0; i < 3; i++) {
        unsigned char a[16];
        int n = netaddr_parse(text[i], a);
        assert(n && netaddr_sockaddr(&own[i], a, n, 0));
        links[i].ifa_name = "wlan0";
        links[i].ifa_addr = (struct sockaddr *)&own[i];
        links[i].ifa_next = i < 2 ? &links[i+1] : NULL;
    }
    *out = links;
    return 0;
}

static int attempts, fail;
struct ptp_s { int dummy; };
static ptp_t clock_stub;
static ptp_address_t installed[PTP_MAX_PEERS];
static size_t installed_count;
static int updates;

static int is_peer(int i, const char *text) {
    uint8_t want[16];
    int n = netaddr_parse(text, want);
    return n && installed[i].length == n && !memcmp(installed[i].bytes, want, n);
}

void ptp_set_peers(ptp_t *ptp, const ptp_address_t *addresses, size_t count)
{
    assert(ptp == &clock_stub && count <= PTP_MAX_PEERS);
    if (count) memcpy(installed, addresses, count * sizeof(*addresses));
    installed_count = count;
    updates++;
}

static void send_list(raop_conn_t *c, plist_t list, int expected, int extended)
{
    int before = updates;
    char *body = NULL;
    uint32_t n = 0;
    plist_to_bin(list, &body, &n);
    assert(body && n > 40);
    assert(buffered_set_peers(c, body, n, extended) == expected);
    assert(updates == before + (expected >= 0));
    if (expected >= 0) assert(installed_count == (size_t)expected);
    plist_mem_free(body);
}

static void send_peers(raop_conn_t *c, plist_t list, int expected) {
    send_list(c,list,expected,0);
}

static void extended_peers(raop_conn_t *c) {
    plist_t peers = plist_new_array();
    const char *v4[] = {"10.1.2.3", "10.1.2.254", "10.1.2.8"};
    for (unsigned i=0; i<3; ++i) {
        plist_t entry = plist_new_dict(), addresses = plist_new_array();
        plist_dict_set_item(entry,"ClockID",plist_new_uint(i ? 0 : UINT64_MAX-123));
        plist_dict_set_item(entry,"Addresses",addresses);
        plist_array_append_item(addresses,plist_new_string("fe80::1"));
        if (!i) plist_array_append_item(addresses,plist_new_string("10.1.2.9"));
        plist_array_append_item(addresses,plist_new_string(v4[i]));
        plist_array_append_item(peers,entry);
        send_list(c,peers,i==2,1);
    }
    assert(is_peer(0, "10.1.2.8") && c->group_volume);
    send_list(c,peers,-1,0);
    c->hap_active = 0;
    send_list(c,peers,-1,1);
    c->hap_active = 1;
    plist_t bad = plist_new_dict();
    plist_array_append_item(peers,bad);
    send_list(c,peers,-1,1);
    plist_t list = plist_new_array();
    plist_dict_set_item(bad,"Addresses",list);
    send_list(c,peers,-1,1);
    plist_array_append_item(list,plist_new_string("10.1.3.1"));
    send_list(c,peers,-1,1);
    assert(installed_count == 1 && c->group_volume);
    plist_free(peers);
    peers = plist_new_array();
    send_list(c,peers,0,1);
    assert(!c->group_volume);
    plist_free(peers);
}

/* Exercise httpd's key-install callback and its gate independently of
 * cryptography. Synthetic state is private to this test translation unit. */
static int ready;
int hap_pairing_mfi_m4_available(void) { return 0; }
int hap_pairing_get_shared(hap_pairing_t *h, uint8_t *out, int cap)
{
    assert(h && cap >= 32);
    if (!ready) return -1;
    memset(out, 1, 32);
    return 32;
}

void hap_control_keys(const uint8_t *shared, int len, uint8_t read_key[32], uint8_t write_key[32])
{
    assert(len == 32 && shared[0] == 1);
    memset(read_key, 2, 32);
    memset(write_key, 3, 32);
}

/* Fake endpoints let us check routing without invoking LG master volume. */
struct buffered_session { float level; };
void buffered_session_set_volume(buffered_session_t *s, float db) { s->level = db; }
static int master_calls;
static float master_get(void *cls) { (void)cls; master_calls++; return -15; }
static void master_set(void *cls, float db) { (void)cls; assert(db == -9); master_calls++; }

static void check_levels(raop_conn_t *c, plist_t list)
{
    raop_conn_t other = *c;
    c->raop->callbacks.audio_get_volume = master_get;
    c->raop->callbacks.audio_set_volume = master_set;
    assert(receiver_volume(c) == 0 && receiver_volume(&other) == 0);
    set_receiver_volume(c,-12);
    assert(receiver_volume(c) == -12 && receiver_volume(&other) == 0);
    buffered_session_t a = {c->group_db}, b = {0};
    c->buffered_session = &a;
    other.buffered_session = &b;
    set_receiver_volume(&other,-18);
    assert(a.level == -12 && b.level == -18);
    set_receiver_volume(c,-144);
    assert(receiver_volume(c) == -144 && a.level == -144 && b.level == -18);
    send_peers(c,list,0);
    assert(receiver_volume(c) == -144 && !master_calls);
    set_receiver_volume(c,-6);
    assert(a.level == -6 && receiver_volume(&other) == -18 && !master_calls);
    c->buffered_session = NULL;
    send_peers(c,list,0);
    assert(receiver_volume(c) == -15);
    set_receiver_volume(c,-9);
    assert(master_calls == 2);
    c->realtime_audio = c->realtime_video = 1;
    c->group_peers = 1;
    update_volume_route(c);
    assert(!c->group_volume && !c->group_db);
    c->realtime_video = 0;
    update_volume_route(c);
    assert(!c->group_volume);
    c->realtime_audio = 0;
    update_volume_route(c);
    assert(c->group_volume);
    c->group_peers = 0;
    update_volume_route(c);
    assert(!c->group_volume);
    /* A single physical endpoint keeps device volume through both
     * transitions, without applying the same dB value twice. */
    c->raop->callbacks.buffered_device_volume = 1;
    c->group_peers = 1;
    update_volume_route(c);
    assert(!c->group_volume && master_calls == 2);
    a.level = 0;
    c->buffered_session = &a;
    update_volume_route(c);
    assert(receiver_volume(c) == -15);
    set_receiver_volume(c,-9);
    assert(master_calls == 4 && a.level == 0);
    send_peers(c,list,0);
    assert(master_calls == 4 && !c->group_volume);
    set_receiver_volume(c,-9);
    assert(master_calls == 5 && a.level == 0);
    c->buffered_session = NULL;
    c->raop->callbacks.buffered_device_volume = 0;
    c->raop->callbacks.audio_set_volume = NULL;
    c->raop->callbacks.audio_get_volume = NULL;
}

static void check_peers(raop_conn_t *c)
{
    plist_t list = plist_new_array();
    const char *addresses[] = {"10.1.2.3", "10.1.2.254", "10.1.2.5", "fe80::1",
                               "10.1.2.5", "10.1.2.7"};
    for (size_t i = 0; i < sizeof(addresses)/sizeof(*addresses); i++)
        plist_array_append_item(list, plist_new_string(addresses[i]));
    send_peers(c, list, -1);
    c->authenticated = 1;
    send_peers(c, list, -1);
    uint8_t out[32], in[32];
    c->hap = &ready;
    c->hap_pending = 1;
    send_peers(c, list, -1);
    assert(conn_hap(c) && !c->hap_pending);
    assert(conn_hap_keys(c, out, in) < 0 && !c->hap_active);
    send_peers(c, list, -1);
    ready = 1;
    assert(!conn_hap_keys(c, out, in) && c->hap_active);
    c->authenticated = 0;
    send_peers(c, list, -1);
    c->authenticated = 1;
    c->ptp = NULL;
    send_peers(c, list, -1);
    c->ptp = &clock_stub;
    c->raop->mode = RAOP_MODE_AP1;
    send_peers(c, list, -1);
    c->raop->mode = RAOP_MODE_AP2;
    send_peers(c, list, 2);
    assert(is_peer(0, "10.1.2.5") && is_peer(1, "10.1.2.7"));
    assert(buffered_set_peers(c, NULL, 0,0) < 0);
    assert(buffered_set_peers(c, "bplist00", -1,0) < 0);
    assert(buffered_set_peers(c, "bplist00", 4097,0) < 0);
    char invalid[64] = "bplist00";
    assert(buffered_set_peers(c, invalid, sizeof(invalid),0) < 0);
    assert(updates == 1);
    const char *bad[] = {"10.1.2.0", "10.1.2.255", "10.1.3.1", "224.0.1.129",
                         "localhost", "10.1.2.5:319", "127.0.0.1", ""};
    for (size_t i = 0; i < sizeof(bad)/sizeof(*bad); ++i) {
        plist_array_append_item(list, plist_new_string(bad[i]));
        send_peers(c, list, -1);
        plist_array_remove_item(list, plist_array_get_size(list)-1);
    }
    plist_array_append_item(list, plist_new_uint(3));
    send_peers(c, list, -1);
    plist_free(list);
    list = plist_new_dict();
    send_peers(c, list, -1);
    plist_free(list);
    list = plist_new_array();
    for (int i = 0; i <= PTP_MAX_PEERS; ++i) {
        char address[16];
        snprintf(address, sizeof(address), "10.1.2.%d", 20+i);
        plist_array_append_item(list, plist_new_string(address));
    }
    send_peers(c, list, -1);
    assert(installed_count == 2 && updates == 1);
    plist_array_remove_item(list, PTP_MAX_PEERS);
    send_peers(c, list, PTP_MAX_PEERS);
    plist_free(list);
    list = plist_new_array();
    check_levels(c, list);
    for (int i = 0; i < 65; ++i) plist_array_append_item(list, plist_new_string("10.1.2.5"));
    send_peers(c, list, -1);
    plist_free(list);
}

static unsigned applied_delay;
static const char *sender_text = "10.1.2.3";
ptp_t *ptp_start(logger_t *logger, const char *ip, unsigned delay_ns)
{
    (void)logger;
    assert(!strcmp(ip, sender_text));
    applied_delay = delay_ns;
    attempts++;
    return fail ? NULL : &clock_stub;
}

static void *start(void *cls, struct buffered_session *s, ptp_t *ptp) { return NULL; }
static int stopped, closed_session, replaceable;
static void stop(void *handle) { assert(handle); stopped++; }
void logger_log(logger_t *logger, int level, const char *fmt, ...) {}
int buffered_session_can_replace(buffered_session_t *s) { assert(s); return replaceable; }
void buffered_session_close(buffered_session_t *s) {
    assert(s && stopped==closed_session+1);
    closed_session++;
}

static void check_route_retry(raop_conn_t c) {
    buffered_session_t s = {0};
    assert(buffered_route_available(&c));
    c.buffered_session = &s;
    c.buffered_handle = &s;
    c.group_peers = 1;
    c.group_volume = 1;
    c.group_db = -18;
    assert(!buffered_route_available(&c));
    assert(c.buffered_session == &s && !stopped);
    replaceable = 1;
    assert(buffered_route_available(&c));
    assert(!c.buffered_session && !c.buffered_handle && c.group_db == -18);
    assert(buffered_route_available(&c) && stopped == 1 && closed_session == 1);
    c.buffered_session = &s;
    c.buffered_handle = &s;
    c.group_peers = 0;
    assert(buffered_route_available(&c) && !c.group_volume && !c.group_db);
    assert(stopped == 2 && closed_session == 2);
}

static void check(raop_conn_t *c, plist_t req, int expected_ptp, int expected_peer)
{
    plist_t res = plist_new_dict();
    assert(setup_buffered_ptp(c, req, res) == expected_ptp);
    plist_t peer = plist_dict_get_item(res, "timingPeerInfo");
    assert(!!peer == expected_peer);
    if (peer) {
        plist_t addresses = plist_dict_get_item(peer, "Addresses");
        assert(plist_array_get_size(addresses) == 1);
        assert(!plist_string_val_compare(plist_array_get_item(addresses, 0), "10.1.2.254"));
        assert(!plist_string_val_compare(plist_dict_get_item(peer, "ID"), "10.1.2.254"));
    }
    plist_free(res);
}

/* An IPv6 sender: PTP follows it, the reply names our address without the
 * interface, and the group keeps the addresses that are within reach. */
static void ipv6(raop_conn_t c, plist_t req, const char *local, const char *remote, const char *shown) {
    unsigned char here[16], there[16];
    assert(netaddr_parse(local, here) == 16 && netaddr_parse(remote, there) == 16);
    c.local = here;
    c.remote = there;
    c.locallen = c.remotelen = 16;
    c.ptp = NULL;
    sender_text = remote;
    int before = attempts;
    plist_t res = plist_new_dict(), info;
    assert(setup_buffered_ptp(&c, req, res) == 1 && attempts == before + 1);
    assert((info = plist_dict_get_item(res, "timingPeerInfo")));
    assert(!plist_string_val_compare(plist_array_get_item(plist_dict_get_item(info, "Addresses"), 0), shown));
    assert(!plist_string_val_compare(plist_dict_get_item(info, "ID"), shown));
    plist_free(res);

    static const char *const entries[3][5] = {
        {"fe80::3", "10.1.2.3", "2001:db8:0:1::3"},                 /* the sender */
        {"fe80::fe", "10.1.2.254"},                                 /* this TV */
        {"fe80::5%en0", "2001:db8:0:1::5", "2001:db8:9::5", "10.1.2.5", "8.8.8.8"}};
    plist_t list = plist_new_array();
    for (int i = 0; i < 3; i++) {
        plist_t entry = plist_new_dict(), all = plist_new_array();
        for (int j = 0; j < 5 && entries[i][j]; j++) plist_array_append_item(all, plist_new_string(entries[i][j]));
        plist_dict_set_item(entry, "Addresses", all);
        plist_array_append_item(list, entry);
    }
    send_list(&c, list, 3, 1);
    assert(is_peer(0, "fe80::5%3") && is_peer(1, "2001:db8:0:1::5") && is_peer(2, "10.1.2.5"));
    plist_array_append_item(list, plist_new_dict());
    send_list(&c, list, -1, 1);
    plist_free(list);
    list = plist_new_array();
    plist_array_append_item(list, plist_new_string("fe80::6"));
    send_peers(&c, list, 1);
    assert(is_peer(0, "fe80::6%3"));
    plist_array_append_item(list, plist_new_string("not::an::address"));
    send_peers(&c, list, -1);
    plist_free(list);
    sender_text = "10.1.2.3";
}

static void *open_music(int codec, unsigned rate, unsigned spf, unsigned bits) { return NULL; }

int main(void)
{
    unsigned rate;
    plist_t music = plist_new_dict();
    assert(!realtime_music_format(music, &rate));
    plist_dict_set_item(music,"ct",plist_new_uint(2));
    plist_dict_set_item(music,"sr",plist_new_uint(44100));
    plist_dict_set_item(music,"spf",plist_new_uint(352));
    assert(realtime_music_format(music, &rate) == 16 && rate == 44100);
    for (unsigned bit = 18; bit <= 21; ++bit) {
        unsigned sr = bit < 20 ? 44100 : 48000;
        unsigned depth = bit % 2 ? 24 : 16;
        plist_dict_set_item(music,"sr",plist_new_uint(sr));
        plist_dict_set_item(music,"audioFormat",plist_new_uint(1u<<bit));
        assert(realtime_music_format(music, &rate) == depth && rate == sr);
        plist_dict_set_item(music,"ss",plist_new_uint(40-depth));
        assert(!realtime_music_format(music, &rate) && !rate);
        plist_dict_remove_item(music,"ss");
        plist_dict_set_item(music,"sr",plist_new_uint(92100-sr));
        assert(!realtime_music_format(music, &rate));
    }
    plist_dict_set_item(music,"audioFormat",plist_new_uint(3u<<18));
    assert(!realtime_music_format(music, &rate));
    plist_dict_remove_item(music,"audioFormat");
    plist_dict_set_item(music,"bitDepth",plist_new_uint(24));
    assert(realtime_music_format(music, &rate) == 24);
    plist_dict_set_item(music,"sr",plist_new_uint(96000));
    assert(!realtime_music_format(music, &rate));
    plist_dict_set_item(music,"sr",plist_new_uint(44100));
    plist_dict_set_item(music,"ct",plist_new_uint(8));
    assert(!realtime_music_format(music, &rate));
    plist_free(music);
    unsetenv("RPIPLAY_PROFILE");
    raop_t server = { .mode = RAOP_MODE_AP2 };
    const uint64_t buffered_bits = UINT64_C(3) << 40;
    setenv("RPIPLAY_MUSIC_VERSION_TEST", "1", 1);
    assert(!strcmp(raop_get_srcvers(&server), "220.68"));
    uint64_t original = raop_get_features(&server);
    assert(!(original & buffered_bits));
    assert(!strcmp(raop_get_features_txt(&server), "0x7FCAD0,0x383C846"));
    unsigned char local[] = {10,1,2,254}, remote[] = {10,1,2,3};
    raop_conn_t c = { .raop=&server, .local=local, .locallen=4, .remote=remote, .remotelen=4 };
    plist_t req = plist_new_dict(), formats = plist_new_array();
    plist_t peer = plist_new_dict();
    plist_dict_set_item(peer, "ID", plist_new_string("untrusted"));
    plist_dict_set_item(req, "timingPeerInfo", peer);
    plist_dict_set_item(req, "timingProtocol", plist_new_string("NTP"));
    check(&c, req, 0, 0);
    assert(!attempts);
    plist_dict_set_item(req, "timingProtocol", plist_new_string("PTP"));
    check(&c, req, 0, 0);
    server.callbacks.buffered_formats = UINT64_C(0x100000004);
    server.callbacks.buffered_start = start;
    buffered_add_formats(&c, formats);
    check(&c, req, 0, 0);
    assert(!(raop_get_features(&server) & buffered_bits));
    server.callbacks.buffered_stop = stop;
    check_route_retry(c);
    server.mode = RAOP_MODE_AP1;
    assert(!(raop_get_features(&server) & buffered_bits));
    assert(!strcmp(raop_get_features_txt(&server),"0x5A7FEEE6"));
    buffered_add_formats(&c, formats);
    check(&c, req, 0, 0);
    assert(!plist_array_get_size(formats));
    assert(!strcmp(raop_get_srcvers(&server), "220.68"));
    server.mode = RAOP_MODE_HYBRID;
    assert(!strcmp(raop_get_srcvers(&server), "377.25.06"));
    unsetenv("RPIPLAY_MUSIC_VERSION_TEST");
    assert(!strcmp(raop_get_srcvers(&server), "220.68"));
    assert(raop_get_features(&server) == (original | buffered_bits));
    assert(!strcmp(raop_get_features_txt(&server),"0x7FCAD0,0x383CB46"));
    server.mode = RAOP_MODE_AP2;
    assert(raop_get_features(&server) == (original | buffered_bits));
    /* A code or password: the fixed-code pairing it refuses is not offered. */
    server.access = RAOP_ACCESS_PIN;
    assert(raop_get_features(&server) == ((original | buffered_bits) & ~(1ULL << 48)));
    assert(!strcmp(raop_get_features_txt(&server),"0x7FCAD0,0x382CB46"));
    server.access = RAOP_ACCESS_OPEN;
    buffered_add_formats(&c, formats);
    assert(plist_array_get_size(formats) == 1);
    plist_t f = plist_array_get_item(formats, 0);
    uint64_t value = 0;
    plist_get_uint_val(plist_dict_get_item(f, "type"), &value);
    assert(value == 103);
    plist_get_uint_val(plist_dict_get_item(f, "audioInputFormats"), &value);
    assert(!value);
    plist_get_uint_val(plist_dict_get_item(f, "audioOutputFormats"), &value);
    assert(value == server.callbacks.buffered_formats);
    server.callbacks.music_open = open_music;
    plist_array_remove_item(formats, 0);
    buffered_add_formats(&c, formats);
    assert(plist_array_get_size(formats) == 2);
    f = plist_array_get_item(formats, 0);
    plist_get_uint_val(plist_dict_get_item(f, "type"), &value);
    assert(value == 96);
    plist_get_uint_val(plist_dict_get_item(f, "audioOutputFormats"), &value);
    assert(value == 0x3fffffc);

    /* Narrow the installed mixed offer for a single temporary trial. */
    server.callbacks.buffered_formats = 0xfc0000;
    unsetenv("RPIPLAY_BUFFERED_ALAC_ONLY");
    assert(buffered_offer_mask(&server.callbacks) == 0xfc0000);
    setenv("RPIPLAY_BUFFERED_ALAC_ONLY", "yes", 1);
    assert(buffered_offer_mask(&server.callbacks) == 0xfc0000);
    setenv("RPIPLAY_BUFFERED_ALAC_ONLY", "1", 1);
    plist_free(formats);
    formats = plist_new_array();
    buffered_add_formats(&c, formats);
    assert(plist_array_get_size(formats) == 2);
    for (unsigned i = 0; i < 2; ++i) {
        f = plist_array_get_item(formats, i);
        plist_get_uint_val(plist_dict_get_item(f, "type"), &value);
        assert(value == (i ? 103 : 96));
        plist_get_uint_val(plist_dict_get_item(f, "audioOutputFormats"), &value);
        assert(value == (i ? 0x3c0000 : 0x3fffffc));
    }
    assert(raop_get_features(&server) == (original | buffered_bits));
    server.callbacks.buffered_formats = 0xc40000;
    assert(buffered_offer_mask(&server.callbacks) == 0x40000);
    server.callbacks.buffered_formats = 0xc00000;
    assert(buffered_offer_mask(&server.callbacks) == 0xc00000);
    unsetenv("RPIPLAY_BUFFERED_ALAC_ONLY");

    /* 5.1 is offered; 5.1.2 is still accepted but never offered (macOS picks
     * it and then cannot encode it). Dolby stays out of the numbered list. */
    uint64_t kept = server.callbacks.buffered_formats;
    uint64_t dolby = 31ULL << 49, both = 3ULL << 39;
    server.callbacks.buffered_formats = 0xfc0000 | both | dolby;
    assert(buffered_offer_mask(&server.callbacks) & (1ULL << 40));
    plist_free(formats);
    formats = plist_new_array();
    buffered_add_formats(&c, formats);
    f = plist_array_get_item(formats, 1);
    plist_get_uint_val(plist_dict_get_item(f, "audioOutputFormats"), &value);
    assert(value == (0xfc0000 | 1ULL << 39 | dolby));
    unsetenv("RPIPLAY_STREAM_FORMATS");
    plist_t offer = plist_new_dict();
    offer_stream_formats(&c, offer);
    plist_t numbers = plist_dict_get_item(
        plist_dict_get_item(offer, "supportedAudioFormatsExtended"), "bufferStream");
    static const uint64_t expected[] = {18, 19, 20, 21, 22, 23, 39};
    assert(numbers && plist_array_get_size(numbers) == 7);
    for (unsigned i = 0; i < 7; ++i) {
        plist_get_uint_val(plist_array_get_item(numbers, i), &value);
        assert(value == expected[i]);
    }
    plist_free(offer);
    server.callbacks.buffered_formats = kept;

    c.ptp = NULL;
    fail = 1;
    check(&c, req, 0, 0);
    fail = 0;
    c.remotelen = 5;
    check(&c, req, 0, 0);
    c.remotelen = 4;
    check(&c, req, 1, 1);
    int before = attempts;
    check(&c, req, 1, 1);
    assert(attempts == before);
    local[0] = 0;
    check(&c, req, 0, 0);
    local[0] = 10;
    plist_dict_remove_item(req, "timingProtocol");
    check(&c, req, 1, 1);
    plist_dict_set_item(req, "timingPeerInfo", plist_new_uint(1));
    check(&c, req, 0, 0);
    plist_dict_remove_item(req, "timingPeerInfo");
    check(&c, req, 0, 0);
    plist_dict_set_item(req, "timingProtocol", plist_new_string("PTP"));
    check(&c, req, 1, 0);
    check_peers(&c);
    c.ptp = NULL;
    conn_rtt(&c,0);
    conn_rtt(&c,10001);
    conn_rtt(&c,2400);
    conn_rtt(&c,1200);
    assert(c.rtt_observations == 2 && c.min_rtt_us == 1200);
    plist_t timing = plist_new_dict();
    plist_dict_set_item(timing,"timingProtocol",plist_new_string("PTP"));
    check(&c,timing,1,0);
    assert(!applied_delay);
    c.ptp = NULL;
    conn_rtt(&c,1800);
    check(&c,timing,1,0);
    assert(applied_delay == 600000);
    conn_rtt(&c,100);
    assert(c.min_rtt_us == 1200);
    c.ptp = NULL;
    c.hap_active = 0;
    check(&c,timing,1,0);
    assert(!applied_delay);
    c.hap_active = 1;
    plist_free(timing);
    extended_peers(&c);
    plist_dict_set_item(req, "timingPeerInfo", plist_new_dict());
    ipv6(c, req, "fe80::fe%3", "fe80::3%3", "fe80::fe");
    ipv6(c, req, "2001:db8:0:1::fe", "2001:db8:0:1::3", "2001:db8:0:1::fe");
    uint64_t baseline = raop_get_features(&server);
    setenv("RPIPLAY_PEERSX_TEST","1",1);
    assert(raop_get_features(&server) == (baseline | (1ULL<<52)));
    unsetenv("RPIPLAY_PEERSX_TEST");
    plist_free(req);
    plist_free(formats);
}
