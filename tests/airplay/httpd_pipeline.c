/* Exercise the real HTTP dispatcher with deterministic recv boundaries. The
 * response path writes into a local socket pair, without a listening port. */
#include "httpd.c"
#include <unistd.h>

static const char *methods[] = {"FLUSHBUFFERED", "SETRATEANCHORTIME", "TEARDOWN", "SETUP"};
enum { COUNT = sizeof(methods) / sizeof(methods[0]) };
static const uint8_t incoming[32] = {1}, outgoing[32] = {2};

static void handle(void *ctx, http_request_t *r, http_response_t **reply) {
    int i = (*(int *)ctx)++;
    if (i == -1) {
        assert(!strcmp(http_request_get_method(r), "POST"));
        assert(!strcmp(http_request_get_url(r), "/pair-verify"));
        *reply = http_response_init("RTSP/1.0", 200, "OK");
        http_response_finish(*reply, NULL, 0);
        return;
    }
    assert(i < COUNT);
    char seq[] = {(char)('1' + i), 0};
    assert(!strcmp(http_request_get_method(r), methods[i]));
    assert(!strcmp(http_request_get_url(r), "/music"));
    assert(!strcmp(http_request_get_header(r, "CSeq"), seq));
    int n;
    const char *body = http_request_get_data(r, &n);
    assert(n == 4 && body && !memcmp(body, "a\0b", 3) && body[3] == i);
    *reply = http_response_init("RTSP/1.0", 200, "OK");
    http_response_add_header(*reply, "CSeq", seq);
    http_response_finish(*reply, NULL, 0);
}

/* A single synthetic HAP record. Tests use fewer than 256 frames. */
static int encrypt_record(uint8_t *dst, unsigned counter, const uint8_t *src, int size) {
    assert(size > 0 && size <= 1024 && counter < 256);
    uint8_t nonce[12] = {0};
    nonce[4] = counter;
    dst[0] = size & 255;
    dst[1] = size >> 8;
    assert(chacha20_poly1305_encrypt_aad(incoming, nonce, dst, 2, src, size,
                                         dst+2, dst+2+size) == size);
    return size + 18;
}

static void check_replies(int fd, int hap) {
    for (int i = 0; i < COUNT; ++i) {
        char expected[64];
        int n = snprintf(expected, sizeof(expected), "RTSP/1.0 200 OK\r\nCSeq: %d\r\n\r\n", i+1);
        uint8_t buf[128], plain[128];
        int total = n + (hap ? 18 : 0);
        assert(recv(fd, buf, total, MSG_WAITALL) == total);
        if (hap) {
            uint8_t nonce[12] = {0};
            nonce[4] = i;
            assert(buf[0] == n && buf[1] == 0);
            assert(chacha20_poly1305_decrypt_aad(outgoing, nonce, buf, 2, buf+2, n,
                                                 buf+2+n, plain) == n);
        }
        assert(!memcmp(hap ? plain : buf, expected, n));
    }
    uint8_t extra;
    assert(recv(fd, &extra, 1, 0) == 0);
}

static int upgrade(void *ctx) { return *(int *)ctx == 0; }
static int keys(void *ctx, uint8_t out[32], uint8_t in[32]) {
    assert(*(int *)ctx == 0);
    memcpy(out, outgoing, 32);
    memcpy(in, incoming, 32);
    return 0;
}

enum framing { PLAIN, SINGLE, SEPARATE, STRADDLING, UPGRADE };

static void check(httpd_t *server, enum framing framing, int bytewise) {
    uint8_t text[512], wire[1024];
    int ends[COUNT], size = 0, count = 0, frames = 0;
    for (int i = 0; i < COUNT; ++i) {
        size += snprintf((char *)text+size, sizeof(text)-size,
                         "%s /music RTSP/1.0\r\nCSeq: %d\r\nContent-Length: 4\r\n\r\n",
                         methods[i], i+1);
        memcpy(text+size, "a\0b", 3);
        text[size+3] = i;
        size += 4;
        ends[i] = size;
    }
    if (framing == UPGRADE) {
        /* The first encrypted request can follow the final plaintext exchange
         * within the same read. Its reply uses counter zero. */
        count = snprintf((char *)wire, sizeof(wire), "POST /pair-verify RTSP/1.0\r\nCSeq: 0\r\nContent-Length: 0\r\n\r\n");
    }
    if (framing == PLAIN) {
        memcpy(wire, text, size);
        count = size;
    } else {
        /* Split once inside a body and once inside an extension method.
         * The next encrypted record contains parts of adjacent requests. */
        if (framing == STRADDLING) {
            ends[0] -= 2;
            ends[1] += 3;
        }
        int start = 0;
        while (start < size) {
            int end = framing == SINGLE ? size : ends[frames];
            count += encrypt_record(wire+count, frames, text+start, end-start);
            ++frames;
            start = end;
        }
    }
    int pair[2], calls = framing == UPGRADE ? -1 : 0;
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    http_connection_t c = {.connected=1, .socket_fd=pair[0], .user_data=&calls,
                           .hap=framing != PLAIN && framing != UPGRADE};
    memcpy(c.hap_in_key, incoming, sizeof(incoming));
    memcpy(c.hap_out_key, outgoing, sizeof(outgoing));
    for (int pos = 0; pos < count;) {
        int step = bytewise ? 1 : count;
        assert(httpd_receive(server, &c, (const char *)wire+pos, step) == 0);
        pos += step;
    }
    assert(calls == COUNT && !c.hap_inlen);
    assert(c.hap_in_ctr == frames && c.hap_out_ctr == (c.hap ? COUNT : 0));
    if (c.request) http_request_destroy(c.request);
    close(pair[0]);
    if (framing == UPGRADE) {
        const char expected[] = "RTSP/1.0 200 OK\r\n\r\n";
        char reply[sizeof(expected)-1];
        assert(recv(pair[1], reply, sizeof(reply), MSG_WAITALL) == sizeof(reply));
        assert(!memcmp(reply, expected, sizeof(reply)) && c.hap);
    }
    check_replies(pair[1], c.hap);
    close(pair[1]);
}

int main(void) {
    httpd_t server = {.logger=logger_init(), .callbacks={.conn_request=handle, .conn_hap=upgrade, .conn_hap_keys=keys}};
    for (int i = PLAIN; i <= UPGRADE; ++i) {
        check(&server, i, 0);
        check(&server, i, 1);
    }
    logger_destroy(server.logger);
    return 0;
}
