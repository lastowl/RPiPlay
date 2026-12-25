#include <stdio.h>
#include <string.h>
#include "http_request.h"
#include "../../webos-build/photo_orientation.h"

static int check_orientation(void) {
    /* APP0, then an EXIF APP1 with a little-endian primary directory. */
    unsigned char jpeg[] = {
        255,216, 255,224,0,2, 255,225,0,34, 'E','x','i','f',0,0,
        'I','I',42,0, 8,0,0,0, 1,0, 18,1, 3,0, 1,0,0,0,
        6,0,0,0, 0,0,0,0, 255,217
    };
    for (size_t i = 0; i < sizeof(jpeg)-2; i++)
        if (photo_orientation(jpeg, i) != 1) return 0;
    if (photo_orientation(jpeg, sizeof(jpeg)) != 6 ||
        photo_orientation(jpeg, sizeof(jpeg)) != 1) return 0;
    jpeg[34] = 8;
    jpeg[24] = 255; /* directory exceeds APP1 */
    if (photo_orientation(jpeg, sizeof(jpeg)) != 1) return 0;
    jpeg[24] = 1;
    jpeg[23] = 128; /* out-of-bounds directory offset */
    if (photo_orientation(jpeg, sizeof(jpeg)) != 1) return 0;
    jpeg[23] = 0;
    jpeg[30] = 2; /* invalid count for a single SHORT */
    if (photo_orientation(jpeg, sizeof(jpeg)) != 1) return 0;
    jpeg[30] = 1;
    return photo_orientation(jpeg, sizeof(jpeg)) == 8;
}

static int check(const char *method, char *msg, int len, int split) {
    http_request_t *r = http_request_init();
    for (int off = 0; off < len;) {
        int n = split < 0 ? 1 : (!off && split ? split : len - off);
        if (http_request_add_data(r, msg + off, n)) break;
        off += n;
    }
    int size = 0;
    const char *body = http_request_get_data(r, &size);
    int ok = !http_request_has_error(r) && http_request_is_complete(r) &&
        !strcmp(http_request_get_method(r), method) &&
        !strcmp(http_request_get_url(r), "/stream") &&
        size == 4096 && body && !memcmp(body, msg + len - size, size);
    http_request_destroy(r);
    return ok;
}

static int seek_pair(void) {
    const char wire[] = "FLUSHBUFFERED /s RTSP/1.0\r\nCSeq: 7\r\nContent-Length: 4\r\n\r\nA\0BC"
                        "SETRATEANCHORTIME /s RTSP/1.0\r\nCSeq: 8\r\nContent-Length: 3\r\n\r\nDEF";
    int size = sizeof(wire)-1;
    for (int split = 1; split <= size; ++split) {
        int seen = 0;
        http_request_t *r = NULL;
        for (int i=0; i<size;) {
            if (!r) r = http_request_init();
            int n = http_request_consume(r, wire+i, (i<split ? split : size)-i);
            if (n <= 0) return 0;
            i += n;
            if (!http_request_is_complete(r)) continue;
            int len;
            const char *data = http_request_get_data(r,&len);
            if (seen >= 2 || strcmp(http_request_get_method(r),seen ? "SETRATEANCHORTIME":"FLUSHBUFFERED") ||
                strcmp(http_request_get_header(r,"CSeq"),seen ? "8":"7") ||
                len != (seen ? 3:4) || memcmp(data,seen ? "DEF":"A\0BC",len)) return 0;
            http_request_destroy(r);
            r = NULL;
            ++seen;
        }
        if (seen != 2 || r) return 0;
    }
    return 1;
}

int main(void) {
    const char *methods[] = {"SETUP", "POST", "SETPEERS", "SETPEERSX",
                             "FLUSHBUFFERED", "SETRATEANCHORTIME", NULL};
    int failed = !check_orientation();
    printf("Photo orientation: %s\n", failed ? "FAIL" : "PASS");
    for (int i = 0; methods[i]; ++i) {
        char msg[4608];
        int h = snprintf(msg, sizeof(msg),
            "%s /stream %s\r\nCSeq: 1\r\nContent-Length: 4096\r\n\r\n",
            methods[i], i == 1 ? "HTTP/1.1" : "RTSP/1.0");
        for (int j = 0; j < 4096; ++j) msg[h+j] = (char)j;
        int errors = 0;
        // Bytewise, single buffer, then every split across the header.
        for (int split = -1; split <= h; ++split)
            errors += !check(methods[i], msg, h + 4096, split);
        printf("%s: %d/%d passed\n", methods[i], h + 2 - errors, h + 2);
        failed += errors;
    }
    int pair = seek_pair();
    printf("Coalesced seek commands at every split: %s\n",pair ? "PASS":"FAIL");
    failed += !pair;
    char chunk[4096] = {0};
    for (int extra = 0; extra < 2; extra++) {
        http_request_t *r = http_request_init();
        char head[180];
        int n = snprintf(head,sizeof(head),
            "PUT /photo HTTP/1.1\r\nx-apple-assetkey: a\r\nContent-Length: %d\r\n\r\n",
            8388608 + extra);
        http_request_add_data(r,head,n);
        for (int j=0; j<2048; j++) http_request_add_data(r,chunk,sizeof(chunk));
        if (extra) http_request_add_data(r,chunk,1);
        const char *key = http_request_get_header(r,"X-Apple-AssetKey");
        int ok = key && !strcmp(key,"a") && (extra ? http_request_has_error(r) :
            !http_request_has_error(r) && http_request_is_complete(r));
        failed += !ok;
        printf("Photo %d bytes: %s\n",8388608+extra,ok ? "PASS" : "FAIL");
        http_request_destroy(r);
    }
    return failed != 0;
}
