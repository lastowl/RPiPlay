/*
 * AirPlay password (RFC 2617 Digest) for client access control.
 *
 * Ported from UxPlay's lib/pairing.c (pairing_digest_verify, random_pin),
 * Copyright (C) the UxPlay authors, GPL-3.0; reworked for RPiPlay with
 * bounded buffers. The receiver advertises pw=true; iOS asks for the
 * "AirPlay Password" after the first 401 and answers with
 *   Authorization: Digest username="AirPlay", realm="raop", nonce="..",
 *                  uri="..", response=".."   (qop/nc/cnonce if offered)
 */

#include <stdio.h>
#include <string.h>

#include <openssl/md5.h>
#include <openssl/rand.h>

#include "raop_auth.h"

#define FIELD_MAX 256

/* Copies the value of name="value" (or name=value up to ',') from header. */
static int
get_field(const char *header, const char *name, char *out, size_t out_len) {
    size_t name_len = strlen(name);
    const char *p = header;
    while ((p = strstr(p, name)) != NULL) {
        /* whole word only: "nonce" must not match "cnonce" */
        if ((p == header || p[-1] == ' ' || p[-1] == ',') && p[name_len] == '=') break;
        p += name_len;
    }
    if (!p) return 0;
    p += name_len + 1;
    const char *end;
    if (*p == '"') {
        p++;
        end = strchr(p, '"');
    } else {
        end = p + strcspn(p, ", ");
    }
    if (!end || (size_t) (end - p) >= out_len) return 0;
    memcpy(out, p, end - p);
    out[end - p] = '\0';
    return 1;
}

static void
md5_hex(const char *text, char out[33]) {
    unsigned char digest[MD5_DIGEST_LENGTH];
    MD5((const unsigned char *) text, strlen(text), digest);
    for (int i = 0; i < MD5_DIGEST_LENGTH; i++) {
        snprintf(out + 2 * i, 3, "%02x", digest[i]);
    }
}

int
raop_auth_digest_ok(const char *method, const char *authorization,
                    const char *password, const char *nonce) {
    char username[FIELD_MAX], realm[FIELD_MAX], their_nonce[FIELD_MAX], uri[FIELD_MAX];
    char response[FIELD_MAX], qop[FIELD_MAX], nc[FIELD_MAX], cnonce[FIELD_MAX];
    char ha1[33], ha2[33], expect[33];
    char raw[4 * FIELD_MAX];

    if (!method || !authorization || !password || !nonce) return 0;
    if (strncmp(authorization, "Digest ", 7)) return 0;
    if (!get_field(authorization, "username", username, sizeof(username)) ||
        !get_field(authorization, "realm", realm, sizeof(realm)) ||
        !get_field(authorization, "nonce", their_nonce, sizeof(their_nonce)) ||
        !get_field(authorization, "uri", uri, sizeof(uri)) ||
        !get_field(authorization, "response", response, sizeof(response))) {
        return 0;
    }
    /* Only the nonce this receiver issued last: no replay of an old answer */
    if (strcmp(their_nonce, nonce)) return 0;

    snprintf(raw, sizeof(raw), "%s:%s:%s", username, realm, password);
    md5_hex(raw, ha1);
    snprintf(raw, sizeof(raw), "%s:%s", method, uri);
    md5_hex(raw, ha2);
    if (get_field(authorization, "qop", qop, sizeof(qop))) {
        if (!get_field(authorization, "nc", nc, sizeof(nc)) ||
            !get_field(authorization, "cnonce", cnonce, sizeof(cnonce))) {
            return 0;
        }
        snprintf(raw, sizeof(raw), "%s:%s:%s:%s:%s:%s", ha1, their_nonce, nc, cnonce, qop, ha2);
    } else {
        snprintf(raw, sizeof(raw), "%s:%s:%s", ha1, their_nonce, ha2);
    }
    md5_hex(raw, expect);
    for (char *c = response; *c; c++) {
        if (*c >= 'A' && *c <= 'F') *c += 'a' - 'A';
    }
    return strcmp(expect, response) == 0;
}

int
raop_auth_make_nonce(char out[33]) {
    unsigned char bytes[16];
    if (RAND_bytes(bytes, sizeof(bytes)) != 1) return 0;
    for (int i = 0; i < 16; i++) {
        snprintf(out + 2 * i, 3, "%02x", bytes[i]);
    }
    return 1;
}

int
raop_auth_random_pin(char out[5]) {
    unsigned char bytes[4];
    if (RAND_bytes(bytes, sizeof(bytes)) != 1) return 0;
    unsigned long v = ((unsigned long) bytes[0] << 24) | ((unsigned long) bytes[1] << 16) |
                      ((unsigned long) bytes[2] << 8) | bytes[3];
    snprintf(out, 5, "%04lu", v % 10000);
    return 1;
}
