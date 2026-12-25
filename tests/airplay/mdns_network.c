/* Address changes and names already in use, on a local socket pair. Nothing
 * reaches the network. */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <ifaddrs.h>
#include <stdlib.h>
static int ends[2];
static volatile uint32_t address;
static uint32_t peer;
static struct sockaddr_in fake_addr;
static struct ifaddrs fake_if, fake6[3];
static struct sockaddr_in6 fake_addr6[3];
static const char *volatile addresses6[3];      /* on the same interface, 9 */
static int fake_getifaddrs(struct ifaddrs **out) {
    fake_addr.sin_family = AF_INET;
    fake_addr.sin_addr.s_addr = address;
    fake_if.ifa_addr = (struct sockaddr *)&fake_addr;
    fake_if.ifa_flags = IFF_UP | IFF_MULTICAST | IFF_RUNNING;
    fake_if.ifa_name = "wlan0";
    fake_if.ifa_next = NULL;
    struct ifaddrs *first = address ? &fake_if : NULL;
    for (int i = 2; i >= 0; i--) {
        if (!addresses6[i]) continue;
        fake_addr6[i].sin6_family = AF_INET6;
        inet_pton(AF_INET6, addresses6[i], &fake_addr6[i].sin6_addr);
        fake6[i].ifa_addr = (struct sockaddr *)&fake_addr6[i];
        fake6[i].ifa_flags = fake_if.ifa_flags;
        fake6[i].ifa_name = "wlan0";
        fake6[i].ifa_next = address ? fake_if.ifa_next : first;
        if (address) fake_if.ifa_next = &fake6[i]; else first = &fake6[i];
    }
    *out = first;
    return 0;
}
static volatile int sent6;
static ssize_t capture(int fd, const void *data, size_t length, int flags,
                       const struct sockaddr *to, socklen_t size) {
    if (to->sa_family == AF_INET6) {
        const struct sockaddr_in6 *a = (const struct sockaddr_in6 *)to;
        char text[64];
        sent6++;
        if (ntohs(a->sin6_port) != 5353 || size != sizeof(*a) ||
            strcmp(inet_ntop(AF_INET6, &a->sin6_addr, text, sizeof(text)), "ff02::fb")) abort();
        return length;          /* the same packet: IPv4 is looked at */
    }
    return send(fd, data, length, flags);
}
static ssize_t from_peer(int fd, void *data, size_t length, int flags,
                         struct sockaddr *from, socklen_t *size) {
    if (from && *size >= sizeof(struct sockaddr_in)) ((struct sockaddr_in *)from)->sin_addr.s_addr = peer;
    return recv(fd, data, length, flags);
}
static int refuse_bind(int fd, const struct sockaddr *a, socklen_t n) { (void)fd; (void)a; (void)n; return 0; }
#define getifaddrs fake_getifaddrs
#define freeifaddrs(x) ((void)(x))
#define if_nametoindex(x) 9
#define sendto capture
#define recvfrom from_peer
#define bind refuse_bind
#define socket(...) dup(ends[0])
#include "dnssd_mdns.c"
enum mirror_probe mirror_profile(void) { return MIRROR_NORMAL; }

/* Another receiver: answers every query with one instance name and host. */
static const char *taken[3], *taken_host;
static volatile int stop;
static void *other(void *arg) {
    uint8_t pkt[MAX_MDNS_PKT];
    (void)arg;
    while (!stop) {
        struct pollfd fd = {ends[1], POLLIN, 0};
        if (poll(&fd, 1, 50) <= 0) continue;
        int n = recv(ends[1], pkt, sizeof(pkt), 0);
        if (n < 12 || pkt[2] & 0x80) continue;
        for (int i = 0; i < 3; i++) {
            if (!taken[i] && !(i == 0 && taken_host)) continue;
            int pos = dns_write_u32(pkt, 0, 0x8400), p;
            pos = dns_write_u32(pkt, pos, 2);
            pos = dns_write_u32(pkt, pos, 0);
            char full[300];
            snprintf(full, sizeof(full), "%s._airplay._tcp.local", taken[i] ? taken[i] : "Unrelated");
            pos = dns_write_name(pkt, pos, full);
            pos = dns_write_u32(pkt, pos, 33 << 16 | 0x8001);
            pos = dns_write_u32(pkt, pos, 120);
            p = pos; pos = dns_write_u16(pkt, pos, 0);
            pos = dns_write_u32(pkt, pos, 0);
            pos = dns_write_u16(pkt, pos, 7001);
            pos = dns_write_name(pkt, pos, taken_host ? taken_host : "other.local");
            dns_write_u16(pkt, p, pos - p - 2);
            pos = dns_write_name(pkt, pos, taken_host ? taken_host : "other.local");
            pos = dns_write_u32(pkt, pos, 1 << 16 | 0x8001);
            pos = dns_write_u32(pkt, pos, 120);
            pos = dns_write_u16(pkt, pos, 4);
            pos = dns_write_u32(pkt, pos, 0xC0000209);
            send(ends[1], pkt, pos, 0);
        }
    }
    return NULL;
}

static void names(const char *want, int want_id) {
    static const char hw[6] = {2, 0, 0, (char)0xAB, 0, 1};
    pthread_t t;
    int err;
    assert(!socketpair(AF_UNIX, SOCK_DGRAM, 0, ends));
    host_id[0] = 0; stop = 0;
    address = inet_addr("192.0.2.1");
    assert(!pthread_create(&t, NULL, other, NULL));
    dnssd_t *d = dnssd_init("TV", 2, hw, 6, &err);
    assert(d);
    settle_names(d);
    int n;
    assert(!strcmp(dnssd_get_name(d, &n), want) && n == (int)strlen(want));
    assert(!strcmp(host_id, want_id ? "ab0001" : ""));
    char host[70];
    service_hostname(host);
    assert(!!strstr(host, "-airplay-ab0001.local") == want_id);
    stop = 1;
    pthread_join(t, NULL);
    dnssd_destroy(d);
    close(ends[0]); close(ends[1]);
    host_id[0] = 0;
}

static uint32_t announced(int timeout) {     /* the A record: the last four bytes */
    uint8_t pkt[MAX_MDNS_PKT];
    uint32_t ip;
    struct pollfd fd = {ends[1], POLLIN, 0};
    if (poll(&fd, 1, timeout) <= 0) return 0;
    int n = recv(ends[1], pkt, sizeof(pkt), 0);
    assert(n > 4);
    memcpy(&ip, pkt + n - 4, 4);
    return ip;
}

static void address_change(void) {
    uint32_t a = inet_addr("192.0.2.1"), b = inet_addr("198.51.100.7");
    assert(!socketpair(AF_UNIX, SOCK_DGRAM, 0, ends));
    address = a;
    DNSServiceRef ref = service_register("TV", "_airplay._tcp", 7001, (const uint8_t *)"\003a=b", 4, NULL);
    assert(ref);
    for (int i = 0; i < 3; i++) assert(announced(1500) == a);
    address = b;
    long long t = mdns_now_ms();
    for (int i = 0; i < 3; i++) assert(announced(4000) == b);
    assert(mdns_now_ms() - t < 6500);
    address = 0;                              /* cable out: say nothing */
    assert(!announced(3000));
    address = b;                              /* and back with the same address */
    assert(announced(3500) == b);
    service_deallocate(ref);
    close(ends[1]); close(ends[0]);
}

/* The address records of one announcement: "A <address>", "AAAA <address>"
 * and "NSEC <types>", each with a space after it. */
static void records(const uint8_t *pkt, int n, char out[400]) {
    uint8_t name[256];
    int pos = 12, count = pkt[6] << 8 | pkt[7];
    char text[64];
    out[0] = 0;
    while (count--) {
        assert((pos = read_name(pkt, n, pos, name)) > 0);
        int type = pkt[pos] << 8 | pkt[pos + 1], size = pkt[pos + 8] << 8 | pkt[pos + 9];
        const uint8_t *data = pkt + (pos += 10);
        size_t used = strlen(out);
        pos += size;
        assert(pos <= n);
        if (type == 1 || type == 28) {
            assert(size == (type == 1 ? 4 : 16));
            inet_ntop(type == 1 ? AF_INET : AF_INET6, data, text, sizeof(text));
            snprintf(out + used, 400 - used, "%s %s ", type == 1 ? "A" : "AAAA", text);
        }
        if (type == 47) {
            int at = read_name(pkt, n, (int)(data - pkt), name);
            used += snprintf(out + used, 400 - used, "NSEC");
            for (int t = 0; t < pkt[at + 1] * 8; t++)
                if (pkt[at + 2 + t / 8] & 0x80 >> t % 8) used += snprintf(out + used, 400 - used, " %d", t);
            snprintf(out + used, 400 - used, " ");
        }
    }
    assert(pos == n);
}
static void expect(int timeout, const char *want) {
    uint8_t pkt[MAX_MDNS_PKT];
    char got[400];
    struct pollfd fd = {ends[1], POLLIN, 0};
    assert(poll(&fd, 1, timeout) == 1);
    int n = recv(ends[1], pkt, sizeof(pkt), 0);
    records(pkt, n, got);
    if (strcmp(got, want)) fprintf(stderr, "got  %s\nwant %s\n", got, want);
    assert(!strcmp(got, want));
}

static void ipv6(void) {
    struct _DNSServiceRef_t ref = {.name = (char *)"TV", .regtype = (char *)"_airplay._tcp", .port = 7001, .sock6 = -1};
    uint8_t pkt[MAX_MDNS_PKT];
    char got[400];
    address = inet_addr("192.0.2.1");
    addresses6[0] = "2001:db8::1";
    addresses6[1] = "fe80::1";
    /* Off, nothing changes, whatever addresses there are. */
    for (classic_host = 0; classic_host < 2; classic_host++) {
        records(pkt, build_announcement(pkt, &ref, 120), got);
        assert(!strcmp(got, classic_host ? "A 192.0.2.1 NSEC 1 " : "A 192.0.2.1 "));
    }
    setenv("RPIPLAY_IPV6", "1", 1);
    for (classic_host = 0; classic_host < 2; classic_host++) {
        records(pkt, build_announcement(pkt, &ref, 120), got);
        assert(!strcmp(got, classic_host ? "A 192.0.2.1 AAAA fe80::1 AAAA 2001:db8::1 NSEC 1 28 "
                                         : "A 192.0.2.1 AAAA fe80::1 AAAA 2001:db8::1 "));
    }
    address = 0;
    records(pkt, build_announcement(pkt, &ref, 120), got);
    assert(!strcmp(got, "AAAA fe80::1 AAAA 2001:db8::1 NSEC 28 "));
    records(pkt, build_announcement(pkt, &ref, 0), got);
    assert(!got[0]);                          /* a goodbye never names addresses */
    classic_host = 0;

    /* The largest packet still fits. */
    static uint8_t txt[MAX_TXT_SIZE];
    char name[64], long_type[] = "_airplay._tcp";
    memset(name, 'n', 63); name[63] = 0;
    ref.name = name; ref.regtype = long_type; ref.txt_data = txt; ref.txt_len = sizeof(txt);
    address = inet_addr("192.0.2.1");
    addresses6[2] = "2001:db8::2";
    snprintf(host_id, sizeof(host_id), "ab0001");
    assert(build_announcement(pkt, &ref, 120) < 1452);
    host_id[0] = 0;
    addresses6[2] = NULL;

    /* A new prefix is announced as a new IPv4 address is, on both. */
    assert(!socketpair(AF_UNIX, SOCK_DGRAM, 0, ends));
    sent6 = 0;
    DNSServiceRef r = service_register("TV", "_airplay._tcp", 7001, (const uint8_t *)"\003a=b", 4, NULL);
    assert(r && r->sock6 >= 0);
    for (int i = 0; i < 3; i++) expect(1500, "A 192.0.2.1 AAAA fe80::1 AAAA 2001:db8::1 ");
    addresses6[0] = "2001:db8:5::1";
    for (int i = 0; i < 3; i++) expect(4000, "A 192.0.2.1 AAAA fe80::1 AAAA 2001:db8:5::1 ");
    addresses6[0] = NULL;
    address = 0;
    expect(4000, "AAAA fe80::1 ");
    assert(sent6 >= 6);
    service_deallocate(r);
    close(ends[1]); close(ends[0]);
    addresses6[1] = NULL;
    unsetenv("RPIPLAY_IPV6");
}

int main(int argc, char **argv) {
    char host[70];
    assert(argc == 2);
    if (!strcmp(argv[1], "ipv6")) { ipv6(); return 0; }
    if (!strcmp(argv[1], "address")) { address_change(); return 0; }
    names("TV", 0);                           /* nobody else */
    taken[0] = "Another TV";
    names("TV", 0);                           /* a different name */
    taken[0] = "tv";
    names("TV (2)", 0);                       /* names ignore case */
    taken[1] = "TV (2)";
    names("TV (3)", 0);
    taken[0] = taken[1] = NULL;
    service_hostname(host);
    taken_host = host;
    names("TV", 1);                           /* only the host name clashes */
    /* broken packets */
    uint8_t w[256], bad[64] = {0, 0, 0x84, 0, 0, 0, 0, 9, 0, 0, 0, 0, 0xC0, 12};
    assert(read_name(bad, 14, 12, w) == -1);
    for (int n = 0; n < 64; n++) names_claimed(bad, n, (const uint8_t *)"\001a", (const uint8_t *)"\001b");
    return 0;
}
