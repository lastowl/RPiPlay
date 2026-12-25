/* The type 130 data channel: MediaRemote messages over TCP. Both directions
 * use the control channel's framing (length, ciphertext, tag) with keys made
 * from the stream's seed. Inside are messages with a 32-byte header:
 *   0 size, big endian, header included     4 "sync" or "rply", 8 zero bytes
 *   16 "comm" or zero                       20 sequence number   28 zero
 * and a binary plist {params: {data}} holding protobuf messages, each with a
 * varint length. Every "sync" wants an empty "rply" with its number. */
#ifndef RPIPLAY_RCS_CHANNEL_H
#define RPIPLAY_RCS_CHANNEL_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <plist/plist.h>
#include "crypto.h"

enum { RCS_HEADER = 32, RCS_BUFFER = 256 * 1024 };

typedef struct {
    unsigned char in_key[32], out_key[32];
    uint64_t in_count, out_count;
    unsigned char *cipher, *plain;      /* RCS_BUFFER each */
    int cipher_len, plain_len;
} rcs_channel_t;

/* Zero on success. The sender writes with the "Output" key. */
static int rcs_channel_keys(rcs_channel_t *r, const unsigned char *secret, int len, uint64_t seed) {
    static const char in[] = "DataStream-Output-Encryption-Key", out[] = "DataStream-Input-Encryption-Key";
    char salt[40];
    int n = snprintf(salt, sizeof(salt), "DataStream-Salt%llu", (unsigned long long)seed);
    r->in_count = r->out_count = 0;
    r->cipher_len = r->plain_len = 0;
    return hkdf_sha512(secret, len, (const unsigned char *)salt, n, (const unsigned char *)in,
                       (int)strlen(in), r->in_key, 32) ||
           hkdf_sha512(secret, len, (const unsigned char *)salt, n, (const unsigned char *)out,
                       (int)strlen(out), r->out_key, 32);
}

static void rcs_nonce(unsigned char nonce[12], uint64_t count) {
    memset(nonce, 0, 12);
    for (int i = 0; i < 8; i++) nonce[4 + i] = (unsigned char)(count >> (8 * i));
}

/* Bytes written to out, or -1. len is at most 1024. */
static int rcs_seal(rcs_channel_t *r, const unsigned char *data, int len, unsigned char *out) {
    unsigned char nonce[12];
    out[0] = len & 255;
    out[1] = len >> 8;
    rcs_nonce(nonce, r->out_count);
    if (chacha20_poly1305_encrypt_aad(r->out_key, nonce, out, 2, data, len, out + 2, out + 2 + len) < 0) return -1;
    r->out_count++;
    return len + 18;
}

/* Decrypt what arrived. -1 ends the connection. */
static int rcs_feed(rcs_channel_t *r, const unsigned char *data, int len) {
    if (len > RCS_BUFFER - r->cipher_len) return -1;
    memcpy(r->cipher + r->cipher_len, data, len);
    r->cipher_len += len;
    int off = 0;
    while (r->cipher_len - off >= 2) {
        const unsigned char *p = r->cipher + off;
        int size = p[0] | p[1] << 8;
        unsigned char nonce[12];
        if (size > 1024 || size > RCS_BUFFER - r->plain_len) return -1;
        if (r->cipher_len - off < size + 18) break;
        rcs_nonce(nonce, r->in_count);
        if (chacha20_poly1305_decrypt_aad(r->in_key, nonce, p, 2, p + 2, size, p + 2 + size,
                                          r->plain + r->plain_len) < 0) return -1;
        r->in_count++;
        r->plain_len += size;
        off += size + 18;
    }
    memmove(r->cipher, r->cipher + off, r->cipher_len - off);
    r->cipher_len -= off;
    return 0;
}

/* Field 1 of a MediaRemote protobuf message is its type. */
static int rcs_message_type(const unsigned char *p, uint64_t len) {
    if (len < 2 || p[0] != 8) return -1;
    int type = 0;
    for (uint64_t i = 1; i < len && i < 5; i++) {
        type |= (p[i] & 127) << (7 * (i - 1));
        if (!(p[i] & 128)) return type;
    }
    return -1;
}

typedef void (*rcs_message_t)(void *cls, int type, int size);

/* Take one complete message. 1: *reply needs sending, 2: nothing to send,
 * 0: more bytes needed, -1: broken. */
static int rcs_next(rcs_channel_t *r, unsigned char reply[RCS_HEADER], rcs_message_t message, void *cls) {
    if (r->plain_len < RCS_HEADER) return 0;
    const unsigned char *p = r->plain;
    uint32_t size = (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
    if (size < RCS_HEADER || size > RCS_BUFFER) return -1;
    if ((uint32_t)r->plain_len < size) return 0;
    int sync = !memcmp(p + 4, "sync", 4);
    if (size > RCS_HEADER + 8 && !memcmp(p + RCS_HEADER, "bplist00", 8)) {
        plist_t root = NULL;
        plist_from_bin((const char *)p + RCS_HEADER, size - RCS_HEADER, &root);
        plist_t params = PLIST_IS_DICT(root) ? plist_dict_get_item(root, "params") : NULL;
        plist_t data = PLIST_IS_DICT(params) ? plist_dict_get_item(params, "data") : NULL;
        uint64_t len = 0, at = 0;
        const unsigned char *d = data && PLIST_IS_DATA(data) ? (const void *)plist_get_data_ptr(data, &len) : NULL;
        while (d && at < len) {
            uint64_t n = 0;
            int shift = 0;
            while (at < len && shift < 35) {
                n |= (uint64_t)(d[at] & 127) << shift;
                shift += 7;
                if (!(d[at++] & 128)) break;
            }
            if (!n || n > len - at) break;
            message(cls, rcs_message_type(d + at, n), (int)n);
            at += n;
        }
        if (root) plist_free(root);
    }
    if (sync) {
        memset(reply, 0, RCS_HEADER);
        reply[3] = RCS_HEADER;
        memcpy(reply + 4, "rply", 4);
        memcpy(reply + 20, p + 20, 8);
    }
    memmove(r->plain, r->plain + size, r->plain_len - size);
    r->plain_len -= size;
    return sync ? 1 : 2;
}
#endif
