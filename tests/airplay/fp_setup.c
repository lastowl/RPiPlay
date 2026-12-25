/* Exercise the real request parser and RTSP dispatcher in memory. No listener,
 * discovery, device credentials or captured payloads are needed. */
#include "raop.c"

static void flush_video(void *cls) { (void)cls; }

static char last_status[128];
static void diagnostic(void *cls, int level, const char *message) {
    (void)cls;
    (void)level;
    if (!strncmp(message, "fp-setup ", 9))
        snprintf(last_status, sizeof(last_status), "%s", message);
}

static void dispatch(raop_conn_t *conn, const char *target, const void *body, int size,
                     int status, int reply_size, int http) {
    char header[256], expected[100], copy[1024];
    int n = snprintf(header, sizeof(header), "%s %s\r\n%sContent-Length: %d\r\n\r\n",
                     target, http ? "HTTP/1.1" : "RTSP/1.0",
                     http ? "" : "CSeq: 42\r\n", size);
    assert(n > 0 && n < (int)sizeof(header));
    http_request_t *request = http_request_init();
    assert(http_request_consume(request, header, n) == n);
    const char *p = body;
    for (int i = 0; i < size; i++)
        assert(http_request_consume(request, p+i, 1) == 1);
    assert(http_request_is_complete(request));
    http_response_t *response = NULL;
    conn_request(conn, request, &response);
    assert(response);
    const char *wire = http_response_get_data(response, &n);
    assert(n > 0 && n < (int)sizeof(copy));
    memcpy(copy, wire, n);
    copy[n] = 0;
    snprintf(expected, sizeof(expected), "%s %d ", http ? "HTTP/1.1" : "RTSP/1.0", status);
    assert(!strncmp(copy, expected, strlen(expected)));
    if (!http) assert(strstr(copy, "\r\nCSeq: 42\r\n"));
    char *end = strstr(copy, "\r\n\r\n");
    assert(end && n - (end + 4 - copy) == reply_size);
    if (reply_size || !strcmp(target, "POST /fp-setup")) {
        snprintf(expected, sizeof(expected), "\r\nContent-Length: %d\r\n", reply_size);
        assert(strstr(copy, expected));
    }
    if (reply_size) {
        assert(strstr(copy, "Content-Type: application/octet-stream\r\n"));
        assert(!memcmp(end + 4, "FPLY", 4) && end[8] == 3);
        assert(end[10] == (reply_size == 142 ? 2 : 4));
    } else {
        assert(!strstr(copy, "Content-Type: application/octet-stream"));
    }
    assert(!conn->raop_ntp && !conn->raop_rtp && !conn->raop_rtp_mirror);
    http_request_destroy(request);
    http_response_destroy(response);
}

static void setup(raop_conn_t *conn, const void *data, int n, int status, int reply_size) {
    dispatch(conn, "POST /fp-setup", data, n, status, reply_size, 0);
}

static void media_setup(raop_conn_t *conn, int iv_size, int key_size, int status) {
    plist_t root = plist_new_dict();
    char placeholder[80] = {0}, *body = NULL;
    uint32_t length = 0;
    if (iv_size) plist_dict_set_item(root, "eiv", plist_new_data(placeholder, iv_size));
    if (key_size) plist_dict_set_item(root, "ekey", plist_new_data(placeholder, key_size));
    plist_to_bin(root, &body, &length);
    dispatch(conn, "SETUP rtsp://localhost/test", body, length, status, 0, 0);
    plist_mem_free(body);
    plist_free(root);
}

int main(void) {
    int generated;
    unsigned char local[] = {127, 0, 0, 1};
    raop_t server = {0};
    server.logger = logger_init();
    logger_set_level(server.logger, LOGGER_INFO);
    logger_set_callback(server.logger, diagnostic, NULL);
    server.pairing = pairing_init_generate("", "", &generated);
    server.callbacks.video_flush = flush_video;
    assert(server.pairing);
    raop_conn_t *a = conn_init(&server, local, 4, local, 4);
    raop_conn_t *b = conn_init(&server, local, 4, local, 4);
    assert(a && b);

    /* Synthetic envelopes only. Older version numbers are observations or
     * test inputs, never claims about the shape of a working older exchange. */
    unsigned char first[16] = {'F','P','L','Y',3,1,1,0,0,0,0,4};
    unsigned char last[164] = {'F','P','L','Y',3,1,3,0,0,0,0,152};
    for (int v = 1; v <= 2; ++v) {
        first[4] = v;
        setup(a, first, sizeof(first), 501, 0);
        char expected[100];
        snprintf(expected, sizeof(expected), "fp-setup version=%d bytes=16 status=501", v);
        assert(!strcmp(last_status, expected));
    }
    first[4] = 3;
    setup(a, NULL, 0, 400, 0);
    setup(a, first, 11, 400, 0);
    setup(a, first, 15, 400, 0);
    for (int i = 0; i < 12; ++i) {
        if (i == 4) continue;
        first[i] ^= 1;
        setup(a, first, sizeof(first), 400, 0);
        first[i] ^= 1;
    }
    first[14] = 4;
    setup(a, first, sizeof(first), 400, 0);
    first[14] = 0;
    dispatch(a, "POST /fp-setup", first, sizeof(first), 400, 0, 1);
    setup(a, last, sizeof(last), 455, 0);
    setup(a, first, sizeof(first), 200, 142);
    setup(b, last, sizeof(last), 455, 0);
    setup(a, last, sizeof(last), 200, 32);
    setup(a, last, sizeof(last), 455, 0);

    /* A declined restart or a full teardown invalidates the preceding state. */
    setup(a, first, sizeof(first), 200, 142);
    setup(a, last, sizeof(last), 200, 32);
    first[4] = 2;
    setup(a, first, sizeof(first), 501, 0);
    media_setup(a, 16, 72, 455);
    media_setup(a, 15, 72, 400);
    media_setup(a, 16, 71, 400);
    media_setup(a, 0, 72, 400);
    media_setup(a, 16, 0, 400);
    first[4] = 3;
    setup(a, first, sizeof(first), 200, 142);
    dispatch(a, "TEARDOWN rtsp://localhost/test", NULL, 0, 200, 0, 0);
    setup(a, last, sizeof(last), 455, 0);
    setup(a, first, sizeof(first), 200, 142);
    setup(a, last, sizeof(last), 200, 32);
    assert(!a->authenticated && !b->authenticated);
    server.access = RAOP_ACCESS_PIN;
    media_setup(a, 16, 72, 470);
    conn_destroy(a);
    conn_destroy(b);
    pairing_destroy(server.pairing);
    logger_destroy(server.logger);
    return 0;
}
