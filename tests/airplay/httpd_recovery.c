/* Exercise the real accept/receive/cleanup loop. Restrict the listener to
 * loopback and use synthetic control keys instead of pairing a device. */
#include "netutils.h"
static int local_listener(unsigned short *, int, int);
#define netutils_init_socket local_listener
#include "httpd.c"
#undef netutils_init_socket

static struct sockaddr_in endpoint;
static int local_listener(unsigned short *port, int ipv6, int udp) {
    assert(!ipv6 && !udp && !*port);
    endpoint = (struct sockaddr_in){.sin_family=AF_INET, .sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    socklen_t len = sizeof(endpoint);
    assert(fd >= 0 && bind(fd, (struct sockaddr *)&endpoint, len) == 0);
    assert(getsockname(fd, (struct sockaddr *)&endpoint, &len) == 0);
    *port = ntohs(endpoint.sin_port);
    return fd;
}

/* Only the server thread mutates these counters. Read them after join. */
static unsigned opened, destroyed, upgrades, requests;
static void *begin(void *ctx, unsigned char *local, int llen, unsigned char *peer, int plen) {
    assert(llen == 4 && plen == 4 && local[0] == 127 && peer[0] == 127);
    opened++;
    return calloc(1, sizeof(int));
}

static void end(void *ctx) {
    destroyed++;
    free(ctx);
}

static void handle(void *ctx, http_request_t *request, http_response_t **response) {
    int *state = ctx;
    if ((*state)++ == 0) {
        assert(!strcmp(http_request_get_url(request), "/pair-verify"));
        upgrades++;
    } else {
        assert(!strcmp(http_request_get_method(request), "OPTIONS"));
        requests++;
    }
    *response = http_response_init("RTSP/1.0", 200, "OK");
    http_response_finish(*response, NULL, 0);
}

static int upgrade(void *ctx) { return *(int *)ctx == 1; }
static const uint8_t in[32] = {1}, out[32] = {2};
static int keys(void *ctx, uint8_t *sendkey, uint8_t *recvkey) {
    memcpy(sendkey, out, 32);
    memcpy(recvkey, in, 32);
    return 0;
}

static const char verify[] = "POST /pair-verify RTSP/1.0\r\nContent-Length: 0\r\n\r\n";
static const char ok[] = "RTSP/1.0 200 OK\r\n\r\n";
static int client(int partial) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0 && connect(fd, (struct sockaddr *)&endpoint, sizeof(endpoint)) == 0);
    int size = sizeof(verify)-1-partial;
    assert(send(fd, verify, size, 0) == size);
    if (!partial) {
        char buf[sizeof(ok)-1];
        assert(recv(fd, buf, sizeof(buf), MSG_WAITALL) == sizeof(buf));
        assert(!memcmp(buf, ok, sizeof(buf)));
    }
    return fd;
}

static void control(int fd, unsigned seq, int truncate) {
    static const uint8_t message[] = "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\n\r\n";
    enum { N = sizeof(message)-1, M = sizeof(ok)-1 };
    uint8_t nonce[12] = {[4]=seq}, record[N+18] = {N}, reply[M+18], plain[M];
    assert(chacha20_poly1305_encrypt_aad(in, nonce, record, 2, message, N,
                                        record+2, record+2+N) == N);
    int size = sizeof(record)-truncate;
    assert(send(fd, record, size, 0) == size);
    if (truncate) return;
    assert(recv(fd, reply, sizeof(reply), MSG_WAITALL) == sizeof(reply));
    assert(chacha20_poly1305_decrypt_aad(out, nonce, reply, 2, reply+2, M,
                                        reply+2+M, plain) == M);
    assert(!memcmp(plain, ok, M));
}

int main(void) {
    unsetenv("RPIPLAY_TRACE");
    logger_t *logger = logger_init();
    httpd_callbacks_t callbacks = {.conn_init=begin, .conn_destroy=end, .conn_request=handle,
                                   .conn_hap=upgrade, .conn_hap_keys=keys};
    httpd_t *server = httpd_init(logger, &callbacks, 2);
    enum { ROUNDS = 16 };
    for (int run=1; run<=2; ++run) {
        unsigned short port = 0;
        assert(httpd_start(server, &port) == 1);
        int stable = client(0);
        for (unsigned i=0; i<ROUNDS; ++i) {
            /* Only one free slot. Each reconnect depends on its predecessor
             * being removed, including its partial request or HAP frame. */
            close(client(1));
            int transient = client(0);
            control(transient, 0, 0);
            control(transient, 1, 1+i);
            close(transient);
            control(stable, i, 0);
        }
        int recovered = client(0);
        control(recovered, 0, 0);
        httpd_stop(server);
        assert(server->open_connections == 0 && !httpd_is_running(server));
        assert(opened == run*(2*ROUNDS+2) && opened == destroyed);
        assert(upgrades == run*(ROUNDS+2) && requests == run*(2*ROUNDS+1));
        close(recovered);
        close(stable);
    }
    httpd_destroy(server);
    logger_destroy(logger);
    return 0;
}
