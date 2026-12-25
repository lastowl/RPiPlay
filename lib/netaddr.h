/* Peer addresses as raw bytes: 4 for IPv4, 16 for IPv6. Two addresses are the
 * same device when length and bytes are equal, so there is one form of each:
 * - an IPv4 peer on an IPv6 socket (::ffff:a.b.c.d) becomes plain IPv4;
 * - a link-local address (fe80::/10) means nothing without its interface.
 *   The interface index goes in bytes 2 and 3, which are zero on the wire.
 * Header only, so that single-file tests need nothing more to link. */
#ifndef NETADDR_H
#define NETADDR_H

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#define NETADDR_TEXT (INET6_ADDRSTRLEN + 8)

/* RPIPLAY_IPV6=1: listen on IPv6 and advertise it. Off by default. */
static inline int
netaddr_ipv6_enabled(void) {
    const char *on = getenv("RPIPLAY_IPV6");
    return on && !strcmp(on, "1");
}

static inline int
netaddr_link_local(const unsigned char *a, int length) {
    return length == 16 && a[0] == 0xfe && (a[1] & 0xc0) == 0x80;
}

static inline int
netaddr_mapped(const unsigned char *a, int length) {
    static const unsigned char prefix[12] = {0,0,0,0,0,0,0,0,0,0,255,255};
    return length == 16 && !memcmp(a, prefix, sizeof(prefix));
}

static inline void
netaddr_set_scope(unsigned char *a, int length, unsigned index) {
    if (!netaddr_link_local(a, length)) return;
    a[2] = (unsigned char) (index >> 8);
    a[3] = (unsigned char) index;
}

static inline unsigned
netaddr_scope(const unsigned char *a, int length) {
    return netaddr_link_local(a, length) ? (unsigned) a[2] << 8 | a[3] : 0;
}

/* The bytes inside a socket address, which is changed to hold the form above. */
static inline unsigned char *
netaddr_bytes(struct sockaddr *address, int *length) {
    if (address->sa_family == AF_INET) {
        *length = 4;
        return (unsigned char *) &((struct sockaddr_in *) address)->sin_addr;
    }
    if (address->sa_family == AF_INET6) {
        struct sockaddr_in6 *in6 = (struct sockaddr_in6 *) address;
        unsigned char *a = in6->sin6_addr.s6_addr;
        if (netaddr_mapped(a, 16)) {
            *length = 4;
            return a + 12;
        }
        if (in6->sin6_scope_id) netaddr_set_scope(a, 16, in6->sin6_scope_id);
        *length = 16;
        return a;
    }
    *length = 0;
    return NULL;
}

/* The reverse, for bind, connect and sendto. Returns the size, 0 if invalid. */
static inline socklen_t
netaddr_sockaddr(struct sockaddr_storage *out, const unsigned char *a, int length, unsigned short port) {
    memset(out, 0, sizeof(*out));
    if (!a) return 0;
    if (netaddr_mapped(a, length)) {
        a += 12;
        length = 4;
    }
    if (length == 4) {
        struct sockaddr_in *in = (struct sockaddr_in *) out;
        in->sin_family = AF_INET;
        in->sin_port = htons(port);
        memcpy(&in->sin_addr, a, 4);
        return sizeof(*in);
    }
    if (length == 16) {
        struct sockaddr_in6 *in6 = (struct sockaddr_in6 *) out;
        in6->sin6_family = AF_INET6;
        in6->sin6_port = htons(port);
        memcpy(&in6->sin6_addr, a, 16);
        in6->sin6_scope_id = netaddr_scope(a, 16);
        netaddr_set_scope(in6->sin6_addr.s6_addr, 16, 0);
        return sizeof(*in6);
    }
    return 0;
}

static inline void
netaddr_set_port(struct sockaddr_storage *address, unsigned short port) {
    if (address->ss_family == AF_INET6) ((struct sockaddr_in6 *) address)->sin6_port = htons(port);
    else ((struct sockaddr_in *) address)->sin_port = htons(port);
}

/* For another device to read: our interface index is of no use there. */
static inline const char *
netaddr_plain_text(const unsigned char *a, int length, char out[NETADDR_TEXT]) {
    unsigned char copy[16];
    out[0] = '\0';
    if (!a || (length != 4 && length != 16)) return out;
    memcpy(copy, a, length);
    netaddr_set_scope(copy, length, 0);
    if (!inet_ntop(length == 4 ? AF_INET : AF_INET6, copy, out, NETADDR_TEXT)) out[0] = '\0';
    return out;
}

/* For use on this device: link-local addresses end in "%<interface index>". */
static inline const char *
netaddr_text(const unsigned char *a, int length, char out[NETADDR_TEXT]) {
    netaddr_plain_text(a, length, out);
    if (a && netaddr_scope(a, length)) {
        size_t n = strlen(out);
        snprintf(out + n, NETADDR_TEXT - n, "%%%u", netaddr_scope(a, length));
    }
    return out;
}

/* Reads either form of text, numeric only. Returns the length, 0 if invalid. */
static inline int
netaddr_parse(const char *text, unsigned char out[16]) {
    char copy[NETADDR_TEXT];
    unsigned long index = 0;
    if (!text || strlen(text) >= sizeof(copy)) return 0;
    if (inet_pton(AF_INET, text, out) == 1) return 4;
    strcpy(copy, text);
    char *zone = strchr(copy, '%');
    if (zone) {
        char *end;
        *zone++ = '\0';
        index = strtoul(zone, &end, 10);
        if (*zone < '0' || *zone > '9' || *end || index > 65535) return 0;
    }
    if (inet_pton(AF_INET6, copy, out) != 1) return 0;
    if (netaddr_mapped(out, 16)) {
        memmove(out, out + 12, 4);
        return 4;
    }
    /* The bytes for the index are ours, whatever the text had there. */
    netaddr_set_scope(out, 16, (unsigned) index);
    return 16;
}

/* Whether the address is on a network this device is attached to: the same
 * /24 or /64 as one of its own. `own` is set if it is this device itself. */
static inline int
netaddr_on_link(const unsigned char *a, int length, int *own) {
    struct ifaddrs *list, *p;
    int found = 0;
    *own = 0;
    if ((length != 4 && length != 16) || getifaddrs(&list)) return 0;
    for (p = list; p; p = p->ifa_next) {
        struct sockaddr_storage copy;
        int n, family = p->ifa_addr ? p->ifa_addr->sa_family : 0;
        if (family != AF_INET && family != AF_INET6) continue;
        memcpy(&copy, p->ifa_addr, family == AF_INET ? sizeof(struct sockaddr_in) :
                                                       sizeof(struct sockaddr_in6));
        const unsigned char *b = netaddr_bytes((struct sockaddr *) &copy, &n);
        if (n != length || memcmp(a, b, length == 4 ? 3 : 8)) continue;
        found = 1;
        if (!memcmp(a, b, length)) *own = 1;
    }
    freeifaddrs(list);
    return found;
}

/* The interface with this local IPv6 address, 0 if there is none. */
static inline unsigned
netaddr_interface(const unsigned char *a, int length) {
    struct ifaddrs *list, *p;
    unsigned index = netaddr_scope(a, length);
    if (index || length != 16 || getifaddrs(&list)) return index;
    for (p = list; p && !index; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET6 || !p->ifa_name ||
            memcmp(&((struct sockaddr_in6 *) p->ifa_addr)->sin6_addr, a, 16)) continue;
        index = if_nametoindex(p->ifa_name);
    }
    freeifaddrs(list);
    return index;
}

#endif
