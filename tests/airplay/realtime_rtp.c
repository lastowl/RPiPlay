/* Drive the real receiver thread on local datagram pairs without binding ports. */
#include "raop_rtp.c"
#include "crypto.h"
#include <stdatomic.h>
#include <unistd.h>

static atomic_int packets, ticks, flushes, closes, aac;
static atomic_int artwork, clears, legacy_artwork;
enum { ART_SIZE = 4 * 1024 * 1024 };
static atomic_int metadata_count, progress_count, legacy_metadata, legacy_progress;
static const char title[] = "minm\0\0\0\4Test";
static const uint32_t position[3] = { UINT32_MAX - 44100, 0, 88200 };
static pthread_t owner;
static int context;

#define WAIT_FOR(condition) do { \
    for (int i = 0; i < 1000 && !(condition); i++) usleep(1000); \
    assert(condition); \
} while (0)

/* A lost packet is replaced by its later copy, in order, exactly once. */
static void check_redundant_copies(logger_t *logger)
{
    static const unsigned char key[16], iv[16];
    static const int arrive[] = {1, 1, 2, 4, 2, 4, 5, 3, 4, 5, 6, 5, 6};     /* 3 is late */
    raop_buffer_t *b = raop_buffer_init(logger, key, iv, NULL);
    assert(b);
    raop_buffer_set_clear(b);
    int expect = 1;
    for (unsigned i = 0; i < sizeof(arrive) / sizeof(*arrive); i++) {
        unsigned char p[20] = {0x80, 0x60, 0, arrive[i]};
        memset(p + 12, arrive[i], 8);
        assert(raop_buffer_enqueue(b, p, sizeof(p), 0, 1) >= 0);
        unsigned size;
        uint64_t when;
        unsigned char *got;
        while ((got = raop_buffer_dequeue(b, &size, &when, 0))) {
            assert(size == 8 && got[0] == expect++);
            free(got);
        }
    }
    assert(expect == 7);
    raop_buffer_destroy(b);
}

static void *music_open(int codec, unsigned rate, unsigned spf, unsigned bits)
{
    assert(!codec && rate == 48000 && spf == 352 && bits == 24);
    owner = pthread_self();
    return &context;
}

static void check_owner(void *ctx)
{
    assert(ctx == &context && pthread_equal(owner, pthread_self()));
}

static void music_packet(void *ctx, const uint8_t *data, size_t length)
{
    check_owner(ctx);
    assert(length == 4 && !memcmp(data, "test", length));
    packets++;
}

static void music_tick(void *ctx)  { check_owner(ctx); ticks++; }
static void music_flush(void *ctx) { check_owner(ctx); flushes++; }
static void music_close(void *ctx) { check_owner(ctx); closes++; }

static void check_artwork(const uint8_t *data, size_t size)
{
    assert(size == ART_SIZE && data);
    assert(data[0] == 0xff && data[1] == 0 && data[size - 1] == 0xd9);
}

static void music_coverart(void *ctx, const void *data, size_t size)
{
    check_owner(ctx);
    if (!size) {
        assert(!data);
        clears++;
    } else {
        check_artwork(data, size);
        artwork++;
    }
}

static void audio_coverart(void *cls, const void *data, int size)
{
    (void)cls;
    check_artwork(data, size);
    legacy_artwork++;
}

static void music_metadata(void *ctx, const void *data, size_t size)
{
    check_owner(ctx);
    assert(size == sizeof(title) - 1 && !memcmp(data, title, size));
    metadata_count++;
}

static void music_progress(void *ctx, const uint32_t values[3])
{
    check_owner(ctx);
    assert(!memcmp(values, position, sizeof(position)));
    progress_count++;
}

static void audio_metadata(void *cls, const void *data, int size)
{
    (void)cls;
    assert(size == sizeof(title) - 1 && !memcmp(data, title, size));
    legacy_metadata++;
}

static void audio_progress(void *cls, unsigned start, unsigned current, unsigned end)
{
    (void)cls;
    assert(start == position[0] && current == position[1] && end == position[2]);
    legacy_progress++;
}

static void audio_process(void *cls, raop_ntp_t *ntp, aac_decode_struct *data)
{
    (void)cls;
    (void)ntp;
    assert(data->data_len == 4 && !memcmp(data->data, "test", 4));
    aac++;
}

enum { RTP_BYTES = 12 + 4 + 16 + 8 };
static const uint8_t key[32] = { 0 };

static void make_packet_with_key(uint8_t *p, uint8_t seq, const uint8_t *packet_key)
{
    uint8_t nonce[12] = { 0 };
    nonce[11] = seq;
    memset(p, 0, RTP_BYTES);
    p[0] = 0x80;
    p[1] = 96;
    p[3] = seq;
    p[7] = seq;
    assert(chacha20_poly1305_encrypt_aad(packet_key, nonce, p + 4, 8,
           (const uint8_t *)"test", 4, p + 12, p + 16) == 4);
    memcpy(p + 32, nonce + 4, 8);
}

static void make_packet(uint8_t *p, uint8_t seq)
{
    make_packet_with_key(p, seq, key);
}

static void run_stream(raop_rtp_t *rtp, int alac)
{
    int data[2], control[2];
    assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, data) == 0);
    assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, control) == 0);
    raop_rtp_set_music_format(rtp, alac ? 48000 : 0, alac ? 352 : 0, alac ? 24 : 0, NULL);
    rtp->dsock = data[0];
    rtp->csock = control[0];
    rtp->joined = 0;
    rtp->running = 1;
    /* Updates arriving before the first tick should deliver only the latest value. */
    raop_rtp_set_metadata(rtp, "old", 3);
    raop_rtp_set_metadata(rtp, title, sizeof(title) - 1);
    char *image = calloc(ART_SIZE + 1, 1);
    assert(image);
    image[0] = (char)0xff;
    image[ART_SIZE - 1] = (char)0xd9;
    raop_rtp_set_coverart(rtp, "old", 3);
    raop_rtp_set_coverart(rtp, image, ART_SIZE);
    /* Invalid requests must leave the last good update intact. */
    raop_rtp_set_coverart(rtp, image, ART_SIZE + 1);
    raop_rtp_set_coverart(rtp, image, -1);
    raop_rtp_set_coverart(rtp, NULL, 1);
    free(image);
    THREAD_CREATE(rtp->thread, raop_rtp_thread_udp, rtp);
    raop_rtp_set_progress(rtp, position[0], position[1], position[2]);
    int expected = alac ? 1 : 2;
    WAIT_FOR(legacy_metadata == expected && legacy_progress == expected);
    assert(metadata_count == 1 && progress_count == 1);
    assert(legacy_artwork == expected && artwork == 1);
    raop_rtp_set_coverart(rtp, NULL, 0);
    if (alac) WAIT_FOR(clears == 1);

    uint8_t resend[4 + RTP_BYTES] = { 0x80, 0xd6, 0, 0 };
    uint8_t *p = resend + 4;
    make_packet(p, alac ? 42 : 50);
    /* A truncated datagram and a corrupted ciphertext must both be dropped.
     * The intact packet with the same sequence number still has to play. */
    assert(write(data[1], p, 6) == 6);
    p[12] ^= 1;
    assert(write(data[1], p, RTP_BYTES) == RTP_BYTES);
    p[12] ^= 1;
    assert(write(data[1], p, RTP_BYTES) == RTP_BYTES);
    if (alac) {
        WAIT_FOR(packets == 1);
        int before = ticks;
        WAIT_FOR(ticks >= before + 3);
        assert(aac == 0);
        make_packet(p, 43);
        assert(write(control[1], resend, sizeof(resend)) == sizeof(resend));
        WAIT_FOR(packets == 2);
        raop_rtp_flush(rtp, -1);
        WAIT_FOR(flushes == 1);
    } else {
        WAIT_FOR(aac == 1);
    }

    raop_rtp_stop(rtp);
    close(data[1]);
    close(control[1]);
    assert(closes == 1 && packets == 2 && flushes == 1);
    assert(legacy_artwork == expected && artwork == 1 && clears == 1);
}

/* A packet lost before any control message: the request must still reach the
 * control port named in SETUP. */
static void check_early_resend(raop_rtp_t *rtp)
{
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t len = sizeof(to);
    int control = socket(AF_INET, SOCK_DGRAM, 0), data = socket(AF_INET, SOCK_DGRAM, 0);
    struct timeval wait = { 3, 0 };
    assert(control >= 0 && data >= 0 && !bind(control, (struct sockaddr *)&to, sizeof(to)));
    assert(!getsockname(control, (struct sockaddr *)&to, &len));
    assert(!setsockopt(control, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait)));

    unsigned short control_port = 0, data_port = 0;
    raop_rtp_set_music_format(rtp, 0, 0, 0, NULL);
    raop_rtp_start_audio(rtp, 1, ntohs(to.sin_port), &control_port, &data_port);
    assert(control_port && data_port);
    to.sin_port = htons(data_port);
    uint8_t p[RTP_BYTES], ask[16];
    make_packet(p, 70);
    assert(sendto(data, p, sizeof(p), 0, (struct sockaddr *)&to, sizeof(to)) == sizeof(p));
    make_packet(p, 73);
    assert(sendto(data, p, sizeof(p), 0, (struct sockaddr *)&to, sizeof(to)) == sizeof(p));
    assert(recv(control, ask, sizeof(ask), 0) == 8);
    assert(ask[1] == 0xd5 && ask[5] == 71 && ask[7] == 2);
    raop_rtp_stop(rtp);
    close(control);
    close(data);
}

/* Classic music: each packet arrives with its RTP time, and a sync turns into
 * a local time once the sender has answered a timing request. */
static const int64_t SENDER_AHEAD = 5000000000;     /* its clock, microseconds */
static atomic_int timed, clocks, answers;
static _Atomic uint32_t timed_rtp, clock_rtp;
static _Atomic int64_t clock_due;

static void *classic_open(int codec, unsigned rate, unsigned spf, unsigned bits)
{
    assert(codec == RAOP_MUSIC_PCM && rate == 44100 && spf == 352 && bits == 16);
    owner = pthread_self();
    return &context;
}
static void no_packet(void *ctx, const uint8_t *data, size_t length)
{
    (void)ctx; (void)data; (void)length;
    abort();
}
static void music_packet_at(void *ctx, const uint8_t *data, size_t length, uint32_t rtp)
{
    check_owner(ctx);
    assert(length == 4 && !memcmp(data, "test", 4));
    timed_rtp = rtp;
    timed++;
}
static void music_clock(void *ctx, uint32_t rtp, int64_t due_ns)
{
    check_owner(ctx);
    clock_rtp = rtp;
    clock_due = due_ns;
    clocks++;
}
static void *answer_timing(void *arg)
{
    int fd = *(int *)arg;
    uint8_t p[32];
    struct sockaddr_in from;
    socklen_t len = sizeof(from);
    while (recvfrom(fd, p, sizeof(p), 0, (struct sockaddr *)&from, &len) == 32) {
        struct timeval t;
        memcpy(p + 8, p + 24, 8);
        gettimeofday(&t, NULL);
        uint64_t now = t.tv_sec * 1000000ull + t.tv_usec + SENDER_AHEAD;
        byteutils_put_ntp_timestamp(p, 16, now);
        byteutils_put_ntp_timestamp(p, 24, now);
        assert(sendto(fd, p, sizeof(p), 0, (struct sockaddr *)&from, len) == 32);
        answers++;
        len = sizeof(from);
    }
    return NULL;
}
static int64_t monotonic_ns(void)
{
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
static void send_sync(int fd, uint32_t rtp, int64_t shift_us)
{
    uint8_t p[20] = {0x80, 0xd4, 0, 7};
    struct timeval t;
    gettimeofday(&t, NULL);
    byteutils_put_ntp_timestamp(p, 8, t.tv_sec * 1000000ull + t.tv_usec + SENDER_AHEAD + shift_us);
    for (int i = 0; i < 4; i++) p[4 + i] = rtp >> (24 - 8*i);
    assert(write(fd, p, sizeof(p)) == sizeof(p));
}
static void check_classic_schedule(logger_t *log)
{
    uint8_t ip[] = {127, 0, 0, 1};
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t len = sizeof(to);
    int timing = socket(AF_INET, SOCK_DGRAM, 0), data[2], control[2];
    assert(timing >= 0 && !bind(timing, (struct sockaddr *)&to, sizeof(to)));
    assert(!getsockname(timing, (struct sockaddr *)&to, &len));
    assert(!socketpair(AF_UNIX, SOCK_DGRAM, 0, data) && !socketpair(AF_UNIX, SOCK_DGRAM, 0, control));
    raop_callbacks_t cb = {
        .music_open = classic_open, .music_packet = no_packet, .music_tick = music_tick,
        .music_flush = music_flush, .music_close = music_close,
        .music_packet_at = music_packet_at, .music_clock = music_clock
    };
    raop_ntp_t *ntp = raop_ntp_init(log, ip, 4, ntohs(to.sin_port));
    raop_rtp_t *rtp = raop_rtp_init(log, &cb, ntp, ip, 4, key, key, NULL);
    assert(ntp && rtp && rtp->classic);
    raop_rtp_set_music_format(rtp, 44100, 352, 16, NULL);
    raop_rtp_set_classic_format(rtp, RAOP_MUSIC_PCM, 0);
    rtp->dsock = data[0];
    rtp->csock = control[0];
    rtp->joined = 0;
    rtp->running = 1;
    THREAD_CREATE(rtp->thread, raop_rtp_thread_udp, rtp);

    /* No timing reply yet, so the sync cannot be placed. */
    send_sync(control[1], 5000, 0);
    uint8_t p[16] = {0x80, 96, 0, 1, 0xff, 0xff, 0xff, 0xf0, 0, 0, 0, 0, 't', 'e', 's', 't'};
    assert(write(data[1], p, sizeof(p)) == sizeof(p));
    WAIT_FOR(timed == 1);
    assert(timed_rtp == 0xfffffff0 && !clocks);

    pthread_t server;
    unsigned short port;
    assert(!pthread_create(&server, NULL, answer_timing, &timing));
    raop_ntp_start(ntp, &port);
    WAIT_FOR(raop_ntp_synced(ntp));
    int64_t before = monotonic_ns();
    send_sync(control[1], 5000, 0);
    WAIT_FOR(clocks == 1);
    /* The frame 250 ms earlier is due now, in local time, across the wrap. */
    assert(clock_rtp == 5000u - 11025u);
    assert(llabs(clock_due - before) < 100000000);
    /* A clock unrelated to the timing replies is not used. */
    send_sync(control[1], 5000, 3000000);
    int seen = ticks;
    WAIT_FOR(ticks >= seen + 5);
    assert(clocks == 1);

    raop_rtp_stop(rtp);
    raop_rtp_destroy(rtp);
    raop_ntp_stop(ntp);
    raop_ntp_destroy(ntp);
    shutdown(timing, SHUT_RDWR);
    /* A blocked datagram read need not notice shutdown everywhere. */
    int poke = socket(AF_INET, SOCK_DGRAM, 0);
    sendto(poke, "", 1, 0, (struct sockaddr *)&to, sizeof(to));
    pthread_join(server, NULL);
    close(poke);
    close(timing);
    close(data[1]);
    close(control[1]);
}

int main(void)
{
    uint8_t ip[] = {127, 0, 0, 1};
    logger_t *log = logger_init();
    raop_callbacks_t cb = {
        .music_open = music_open, .music_packet = music_packet, .music_tick = music_tick,
        .music_coverart = music_coverart, .audio_set_coverart = audio_coverart,
        .music_metadata = music_metadata, .music_progress = music_progress,
        .audio_set_metadata = audio_metadata, .audio_set_progress = audio_progress,
        .music_flush = music_flush, .music_close = music_close, .audio_process = audio_process
    };
    check_redundant_copies(log);
    raop_rtp_t *rtp = raop_rtp_init(log, &cb, NULL, ip, 4, key, key, key);
    assert(rtp);
    const uint8_t other[32] = { 1 };
    raop_rtp_set_audio_chacha_key(rtp, other, key);
    run_stream(rtp, 1);
    /* A FLUSH must not let the previously unused key take over. */
    uint8_t wrong[RTP_BYTES];
    make_packet_with_key(wrong, 44, other);
    assert(raop_buffer_enqueue(rtp->buffer, wrong, sizeof(wrong), 0, 1) < 0);
    raop_rtp_set_audio_chacha_key(rtp, key, NULL);
    run_stream(rtp, 0);
    check_early_resend(rtp);
    raop_rtp_set_audio_chacha_key(rtp, key, other);

    /* FLUSH followed by stop/destroy must release queued payloads only once. */
    uint8_t packet[RTP_BYTES];
    make_packet(packet, 60);
    assert(raop_buffer_enqueue(rtp->buffer, packet, sizeof(packet), 0, 1) == 1);
    raop_buffer_flush(rtp->buffer, -1);
    make_packet_with_key(wrong, 61, other);
    assert(raop_buffer_enqueue(rtp->buffer, wrong, sizeof(wrong), 0, 1) < 0);
    raop_buffer_flush(rtp->buffer, -1);
    raop_rtp_destroy(rtp);
    check_classic_schedule(log);
    logger_destroy(log);
    return 0;
}
