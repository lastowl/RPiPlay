/* A paired mirror stream asks for a full picture when the renderer is waiting
 * for one and when a frame cannot be decrypted, and not otherwise. */
#ifdef __APPLE__
#include <netinet/in.h>
#include <netinet/tcp.h>
#define SOL_TCP IPPROTO_TCP
#define TCP_KEEPIDLE TCP_KEEPALIVE
#endif
#include "raop_rtp_mirror.c"
#include "crypto.h"
#include <unistd.h>

static int waiting;
static volatile int frames;
static void video(void *cls, raop_ntp_t *ntp, h264_decode_struct *data) {
    (void)cls; (void)ntp;
    data->want_key = (data->frame_type & 1) && waiting;
    frames++;
}

static void send_packet(int fd, int type, const unsigned char *body, int len) {
    unsigned char h[128] = {0};
    h[0] = len; h[4] = type;
    assert(write(fd, h, 128) == 128 && write(fd, body, len) == len);
}

static void send_frame(int fd, const unsigned char *key, uint64_t count) {
    unsigned char plain[6] = {0,0,0,2,0x41,1}, h[128] = {0}, nonce[12] = {0}, out[22];
    h[0] = sizeof(out);
    for (int i = 0; i < 8; i++) nonce[4+i] = count >> (8*i);
    assert(chacha20_poly1305_encrypt_aad(key, nonce, h, 128, plain, 6, out, out+6) >= 0);
    assert(write(fd, h, 128) == 128 && write(fd, out, sizeof(out)) == sizeof(out));
}

static int asked(music_remote_t *remote, uint64_t now) {
    usleep(60000);
    return music_remote_take_key(remote, now);
}

int main(void) {
    unsigned char ip[] = {127,0,0,1}, zero[32] = {0}, secret[32] = {7}, key[32];
    static const char salt[] = "DataStream-Salt42", info[] = "DataStream-Output-Encryption-Key";
    assert(!hkdf_sha512(secret, 32, (const unsigned char *)salt, strlen(salt),
                        (const unsigned char *)info, strlen(info), key, 32));
    logger_t *log = logger_init();
    raop_callbacks_t cb = {0};
    cb.video_process = video;
    music_remote_t remote;
    music_remote_init(&remote);
    raop_ntp_t *ntp = raop_ntp_init(log, ip, 4, 1);
    raop_rtp_mirror_t *r = raop_rtp_mirror_init(log, &cb, ntp, ip, 4, zero, zero);
    assert(ntp && r);
    raop_rtp_mirror_set_secret(r, secret, 32);
    raop_rtp_mirror_set_remote(r, &remote);
    raop_rtp_init_mirror_chacha(r, 42);
    unsigned short port = 0;
    raop_rtp_start_mirror(r, 0, &port);
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(port),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0 && !connect(fd, (struct sockaddr *)&to, sizeof(to)));

    unsigned char avc[] = {1,66,0,30,255,225,0,2,0x67,1,1,0,2,0x68,1};
    waiting = 1;
    send_packet(fd, 1, avc, sizeof(avc));
    assert(!asked(&remote, 10000) && frames == 1);      /* config alone: a keyframe follows */
    send_frame(fd, key, 0);
    assert(asked(&remote, 20000) && frames == 2);
    waiting = 0;
    send_frame(fd, key, 1);
    assert(!asked(&remote, 30000) && frames == 3);
    unsigned char junk[22] = {1};
    send_packet(fd, 0, junk, sizeof(junk));
    assert(asked(&remote, 40000) && frames == 3);       /* damaged frame is not shown */

    raop_rtp_mirror_set_remote(r, NULL);                /* AirPlay 1: nowhere to ask */
    waiting = 1;
    send_frame(fd, key, 2);
    assert(!asked(&remote, 50000) && frames == 4);
    close(fd);
    raop_rtp_mirror_destroy(r);
    raop_ntp_destroy(ntp);
    MUTEX_DESTROY(remote.lock);
    logger_destroy(log);
    return 0;
}
