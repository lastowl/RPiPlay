/* Exercise abrupt disconnects and repeated stops using a local TCP sender. */
#ifdef __APPLE__
#include <netinet/in.h>
#include <netinet/tcp.h>
#define SOL_TCP IPPROTO_TCP
#define TCP_KEEPIDLE TCP_KEEPALIVE
#endif
#include "raop_rtp_mirror.c"
#include <unistd.h>

static int connect_sender(unsigned short port) {
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0 && connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    return fd;
}

int main(void) {
    unsigned char ip[] = {127,0,0,1}, key[32] = {0}, header[128] = {0};
    logger_t *log = logger_init();
    raop_callbacks_t cb = {0};
    raop_rtp_mirror_t *r = raop_rtp_mirror_init(log, &cb, NULL, ip, 4, key, key);
    assert(r);
    for (int i = 0; i < 5; i++) {
        unsigned short port = 0;
        raop_rtp_start_mirror(r, 0, &port);
        assert(port);
        int first = connect_sender(port);
        assert(write(first, header, 9) == 9);
        close(first);
        usleep(20000);
        int second = connect_sender(port);
        /* A partial frame followed by EOF must exit the worker cleanly. */
        header[0] = 32;
        header[4] = 2;
        assert(write(second, header, sizeof(header)) == sizeof(header));
        close(second);
        for (int j = 0; j < 100; j++) {
            MUTEX_LOCK(r->run_mutex);
            int running = r->running;
            MUTEX_UNLOCK(r->run_mutex);
            if (!running) break;
            usleep(5000);
        }
        raop_rtp_mirror_stop(r);
        assert(r->joined && r->mirror_data_sock == -1);
        raop_rtp_mirror_stop(r);
    }
    raop_rtp_mirror_destroy(r);
    logger_destroy(log);
    return 0;
}
