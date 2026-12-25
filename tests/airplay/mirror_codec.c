/* A quality change to an H.264 offer keeps the HEVC stream already running,
 * while a new session still follows the offer. */
#ifdef __APPLE__
#include <netinet/in.h>
#include <netinet/tcp.h>
#define SOL_TCP IPPROTO_TCP
#define TCP_KEEPIDLE TCP_KEEPALIVE
#endif
#include "raop_rtp_mirror.c"
#include <unistd.h>

static volatile enum mirror_probe offer = MIRROR_QHD60;
enum mirror_probe mirror_profile(void) { return offer; }
static volatile int configs, last;
static void video(void *cls, raop_ntp_t *ntp, h264_decode_struct *data) {
    (void)cls; (void)ntp;
    configs++;
    last = data->frame_type;
}

static volatile int ends;
static void ended(void *cls) { (void)cls; ends++; }

static int start(raop_rtp_mirror_t *r) {
    unsigned short port = 0;
    raop_rtp_start_mirror(r, 0, &port);
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(port),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0 && !connect(fd, (struct sockaddr *)&to, sizeof(to)));
    return fd;
}

static int config(int fd, const unsigned char *body, int len) {
    unsigned char h[128] = {0};
    h[0] = len; h[4] = 1;
    configs = 0;
    assert(write(fd, h, 128) == 128 && write(fd, body, len) == len);
    usleep(60000);
    return configs;
}

int main(void) {
    unsigned char ip[] = {127,0,0,1}, zero[32] = {0}, hevc[138] = {0};
    static const unsigned char sets[] = {32,0,1,0,2,0x40,1, 33,0,1,0,2,0x42,1, 34,0,1,0,2,0x44,1};
    static const unsigned char avc[] = {1,66,0,30,255,225,0,2,0x67,1,1,0,2,0x68,1};
    memcpy(hevc+4, "hvc1", 4);
    memcpy(hevc+90, "hvcC", 4);
    hevc[115] = 3; hevc[116] = 3;
    memcpy(hevc+117, sets, sizeof(sets));
    logger_t *log = logger_init();
    raop_callbacks_t cb = {0};
    cb.video_process = video;
    cb.video_end = ended;
    raop_rtp_mirror_t *r = raop_rtp_mirror_init(log, &cb, NULL, ip, 4, zero, zero);
    assert(r);
    int fd = start(r);
    assert(config(fd, hevc, sizeof(hevc)) == 1 && last == 2);
    offer = MIRROR_UHD30;
    assert(config(fd, hevc, sizeof(hevc)) == 1 && last == 2);
    assert(config(fd, avc, sizeof(avc)) == 1 && last == 0);
    close(fd);
    raop_rtp_mirror_stop(r);
    fd = start(r);
    assert(!config(fd, hevc, sizeof(hevc)));
    assert(config(fd, avc, sizeof(avc)) == 1);

    /* The phone came back: the old connection ending leaves the new picture. */
    raop_rtp_mirror_t *again = raop_rtp_mirror_init(log, &cb, NULL, ip, 4, zero, zero);
    int fd2 = start(again);
    assert(config(fd2, avc, sizeof(avc)) == 1);
    close(fd);
    raop_rtp_mirror_stop(r);
    raop_rtp_mirror_over(r, "test");
    raop_rtp_mirror_destroy(r);
    assert(!ends);
    /* A closed stream may be opened again, but not for ever. */
    close(fd2);
    usleep(1000000);
    assert(!ends);
    usleep(3200000);
    assert(ends == 1);
    raop_rtp_mirror_destroy(again);
    assert(ends == 1);
    logger_destroy(log);
    return 0;
}
