/*
 * Standalone mDNS service registration for RPiPlay on webOS
 * Replaces the dns_sd.h / Avahi dependency with raw multicast DNS
 *
 * Implements just enough of the Bonjour API that RPiPlay's dnssd.c interface uses:
 * - DNSServiceRegister / DNSServiceRefDeallocate
 * - TXTRecordCreate / SetValue / GetLength / GetBytesPtr / Deallocate
 */

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <assert.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <ifaddrs.h>
#include <ctype.h>
#include <time.h>

#include "dnssdint.h"
#include "dnssd.h"
#include "global.h"
#include "compat.h"
#include "utils.h"
#include "mirror_test.h"
#include "netaddr.h"

#define MDNS_ADDR "224.0.0.251"
#define MDNS_ADDR6 "ff02::fb"
#define MDNS_PORT 5353
#define MAX_ADDRESSES6 4
#define MAX_DEVICEID 18
#define MAX_SERVNAME 256
#define MAX_MDNS_PKT 1500
#define MAX_TXT_SIZE 512
#define ANNOUNCE_INTERVAL 20
#define ADDRESS_CHECK_MS 2000

/* --- TXT record implementation --- */

typedef struct {
    uint8_t data[MAX_TXT_SIZE];
    uint16_t len;
} txt_record_t;

/* --- mDNS service handle --- */

typedef struct _DNSServiceRef_t {
    int sock, sock6;            /* sock6 is -1 unless IPv6 is on */
    pthread_t thread;
    int stop_pipe[2];
    char *name;
    char *regtype;
    uint16_t port;
    uint8_t *txt_data;
    uint16_t txt_len;
    const txt_record_t *hevc_record;
    struct sockaddr_in mdns_addr;
    struct sockaddr_in6 mdns_addr6;
} *DNSServiceRef;

/* --- DNS packet helpers --- */

static int dns_write_name(uint8_t *buf, int pos, const char *name) {
    const char *p = name;
    while (*p) {
        const char *dot = strchr(p, '.');
        int len = dot ? (int)(dot - p) : (int)strlen(p);
        if (len > 63) len = 63;
        buf[pos++] = (uint8_t)len;
        memcpy(buf + pos, p, len);
        pos += len;
        p += len;
        if (dot) p++;
    }
    buf[pos++] = 0;
    return pos;
}

static int dns_write_u16(uint8_t *buf, int pos, uint16_t val) {
    buf[pos++] = (val >> 8) & 0xFF;
    buf[pos++] = val & 0xFF;
    return pos;
}

static int dns_write_u32(uint8_t *buf, int pos, uint32_t val) {
    buf[pos++] = (val >> 24) & 0xFF;
    buf[pos++] = (val >> 16) & 0xFF;
    buf[pos++] = (val >> 8) & 0xFF;
    buf[pos++] = val & 0xFF;
    return pos;
}

/* No padding, so two of these can be compared as bytes. */
typedef struct {
    uint32_t v4;                /* network order, 0 if there is none */
    uint32_t interface;         /* index, 0 without IPv6 */
    uint32_t count6;
    struct in6_addr v6[MAX_ADDRESSES6];
} addresses_t;

/* A sender must be able to reach the address over multicast. */
static int usable_interface(const struct ifaddrs *p, int family) {
    return p->ifa_addr && p->ifa_addr->sa_family == family && (p->ifa_flags & IFF_UP) &&
           (p->ifa_flags & IFF_MULTICAST) && (p->ifa_flags & IFF_RUNNING);
}

/* The first IPv4 address and, if IPv6 is on, those of the same interface:
 * link-local first, it works without a router. An interface without IPv4
 * is used if there is no other. */
static void get_local_addresses(addresses_t *out) {
    struct ifaddrs *ifa, *p;
    const char *name = NULL;
    memset(out, 0, sizeof(*out));
    if (getifaddrs(&ifa)) return;
    for (p = ifa; p; p = p->ifa_next) {
        if (!usable_interface(p, AF_INET)) continue;
        uint32_t a = ((struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr;
        if ((ntohl(a) >> 24) == 127) continue;
        out->v4 = a;
        name = p->ifa_name;
        break;
    }
    for (int pass = 0; netaddr_ipv6_enabled() && pass < 2; pass++) {
        for (p = ifa; p && out->count6 < MAX_ADDRESSES6; p = p->ifa_next) {
            if (!usable_interface(p, AF_INET6) || !p->ifa_name || (name && strcmp(name, p->ifa_name))) continue;
            struct in6_addr a = ((struct sockaddr_in6 *)p->ifa_addr)->sin6_addr;
            int local = netaddr_link_local(a.s6_addr, 16);
            if (IN6_IS_ADDR_LOOPBACK(&a) || IN6_IS_ADDR_UNSPECIFIED(&a) || local == pass) continue;
            netaddr_set_scope(a.s6_addr, 16, 0);
            name = p->ifa_name;
            out->interface = if_nametoindex(name);
            out->v6[out->count6++] = a;
        }
    }
    freeifaddrs(ifa);
}

static int has_address(const addresses_t *a) { return a->v4 || a->count6; }

static void get_local_hostname(char hostname[70]) {
    if (gethostname(hostname, 64) != 0)
        strcpy(hostname, "webos-tv");
    hostname[63] = '\0';
    /* Ensure it ends with .local */
    if (!strstr(hostname, ".local")) {
        char *dot = strchr(hostname, '.');
        if (dot) *dot = '\0';
        strcat(hostname, ".local");
    }
}

/* Mac Music waits ten seconds for every address of the target, IPv6
 * included, before a classic connection. Unless IPv6 is on the listeners are
 * IPv4 only, but the TV's own name has IPv6 addresses, so "no IPv6" would be
 * false for it. Use a name of our own in that mode and answer for it completely. */
static int classic_host;        /* set before any service thread starts */
/* Another device answers for the TV's name (LG sets share a default one):
 * the end of the hardware address makes ours unique. Set as above. */
static char host_id[8];

static int own_hostname(void) { return classic_host || host_id[0]; }

static void service_hostname(char hostname[70]) {
    char suffix[24];
    get_local_hostname(hostname);
    if (!own_hostname()) return;
    snprintf(suffix, sizeof(suffix), "-airplay%s%s", host_id[0] ? "-" : "", host_id);
    size_t n = strcspn(hostname, ".");
    if (n > 63 - strlen(suffix)) n = 63 - strlen(suffix);
    /* 63 characters at most, and ".local" is 6: 70 bytes with the NUL */
    snprintf(hostname + n, 70 - n, "%s.local", suffix);
}

/*
 * Build an mDNS announcement packet for a service.
 * Contains:
 * - PTR record: _type._tcp.local -> instance._type._tcp.local
 * - SRV record: instance._type._tcp.local -> host:port
 * - TXT record: instance._type._tcp.local -> txt data
 * - A record: host.local -> IP address, and AAAA records if IPv6 is on
 */
static int build_announcement(uint8_t *pkt, DNSServiceRef ref, uint32_t ttl) {
    int pos = 0;
    char instance_name[512];
    char service_domain[256];
    char hostname[70];
    service_hostname(hostname);
    int own_name = own_hostname();
    addresses_t local;
    get_local_addresses(&local);
    int has_a = local.v4 || !local.count6;

    snprintf(instance_name, sizeof(instance_name), "%s.%s.local", ref->name, ref->regtype);
    snprintf(service_domain, sizeof(service_domain), "%s.local", ref->regtype);

    /* DNS header: response, authoritative, no questions, 4 answers */
    pos = dns_write_u16(pkt, pos, 0x0000); /* ID */
    pos = dns_write_u16(pkt, pos, 0x8400); /* Flags: response, authoritative */
    pos = dns_write_u16(pkt, pos, 0);      /* Questions */
    pos = dns_write_u16(pkt, pos, ttl ? 3 + has_a + local.count6 + own_name : 3); /* Never withdraw the shared host address */
    pos = dns_write_u16(pkt, pos, 0);      /* Authority */
    pos = dns_write_u16(pkt, pos, 0);      /* Additional */

    /* PTR record: _service._tcp.local -> instance._service._tcp.local */
    pos = dns_write_name(pkt, pos, service_domain);
    pos = dns_write_u16(pkt, pos, 12);  /* TYPE: PTR */
    pos = dns_write_u16(pkt, pos, 1);   /* CLASS: IN */
    pos = dns_write_u32(pkt, pos, ttl);
    int ptr_rdlen_pos = pos;
    pos = dns_write_u16(pkt, pos, 0);   /* RDLENGTH placeholder */
    int ptr_rdata_start = pos;
    pos = dns_write_name(pkt, pos, instance_name);
    int ptr_rdlen = pos - ptr_rdata_start;
    dns_write_u16(pkt, ptr_rdlen_pos, ptr_rdlen);

    /* SRV record: instance._service._tcp.local -> host:port */
    pos = dns_write_name(pkt, pos, instance_name);
    pos = dns_write_u16(pkt, pos, 33);  /* TYPE: SRV */
    pos = dns_write_u16(pkt, pos, 0x8001); /* CLASS: IN, cache-flush */
    pos = dns_write_u32(pkt, pos, ttl);
    int srv_rdlen_pos = pos;
    pos = dns_write_u16(pkt, pos, 0);   /* RDLENGTH placeholder */
    int srv_rdata_start = pos;
    pos = dns_write_u16(pkt, pos, 0);   /* Priority */
    pos = dns_write_u16(pkt, pos, 0);   /* Weight */
    pos = dns_write_u16(pkt, pos, ref->port);
    pos = dns_write_name(pkt, pos, hostname);
    int srv_rdlen = pos - srv_rdata_start;
    dns_write_u16(pkt, srv_rdlen_pos, srv_rdlen);

    /* TXT record */
    pos = dns_write_name(pkt, pos, instance_name);
    pos = dns_write_u16(pkt, pos, 16);  /* TYPE: TXT */
    pos = dns_write_u16(pkt, pos, 0x8001); /* CLASS: IN, cache-flush */
    pos = dns_write_u32(pkt, pos, ttl);
    pos = dns_write_u16(pkt, pos, ref->txt_len);
    if (ref->txt_data && ref->txt_len > 0) {
        const uint8_t *data = ref->txt_data;
#ifndef RPIPLAY_AUDIO_ONLY
        if (ref->hevc_record && mirror_hevc_enabled())
            data = ref->hevc_record->data;
#endif
        memcpy(pkt + pos, data, ref->txt_len);
        pos += ref->txt_len;
    }

    if (!ttl) return pos;
    /* A record: host.local -> IP */
    int host_pos = pos;
    if (has_a) {
        pos = dns_write_name(pkt, pos, hostname);
        pos = dns_write_u16(pkt, pos, 1);   /* TYPE: A */
        pos = dns_write_u16(pkt, pos, 0x8001); /* CLASS: IN, cache-flush */
        pos = dns_write_u32(pkt, pos, ttl);
        pos = dns_write_u16(pkt, pos, 4);   /* RDLENGTH */
        memcpy(pkt + pos, &local.v4, 4);
        pos += 4;
    }
    for (unsigned i = 0; i < local.count6; i++) {
        /* The name once in full, then as a pointer: this must fit a packet. */
        if (!i && !has_a) pos = dns_write_name(pkt, pos, hostname);
        else pos = dns_write_u16(pkt, pos, 0xC000 | host_pos);
        pos = dns_write_u16(pkt, pos, 28);  /* TYPE: AAAA */
        pos = dns_write_u16(pkt, pos, 0x8001);
        pos = dns_write_u32(pkt, pos, ttl);
        pos = dns_write_u16(pkt, pos, 16);
        memcpy(pkt + pos, &local.v6[i], 16);
        pos += 16;
    }

    if (own_name) {
        /* NSEC (RFC 6762, 6.1): this name has the records above and no others */
        pos = dns_write_name(pkt, pos, hostname);
        pos = dns_write_u16(pkt, pos, 47);
        pos = dns_write_u16(pkt, pos, 0x8001);
        pos = dns_write_u32(pkt, pos, ttl);
        int len_pos = pos;
        pos = dns_write_u16(pkt, pos, 0);
        int start = pos;
        pos = dns_write_name(pkt, pos, hostname);
        pkt[pos++] = 0;     /* window 0, one byte for type 1, four for 28 */
        pkt[pos++] = local.count6 ? 4 : 1;
        pkt[pos++] = has_a ? 0x40 : 0;
        if (local.count6) {
            pkt[pos++] = 0;
            pkt[pos++] = 0;
            pkt[pos++] = 0x08;
        }
        dns_write_u16(pkt, len_pos, pos - start);
    }

    return pos;
}

static void send_answer(DNSServiceRef ref, uint32_t ttl, int v4, int v6) {
    uint8_t pkt[MAX_MDNS_PKT];
    int len = build_announcement(pkt, ref, ttl);
    if (len <= 0) return;
    if (v4) sendto(ref->sock, pkt, len, 0,
                   (struct sockaddr *)&ref->mdns_addr, sizeof(ref->mdns_addr));
    if (v6 && ref->sock6 >= 0) sendto(ref->sock6, pkt, len, 0,
                   (struct sockaddr *)&ref->mdns_addr6, sizeof(ref->mdns_addr6));
}

static void send_announcement(DNSServiceRef ref, uint32_t ttl) {
    send_answer(ref, ttl, 1, 1);
}

/* Check if an mDNS query is asking about our service */
static int is_query_for_us(const uint8_t *pkt, int len, DNSServiceRef ref) {
    if (len < 12) return 0;
    uint16_t flags = (pkt[2] << 8) | pkt[3];
    if (flags & 0x8000) return 0; /* Not a query */
    uint16_t qdcount = (pkt[4] << 8) | pkt[5];
    if (qdcount == 0) return 0;
    if (own_hostname() || netaddr_ipv6_enabled()) {
        /* Address questions carry only the host name. If only we own it, or
         * the TV may not answer for the IPv6 addresses, we do. */
        char hostname[70];
        uint8_t name[80];
        service_hostname(hostname);
        int n = dns_write_name(name, 0, hostname);
        for (int i = 12; i + n <= len; i++) {
            int k = 0;
            while (k < n && tolower(pkt[i + k]) == tolower(name[k])) k++;
            if (k == n) return 1;
        }
    }
    /* Simple heuristic: check if the packet contains our service type string */
    char service_type[128];
    snprintf(service_type, sizeof(service_type), "%s", ref->regtype);
    /* Convert dots to length-prefix for matching */
    for (int i = 12; i < len - 4; i++) {
        if (pkt[i] == '_') return 1; /* Any service query, respond */
    }
    return 0;
}

static long long mdns_now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

/* Listen and send on the interface that has this address. Joining again on
 * the same interface fails harmlessly. */
static void use_interface(int sock, uint32_t ip) {
    struct ip_mreq mreq;
    if (!ip) return;
    mreq.imr_multiaddr.s_addr = inet_addr(MDNS_ADDR);
    mreq.imr_interface.s_addr = ip;
    setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_IF, &mreq.imr_interface, sizeof(mreq.imr_interface));
}

static void use_interface6(int sock, unsigned index) {
    struct ipv6_mreq mreq;
    if (sock < 0 || !index) return;
    inet_pton(AF_INET6, MDNS_ADDR6, &mreq.ipv6mr_multiaddr);
    mreq.ipv6mr_interface = index;
    setsockopt(sock, IPPROTO_IPV6, IPV6_JOIN_GROUP, &mreq, sizeof(mreq));
    setsockopt(sock, IPPROTO_IPV6, IPV6_MULTICAST_IF, &index, sizeof(index));
}

static void *mdns_thread(void *arg) {
    DNSServiceRef ref = (DNSServiceRef)arg;
    addresses_t local;
    get_local_addresses(&local);
    uint8_t buf[MAX_MDNS_PKT];
    /* poll passes over the last one if it is -1 */
    struct pollfd fds[] = {{ref->stop_pipe[0], POLLIN, 0}, {ref->sock, POLLIN, 0},
                           {ref->sock6, POLLIN, 0}};

    /* Initial announcement burst: 3 times, 1 second apart */
    for (int i = 0; i < 3; i++) {
        send_announcement(ref, 120);
        if (poll(fds, 1, 1000) > 0) return NULL;
    }

    int burst = 0;          /* announcements left after an address change */
    long long next = mdns_now_ms() + ANNOUNCE_INTERVAL * 1000, check = 0;
    for (;;) {
        int ret = poll(fds, 3, burst ? 1000 : ADDRESS_CHECK_MS);
        if (ret < 0 && errno == EINTR) continue;
        if (ret < 0 || fds[0].revents || (fds[1].revents & (POLLERR|POLLHUP|POLLNVAL))) break;
        if (fds[2].revents & (POLLERR|POLLHUP|POLLNVAL)) fds[2].fd = -1;
        long long now = mdns_now_ms();
        if (now >= check) {
            addresses_t was = local;
            get_local_addresses(&local);
            check = now + ADDRESS_CHECK_MS;
            if (has_address(&local) && memcmp(&local, &was, sizeof(local))) {
                struct in_addr a = {local.v4};
                printf("[mdns] address is now %s, and %u IPv6\n", inet_ntoa(a), local.count6);
                use_interface(ref->sock, local.v4);
                use_interface6(ref->sock6, local.interface);
                burst = 3;
                next = now;
            }
        }
        for (int i = 1; ret > 0 && i < 3; i++) {
            if (!(fds[i].revents & POLLIN)) continue;
            int n = recvfrom(fds[i].fd, buf, sizeof(buf), 0, NULL, NULL);
            if (has_address(&local) && n > 0 && is_query_for_us(buf, n, ref)) {
                usleep(50000 + (rand() % 100000)); /* Small jitter */
                send_answer(ref, 120, i == 1, i == 2);
            }
        }
        if (has_address(&local) && now >= next) {
            send_announcement(ref, 120);
            if (burst) burst--;
            next = now + (burst ? 1000 : ANNOUNCE_INTERVAL * 1000);
        }
    }
    return NULL;
}

static int create_mdns_socket(void) {
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) return -1;

    int reuse = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(MDNS_PORT);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        /* If bind fails (another mDNS responder running), try without bind */
        fprintf(stderr, "[mdns] bind to port %d failed: %s (continuing anyway)\n", MDNS_PORT, strerror(errno));
    }

    /* Join multicast group on all interfaces */
    struct ip_mreq mreq;
    mreq.imr_multiaddr.s_addr = inet_addr(MDNS_ADDR);
    mreq.imr_interface.s_addr = INADDR_ANY;
    if (setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
        fprintf(stderr, "[mdns] join multicast failed: %s\n", strerror(errno));
    }

    addresses_t local;
    get_local_addresses(&local);
    use_interface(sock, local.v4);

    /* Set multicast TTL */
    unsigned char ttl = 255;
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));

    /* Enable loopback so we can see our own packets for debugging */
    unsigned char loop = 0;
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));

    return sock;
}

/* -1 if IPv6 is off or the kernel has none: IPv4 goes on alone. */
static int create_mdns_socket6(struct sockaddr_in6 *group) {
    memset(group, 0, sizeof(*group));
    group->sin6_family = AF_INET6;
    group->sin6_port = htons(MDNS_PORT);
    inet_pton(AF_INET6, MDNS_ADDR6, &group->sin6_addr);
    if (!netaddr_ipv6_enabled()) return -1;
    int sock = socket(AF_INET6, SOCK_DGRAM, 0);
    if (sock < 0) return -1;

    int on = 1, hops = 255;
    unsigned loop = 0;
    struct sockaddr_in6 any = {.sin6_family = AF_INET6, .sin6_port = htons(MDNS_PORT)};
    addresses_t local;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    setsockopt(sock, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof(on));
    /* As for IPv4, still announce if the port is taken */
    if (bind(sock, (struct sockaddr *)&any, sizeof(any)) < 0)
        fprintf(stderr, "[mdns] bind to IPv6 port %d failed: %s\n", MDNS_PORT, strerror(errno));
    setsockopt(sock, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &hops, sizeof(hops));
    setsockopt(sock, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, &loop, sizeof(loop));
    get_local_addresses(&local);
    use_interface6(sock, local.interface);
    return sock;
}

/* === Public API matching RPiPlay's dnssd.h interface === */

struct dnssd_s {
    txt_record_t raop_record;
    txt_record_t airplay_record, hevc_record;
    txt_record_t hap_record;
    DNSServiceRef raop_service;
    DNSServiceRef airplay_service;
    DNSServiceRef hap_service;
    char *name;
    int name_len;
    int access;                 /* see access_flags in dnssdint.h */
    char pk[2 * 32 + 1];        /* the receiver's pairing public key, hex */
    int buffered;
    char features[40];          /* features TXT override, "" for the default */
    int classic;                /* audio record without URL video */
    int ap2;                    /* profile: 0 = AirPlay 1 (AppleTV2,1), 1 = AP2 TV */
    char model[40];
    char flags[16];
    char srcvers[24];
    char *hw_addr;
    int hw_addr_len;
    int settled;                /* the names were checked on the network */
};

/* --- Names already in use (RFC 6762, 8.1), checked once before announcing ---
 * Two sets starting in the same second can still both keep a name. */

/* Expand the name at pos into out (wire form); returns the position after it, or -1. */
static int read_name(const uint8_t *pkt, int len, int pos, uint8_t out[256]) {
    int n = 0, end = -1, jumps = 0;
    for (;;) {
        if (pos < 0 || pos >= len) return -1;
        int l = pkt[pos];
        if ((l & 0xC0) == 0xC0) {
            if (pos + 1 >= len || ++jumps > 16) return -1;
            if (end < 0) end = pos + 2;
            pos = (l & 0x3F) << 8 | pkt[pos + 1];
            continue;
        }
        if (l & 0xC0 || pos + 1 + l > len || n + 1 + l > 255) return -1;
        memcpy(out + n, pkt + pos, 1 + l);
        n += 1 + l;
        pos += 1 + l;
        if (!l) return end < 0 ? pos : end;
    }
}

static int same_name(const uint8_t *a, const uint8_t *b) {
    int i = 0;
    while (a[i] || b[i]) {
        for (int l = a[i]; l >= 0; l--, i++)
            if (tolower(a[i]) != tolower(b[i])) return 0;
    }
    return 1;
}

enum { INSTANCE_USED = 1, HOST_USED = 2 };

/* What another device's response claims of our two names. */
static int names_claimed(const uint8_t *pkt, int len, const uint8_t *instance, const uint8_t *host) {
    uint8_t name[256];
    int used = 0, pos = 12;
    if (len < 12 || !(pkt[2] & 0x80)) return 0;
    int questions = pkt[4] << 8 | pkt[5];
    int records = (pkt[6] << 8 | pkt[7]) + (pkt[8] << 8 | pkt[9]) + (pkt[10] << 8 | pkt[11]);
    while (questions-- > 0)
        if ((pos = read_name(pkt, len, pos, name)) < 0 || (pos += 4) > len) return used;
    while (records-- > 0) {
        if ((pos = read_name(pkt, len, pos, name)) < 0 || pos + 10 > len) return used;
        int type = pkt[pos] << 8 | pkt[pos + 1];
        int alive = pkt[pos + 4] | pkt[pos + 5] | pkt[pos + 6] | pkt[pos + 7];
        pos += 10 + (pkt[pos + 8] << 8 | pkt[pos + 9]);
        if (pos > len) return used;
        if (alive && type == 33 && same_name(name, instance)) used |= INSTANCE_USED;
        if (alive && (type == 1 || (type == 28 && netaddr_ipv6_enabled())) &&
            same_name(name, host)) used |= HOST_USED;
    }
    return used;
}

static int own_address(const addresses_t *local, const struct sockaddr_in6 *from) {
    struct in6_addr a = from->sin6_addr;
    netaddr_set_scope(a.s6_addr, 16, 0);
    for (unsigned i = 0; i < local->count6; i++)
        if (!memcmp(&a, &local->v6[i], sizeof(a))) return 1;
    return 0;
}

/* Ask three times, 250 ms apart, who has these names. */
static int names_in_use(int sock, int sock6, const struct sockaddr_in6 *group6,
                        const char *instance_name, const char *hostname) {
    uint8_t pkt[MAX_MDNS_PKT], instance[600], host[80];
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(MDNS_PORT)};
    addresses_t local;
    int used = 0;
    get_local_addresses(&local);
    to.sin_addr.s_addr = inet_addr(MDNS_ADDR);
    dns_write_name(instance, 0, instance_name);
    dns_write_name(host, 0, hostname);
    for (int i = 0; i < 3; i++) {
        int pos = dns_write_u32(pkt, 0, 0);
        pos = dns_write_u16(pkt, pos, 2);
        pos = dns_write_u32(pkt, pos, 0);
        pos = dns_write_u16(pkt, pos, 0);
        pos = dns_write_name(pkt, pos, instance_name);
        pos = dns_write_u32(pkt, pos, 255 << 16 | 1);
        pos = dns_write_name(pkt, pos, hostname);
        pos = dns_write_u32(pkt, pos, (sock6 >= 0 ? 255 : 1) << 16 | 1);
        sendto(sock, pkt, pos, 0, (struct sockaddr *)&to, sizeof(to));
        if (sock6 >= 0) sendto(sock6, pkt, pos, 0, (const struct sockaddr *)group6, sizeof(*group6));
        long long end = mdns_now_ms() + 250, left;
        while ((left = end - mdns_now_ms()) > 0) {
            struct pollfd fds[] = {{sock, POLLIN, 0}, {sock6, POLLIN, 0}};
            if (poll(fds, 2, (int)left) <= 0) continue;
            if (fds[0].revents) {
                struct sockaddr_in from = {0};
                socklen_t size = sizeof(from);
                int n = recvfrom(sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&from, &size);
                if (n > 0 && from.sin_addr.s_addr != local.v4) used |= names_claimed(pkt, n, instance, host);
            }
            if (fds[1].revents) {
                struct sockaddr_in6 from = {0};
                socklen_t size = sizeof(from);
                int n = recvfrom(sock6, pkt, sizeof(pkt), 0, (struct sockaddr *)&from, &size);
                if (n > 0 && !own_address(&local, &from)) used |= names_claimed(pkt, n, instance, host);
            }
        }
    }
    return used;
}

static void settle_names(dnssd_t *dnssd) {
    if (dnssd->settled) return;
    dnssd->settled = 1;
    int sock = create_mdns_socket();
    if (sock < 0) return;
    struct sockaddr_in6 group6;
    int sock6 = create_mdns_socket6(&group6);
    char *base = strdup(dnssd->name);
    for (int i = 2; base && i < 10; i++) {
        char instance[512], hostname[70];
        snprintf(instance, sizeof(instance), "%s._airplay._tcp.local", dnssd->name);
        service_hostname(hostname);
        int used = names_in_use(sock, sock6, &group6, instance, hostname);
        if (used & HOST_USED && !host_id[0] && dnssd->hw_addr_len >= 6) {
            const unsigned char *hw = (const unsigned char *)dnssd->hw_addr;
            snprintf(host_id, sizeof(host_id), "%02x%02x%02x", hw[3], hw[4], hw[5]);
            printf("[mdns] another device is called %s\n", hostname);
        }
        if (!(used & INSTANCE_USED)) break;
        size_t size = strlen(base) + 8;
        char *name = malloc(size);
        if (!name) break;
        snprintf(name, size, "%s (%d)", base, i);
        printf("[mdns] \"%s\" is taken, using \"%s\"\n", dnssd->name, name);
        free(dnssd->name);
        dnssd->name = name;
        dnssd->name_len = strlen(name);
    }
    free(base);
    close(sock);
    if (sock6 >= 0) close(sock6);
}

dnssd_t *
dnssd_init(const char *name, int name_len, const char *hw_addr, int hw_addr_len, int *error)
{
    dnssd_t *dnssd;

    if (error) *error = DNSSD_ERROR_NOERROR;

    dnssd = calloc(1, sizeof(dnssd_t));
    if (!dnssd) {
        if (error) *error = DNSSD_ERROR_OUTOFMEM;
        return NULL;
    }

    dnssd->name_len = name_len;
    dnssd->name = calloc(1, name_len + 1);
    if (!dnssd->name) {
        free(dnssd);
        if (error) *error = DNSSD_ERROR_OUTOFMEM;
        return NULL;
    }
    memcpy(dnssd->name, name, name_len);

    dnssd->hw_addr_len = hw_addr_len;
    dnssd->hw_addr = calloc(1, hw_addr_len);
    if (!dnssd->hw_addr) {
        free(dnssd->name);
        free(dnssd);
        if (error) *error = DNSSD_ERROR_OUTOFMEM;
        return NULL;
    }
    memcpy(dnssd->hw_addr, hw_addr, hw_addr_len);

    snprintf(dnssd->model, sizeof(dnssd->model), "%s", AIRPLAY_MODEL);
    snprintf(dnssd->flags, sizeof(dnssd->flags), "%s", AIRPLAY_FLAGS);
    snprintf(dnssd->srcvers, sizeof(dnssd->srcvers), "%s", AIRPLAY_SRCVERS);

    printf("[mdns] Initialized mDNS for \"%s\"\n", dnssd->name);
    return dnssd;
}

void
dnssd_destroy(dnssd_t *dnssd)
{
    if (dnssd) {
        free(dnssd->name);
        free(dnssd->hw_addr);
        free(dnssd);
    }
}

/* TXT record helpers */
static void txt_record_create(txt_record_t *rec) {
    rec->len = 0;
    memset(rec->data, 0, sizeof(rec->data));
}

static void txt_record_set_value(txt_record_t *rec, const char *key, uint8_t value_len, const void *value) {
    int entry_len = strlen(key) + 1 + value_len; /* key=value */
    if (rec->len + 1 + entry_len > MAX_TXT_SIZE) return;
    rec->data[rec->len++] = (uint8_t)entry_len;
    memcpy(rec->data + rec->len, key, strlen(key));
    rec->len += strlen(key);
    rec->data[rec->len++] = '=';
    memcpy(rec->data + rec->len, value, value_len);
    rec->len += value_len;
}

static DNSServiceRef service_register(const char *name, const char *regtype, uint16_t port,
                                       const uint8_t *txt_data, uint16_t txt_len, const txt_record_t *hevc) {

    struct _DNSServiceRef_t *ref = calloc(1, sizeof(struct _DNSServiceRef_t));
    if (!ref) return NULL;

    ref->hevc_record = hevc;
    ref->name = strdup(name);
    ref->regtype = strdup(regtype);
    ref->port = port;

    if (txt_data && txt_len > 0) {
        ref->txt_data = malloc(txt_len);
        memcpy(ref->txt_data, txt_data, txt_len);
        ref->txt_len = txt_len;
    }

    ref->mdns_addr.sin_family = AF_INET;
    ref->mdns_addr.sin_port = htons(MDNS_PORT);
    ref->mdns_addr.sin_addr.s_addr = inet_addr(MDNS_ADDR);

    ref->sock = create_mdns_socket();
    if (ref->sock < 0) {
        fprintf(stderr, "[mdns] Failed to create socket\n");
        free(ref->name);
        free(ref->regtype);
        free(ref->txt_data);
        free(ref);
        return NULL;
    }

    ref->sock6 = create_mdns_socket6(&ref->mdns_addr6);

    printf("[mdns] Registering %s as %s on port %d\n", name, regtype, port);

    if (pipe(ref->stop_pipe) < 0) goto fail;
    if (pthread_create(&ref->thread, NULL, mdns_thread, ref)) {
        close(ref->stop_pipe[0]);
        close(ref->stop_pipe[1]);
        goto fail;
    }
    return ref;
fail:
    close(ref->sock);
    if (ref->sock6 >= 0) close(ref->sock6);
    free(ref->name);
    free(ref->regtype);
    free(ref->txt_data);
    free(ref);
    return NULL;
}

static void service_deallocate(DNSServiceRef ref) {
    if (!ref) return;
    /* A spawned media helper can inherit a writer. Wake poll explicitly
     * instead of waiting for every copy of the pipe to close. */
    while (write(ref->stop_pipe[1], "x", 1) < 0 && errno == EINTR) {}
    close(ref->stop_pipe[1]);
    pthread_join(ref->thread, NULL);
    close(ref->stop_pipe[0]);
    /* One lost packet would leave the name in every list for two minutes. */
    for (int i = 0; i < 3; i++) {
        if (i) usleep(50000);
        send_announcement(ref, 0);
    }
    close(ref->sock);
    if (ref->sock6 >= 0) close(ref->sock6);
    free(ref->name);
    free(ref->regtype);
    free(ref->txt_data);
    free(ref);
}

void
dnssd_set_access(dnssd_t *dnssd, int access)
{
    dnssd->access = access;
}

void
dnssd_set_pk(dnssd_t *dnssd, const char *pk_hex)
{
    if (pk_hex && strlen(pk_hex) == sizeof(dnssd->pk) - 1) {
        memcpy(dnssd->pk, pk_hex, sizeof(dnssd->pk));
    }
}

void
dnssd_set_buffered(dnssd_t *dnssd, int enabled)
{
    dnssd->buffered = enabled;
}

void
dnssd_set_classic(dnssd_t *dnssd, int enabled)
{
    dnssd->classic = classic_host = !!enabled;
}

void
dnssd_set_features(dnssd_t *dnssd, const char *features)
{
    if (features && *features && strlen(features) < sizeof(dnssd->features)) {
        snprintf(dnssd->features, sizeof(dnssd->features), "%s", features);
    } else {
        dnssd->features[0] = '\0';
    }
}

void
dnssd_set_profile(dnssd_t *dnssd, int ap2, const char *model,
                  const char *flags, const char *srcvers)
{
    dnssd->ap2 = ap2 ? 1 : 0;
    snprintf(dnssd->model, sizeof(dnssd->model), "%s", model && *model ? model : AIRPLAY_MODEL);
    snprintf(dnssd->flags, sizeof(dnssd->flags), "%s", flags && *flags ? flags : AIRPLAY_FLAGS);
    snprintf(dnssd->srcvers, sizeof(dnssd->srcvers), "%s", srcvers && *srcvers ? srcvers : AIRPLAY_SRCVERS);
}

static const char *
dnssd_pk(dnssd_t *dnssd)
{
    return dnssd->pk[0] ? dnssd->pk : RAOP_PK;
}

int
dnssd_register_raop(dnssd_t *dnssd, unsigned short port)
{
    /* sf 0x84: "password required" as UxPlay advertises it (0x4 without) */
    /* As UxPlay: pw=true with sf 0x8c makes iOS ask for a code on screen
     * (/pair-pin-start), sf 0x84 for a password; both pair with
     * /pair-setup-pin */
    const char *pw = dnssd->access ? "true" : "false";
    const char *sf = access_is_code(dnssd->access) ? "0x8c" : dnssd->access ? "0x84" : RAOP_SF;
    char servname[MAX_SERVNAME];

    assert(dnssd);
    settle_names(dnssd);

    txt_record_create(&dnssd->raop_record);
    txt_record_set_value(&dnssd->raop_record, "ch", strlen(RAOP_CH), RAOP_CH);
    txt_record_set_value(&dnssd->raop_record, "cn", strlen(RAOP_CN), RAOP_CN);
    txt_record_set_value(&dnssd->raop_record, "da", strlen(RAOP_DA), RAOP_DA);
    txt_record_set_value(&dnssd->raop_record, "et", strlen(RAOP_ET), RAOP_ET);
    txt_record_set_value(&dnssd->raop_record, "vv", strlen(RAOP_VV), RAOP_VV);
#ifdef RPIPLAY_AUDIO_ONLY
    const char *ft = dnssd->features[0] ? dnssd->features : RAOP_FT;    /* no video to leave out */
#else
    const char *ft = !dnssd->classic && dnssd->buffered && dnssd->features[0] ? dnssd->features : RAOP_FT;
#endif
    txt_record_set_value(&dnssd->raop_record, "ft", strlen(ft), ft);
    txt_record_set_value(&dnssd->raop_record, "am", strlen(dnssd->model), dnssd->model);
    txt_record_set_value(&dnssd->raop_record, "md", strlen(RAOP_MD), RAOP_MD);
    txt_record_set_value(&dnssd->raop_record, "rhd", strlen(RAOP_RHD), RAOP_RHD);
    txt_record_set_value(&dnssd->raop_record, "pw", strlen(pw), pw);
    txt_record_set_value(&dnssd->raop_record, "sr", strlen(RAOP_SR), RAOP_SR);
    txt_record_set_value(&dnssd->raop_record, "ss", strlen(RAOP_SS), RAOP_SS);
    txt_record_set_value(&dnssd->raop_record, "sv", strlen(RAOP_SV), RAOP_SV);
    txt_record_set_value(&dnssd->raop_record, "tp", strlen(RAOP_TP), RAOP_TP);
    txt_record_set_value(&dnssd->raop_record, "txtvers", strlen(RAOP_TXTVERS), RAOP_TXTVERS);
    txt_record_set_value(&dnssd->raop_record, "sf", strlen(sf), sf);
    const char *vs = dnssd->buffered ? dnssd->srcvers : RAOP_VS;
    txt_record_set_value(&dnssd->raop_record, "vs", strlen(vs), vs);
    txt_record_set_value(&dnssd->raop_record, "vn", strlen(RAOP_VN), RAOP_VN);
    txt_record_set_value(&dnssd->raop_record, "pk", strlen(dnssd_pk(dnssd)), dnssd_pk(dnssd));

    if (utils_hwaddr_raop(servname, sizeof(servname), dnssd->hw_addr, dnssd->hw_addr_len) < 0) {
        return -1;
    }

    if (sizeof(servname) < strlen(servname) + 1 + dnssd->name_len + 1) {
        return -2;
    }

    strncat(servname, "@", sizeof(servname)-strlen(servname)-1);
    strncat(servname, dnssd->name, sizeof(servname)-strlen(servname)-1);

    dnssd->raop_service = service_register(servname, "_raop._tcp",
                                            port,
                                            dnssd->raop_record.data,
                                            dnssd->raop_record.len, NULL);
    return dnssd->raop_service ? 1 : -1;
}

int
dnssd_register_airplay(dnssd_t *dnssd, unsigned short port)
{
    char device_id[3 * MAX_HWADDR_LEN], pi_text[37];

    assert(dnssd);
    settle_names(dnssd);
    const char *pi = airplay_pi(pi_text, dnssd->hw_addr, dnssd->hw_addr_len);

    if (utils_hwaddr_airplay(device_id, sizeof(device_id), dnssd->hw_addr, dnssd->hw_addr_len) < 0) {
        return -1;
    }

    txt_record_create(&dnssd->airplay_record);
    txt_record_set_value(&dnssd->airplay_record, "deviceid", strlen(device_id), device_id);
    txt_record_set_value(&dnssd->airplay_record, "features",
                         strlen(dnssd->features[0] ? dnssd->features : AIRPLAY_FEATURES),
                         dnssd->features[0] ? dnssd->features : AIRPLAY_FEATURES);
    char flags[32];
    snprintf(flags, sizeof(flags), "0x%lx", strtoul(dnssd->flags, NULL, 0) | access_flags(dnssd->access));
    txt_record_set_value(&dnssd->airplay_record, "flags", strlen(flags), flags);
    if (dnssd->access == 2) {
        txt_record_set_value(&dnssd->airplay_record, "pw", strlen("true"), "true");
    }
    txt_record_set_value(&dnssd->airplay_record, "model", strlen(dnssd->model), dnssd->model);
    txt_record_set_value(&dnssd->airplay_record, "pk", strlen(dnssd_pk(dnssd)), dnssd_pk(dnssd));
    txt_record_set_value(&dnssd->airplay_record, "pi", strlen(pi), pi);
    txt_record_set_value(&dnssd->airplay_record, "srcvers", strlen(dnssd->srcvers), dnssd->srcvers);
    txt_record_set_value(&dnssd->airplay_record, "vv", strlen(AIRPLAY_VV), AIRPLAY_VV);
    txt_record_set_value(&dnssd->airplay_record, "protovers", strlen("1.1"), "1.1");
    txt_record_set_value(&dnssd->airplay_record, "manufacturer", strlen(AIRPLAY_MANUFACTURER), AIRPLAY_MANUFACTURER);
    if (dnssd->ap2) {
        char group_id[64], mac[13];
        int j = 0;
        for (const char *p = device_id; *p && j < 12; p++) if (*p != ':') mac[j++] = (char) toupper((unsigned char)*p);
        mac[j] = '\0';
        snprintf(group_id, sizeof(group_id), "00000000-0000-0000-0000-%s", mac);
        txt_record_set_value(&dnssd->airplay_record, "acl", strlen("0"), "0");
        txt_record_set_value(&dnssd->airplay_record, "rsf", strlen("0x3"), "0x3");
        txt_record_set_value(&dnssd->airplay_record, "fv", strlen(AIRPLAY_BUILD), AIRPLAY_BUILD);
        txt_record_set_value(&dnssd->airplay_record, "osvers", strlen(AIRPLAY_OSVERS), AIRPLAY_OSVERS);
        txt_record_set_value(&dnssd->airplay_record, "gid", strlen(group_id), group_id);
        txt_record_set_value(&dnssd->airplay_record, "psi", strlen(group_id), group_id);
        txt_record_set_value(&dnssd->airplay_record, "gcgl", strlen("0"), "0");
        txt_record_set_value(&dnssd->airplay_record, "serialNumber", strlen(device_id), device_id);
    }

    /* Immutable alternatives keep mDNS and /info in sync when a temporary
     * multi-codec probe starts or expires without restarting the receiver. */
    dnssd->hevc_record = dnssd->airplay_record;
    unsigned char *txt = dnssd->hevc_record.data;
    for (unsigned i=0; i<dnssd->hevc_record.len; i+=1+txt[i]) {
        /* Set bit 42 in the high word without disturbing buffered audio
         * or PTP. A same-length record is required for the live switch. */
        if (txt[i] < 13 || memcmp(txt+i+1, "features=0x", 11)) continue;
        const unsigned char *comma = memchr(txt+i+1, ',', txt[i]);
        if (!comma || comma+5 > txt+i+txt[i]) continue;
        unsigned char *digit = txt+i+txt[i]-2;
        if (*digit == '8') *digit = 'C';
        else if (*digit == 'B') *digit = 'F';
    }
    dnssd->airplay_service = service_register(dnssd->name, "_airplay._tcp",
                                               port,
                                               dnssd->airplay_record.data,
                                               dnssd->airplay_record.len, &dnssd->hevc_record);
    return dnssd->airplay_service ? 1 : -1;
}

int
dnssd_register_hap(dnssd_t *dnssd, unsigned short port)
{
    char device_id[3 * MAX_HWADDR_LEN];

    assert(dnssd);

    if (utils_hwaddr_airplay(device_id, sizeof(device_id), dnssd->hw_addr, dnssd->hw_addr_len) < 0)
        return -1;

    txt_record_create(&dnssd->hap_record);
    txt_record_set_value(&dnssd->hap_record, "c#", strlen("1"), "1");
    txt_record_set_value(&dnssd->hap_record, "ci", strlen("31"), "31");
    txt_record_set_value(&dnssd->hap_record, "ff", strlen("8"), "8");
    txt_record_set_value(&dnssd->hap_record, "id", strlen(device_id), device_id);
    txt_record_set_value(&dnssd->hap_record, "md", strlen(AIRPLAY_HAP_MODEL), AIRPLAY_HAP_MODEL);
    txt_record_set_value(&dnssd->hap_record, "pv", strlen("1.1"), "1.1");
    txt_record_set_value(&dnssd->hap_record, "s#", strlen("1"), "1");
    txt_record_set_value(&dnssd->hap_record, "sf", strlen("0"), "0");

    dnssd->hap_service = service_register(dnssd->name, "_hap._tcp",
                                           port,
                                           dnssd->hap_record.data,
                                           dnssd->hap_record.len, NULL);
    return dnssd->hap_service ? 1 : -1;
}

const char *
dnssd_get_airplay_txt(dnssd_t *dnssd, int *length)
{
    *length = dnssd->airplay_record.len;
#ifndef RPIPLAY_AUDIO_ONLY
    if (mirror_hevc_enabled())
        return (const char *)dnssd->hevc_record.data;
#endif
    return (const char *)dnssd->airplay_record.data;
}

const char *
dnssd_get_name(dnssd_t *dnssd, int *length)
{
    *length = dnssd->name_len;
    return dnssd->name;
}

const char *
dnssd_get_hw_addr(dnssd_t *dnssd, int *length)
{
    *length = dnssd->hw_addr_len;
    return dnssd->hw_addr;
}

void
dnssd_unregister_raop(dnssd_t *dnssd)
{
    assert(dnssd);
    if (dnssd->raop_service) {
        service_deallocate(dnssd->raop_service);
        dnssd->raop_service = NULL;
    }
}

void
dnssd_unregister_airplay(dnssd_t *dnssd)
{
    assert(dnssd);
    if (dnssd->airplay_service) {
        service_deallocate(dnssd->airplay_service);
        dnssd->airplay_service = NULL;
    }
}

void
dnssd_unregister_hap(dnssd_t *dnssd)
{
    assert(dnssd);
    if (dnssd->hap_service) {
        service_deallocate(dnssd->hap_service);
        dnssd->hap_service = NULL;
    }
}
