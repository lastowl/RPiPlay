/* Synthetic type 96 sender. Keep decryption, real-time scheduling and the
 * ALAC decoder intact. Replace only the TV output with a PCM capture. */
#include "raop_rtp.c"
#include "crypto.h"
#include "realtime_music.h"
#include "buffered_sink.h"
#include <stdatomic.h>

struct buffered_sink { unsigned width; };
static buffered_sink_t sink;
static atomic_uint frames;

buffered_sink_t *buffered_sink_open(unsigned rate) { sink.width = 2; return &sink; }
buffered_sink_t *buffered_sink_open_s32(unsigned rate) { sink.width = 4; return &sink; }
int buffered_sink_poll(buffered_sink_t *s, size_t *capacity, uint64_t *latency)
{
    *capacity = 137; /* Split packets across writes. */
    *latency = 0;
    return 1;
}
static int capture(buffered_sink_t *s, const void *pcm, size_t count, size_t width)
{
    assert(s == &sink && s->width == width);
    assert(fwrite(pcm, 2 * width, count, stdout) == count);
    frames += count;
    return 0;
}
int buffered_sink_write(buffered_sink_t *s, const int16_t *pcm, size_t count)
{
    return capture(s, pcm, count, sizeof(*pcm));
}
int buffered_sink_write_s32(buffered_sink_t *s, const int32_t *pcm, size_t count)
{
    return capture(s, pcm, count, sizeof(*pcm));
}
int buffered_sink_flush(buffered_sink_t *s) { return 0; }
void buffered_sink_close(buffered_sink_t *s) {}

static void send_unit(int fd, const uint8_t key[32], unsigned index, int legacy)
{
    uint8_t raw[4096], p[sizeof(raw) + 36] = {0x80, 96}, nonce[12] = {0};
    int high = getchar(), low = getchar();
    assert(high >= 0 && low >= 0);
    size_t size = high * 256 + low;
    assert(size && size <= sizeof(raw) && fread(raw, 1, size, stdin) == size);
    uint16_t seq = htons((uint16_t)(65535 + index));
    uint32_t timestamp = htonl(index * 352);
    memcpy(p + 2, &seq, 2);
    memcpy(p + 4, &timestamp, 4);
    if (legacy) {
        /* Fixed local test inputs, as supplied to raop_rtp_init below.
         * A legacy packet ends in a partial block when ALAC isn't aligned. */
        unsigned char session[64];
        sha_ctx_t *hash = sha_init();
        sha_update(hash, key, 16);
        sha_update(hash, key, 32);
        sha_final(hash, session, NULL);
        sha_destroy(hash);
        size_t full = size - size % 16;
        aes_ctx_t *ctx = aes_cbc_init(session, key, AES_ENCRYPT);
        aes_cbc_encrypt(ctx, raw, p + 12, (int)full);
        aes_cbc_destroy(ctx);
        memcpy(p + 12 + full, raw + full, size - full);
        assert(write(fd, p, size + 12) == (ssize_t)(size + 12));
        return;
    }
    nonce[11] = index + 1;
    assert(chacha20_poly1305_encrypt_aad(key, nonce, p + 4, 8, raw, size,
           p + 12, p + 12 + size) == (int)size);
    memcpy(p + 28 + size, nonce + 4, 8);
    assert(write(fd, p, size + 36) == (ssize_t)(size + 36));
}

int main(int argc, char **argv)
{
    assert(argc == 5);
    int legacy = !strcmp(argv[4], "ap1");
    assert(legacy || !strcmp(argv[4], "ap2"));
    unsigned expected = atoi(argv[3]);
    uint8_t ip[] = {127, 0, 0, 1}, key[32] = {7};
    logger_t *log = logger_init();
    raop_callbacks_t cb = {
        .music_open = realtime_music_open_codec, .music_packet = realtime_music_packet,
        .music_tick = realtime_music_tick, .music_flush = realtime_music_flush,
        .music_close = realtime_music_close
    };
    raop_rtp_t *rtp = raop_rtp_init(log, &cb, NULL, ip, 4, key, key, key);
    assert(rtp);
    if (!legacy) raop_rtp_set_audio_chacha_key(rtp, key, NULL);
    raop_rtp_set_music_format(rtp, atoi(argv[1]), 352, atoi(argv[2]), NULL);
    int data[2], control[2];
    assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, data) == 0);
    assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, control) == 0);
    rtp->dsock = data[0];
    rtp->csock = control[0];
    rtp->joined = 0;
    rtp->running = 1;
    THREAD_CREATE(rtp->thread, raop_rtp_thread_udp, rtp);
    for (unsigned i = 0; i < 3; ++i) send_unit(data[1], key, i, legacy);
    for (unsigned i = 0; i < 2000 && frames < expected; ++i) usleep(1000);
    raop_rtp_stop(rtp);
    assert(frames == expected);
    close(data[1]);
    close(control[1]);
    raop_rtp_destroy(rtp);
    logger_destroy(log);
    return 0;
}
