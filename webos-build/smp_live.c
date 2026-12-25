#define _GNU_SOURCE
#include "smp_live.h"
#include <errno.h>
#include <fcntl.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

struct pending {
    struct pending *next;
    size_t size, offset;
    unsigned char bytes[];
};

struct smp_live {
    int listener, fd, failed, ready;
    char sha[65];
    struct pending *head, *tail, *prime, *prime_tail;
    unsigned loading, skipped_pictures, skipped_audio;
    size_t queued, records;
    smp_format format;
    unsigned char *config;
    size_t config_len;
    uint64_t start_us, format_us, first_us, last_pts, video_ns, audio_ns, samples;
    unsigned pictures, audio;
};

static uint64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* An abstract socket has no file permissions. Never send media to an
 * unverified local connector, even if it managed to connect first. */
static int expected_player(int fd, const char *sha) {
    struct ucred peer;
    socklen_t n = sizeof(peer);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &n) || n != sizeof(peer) ||
        peer.pid <= 0) return 0;
    char path[64], hex[65];
    snprintf(path, sizeof(path), "/proc/%d/exe", peer.pid);
    int exe = open(path, O_RDONLY | O_CLOEXEC);
    if (exe < 0) return 0;
    unsigned char block[8192], digest[SHA256_DIGEST_LENGTH];
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    ssize_t got;
    size_t total = 0;
    while ((got = read(exe, block, sizeof(block))) > 0) {
        total += got;
        if (total > 1024 * 1024) break;
        SHA256_Update(&ctx, block, got);
    }
    close(exe);
    if (got || !total) return 0;
    SHA256_Final(digest, &ctx);
    for (unsigned i = 0; i < sizeof(digest); ++i)
        snprintf(hex + 2*i, 3, "%02x", digest[i]);
    return !strcmp(hex, sha);
}

smp_live *smp_live_open(const char *app, const char *sha) {
    struct sockaddr_un addr;
    socklen_t len = smp_address(&addr, app);
    if (!len || !sha || strlen(sha) != 64 || strspn(sha, "0123456789abcdef") != 64 ||
        geteuid() != 0) return NULL;
    smp_live *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->fd = -1;
    strcpy(s->sha, sha);
    s->listener = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (s->listener < 0 || bind(s->listener, (struct sockaddr *)&addr, len) ||
        listen(s->listener, 2)) {
        if (s->listener >= 0) close(s->listener);
        free(s);
        return NULL;
    }
    s->start_us = mono_us();
    return s;
}

static void pop(smp_live *s) {
    struct pending *p = s->head;
    s->queued -= p->size;
    --s->records;
    if (!(s->head = p->next)) s->tail = NULL;
    free(p);
}

static void discard_prime(smp_live *s) {
    while (s->prime) {
        struct pending *p = s->prime;
        s->prime = p->next;
        s->queued -= p->size;
        --s->records;
        ++s->skipped_pictures;
        free(p);
    }
    s->prime_tail = NULL;
}

static void release_prime(smp_live *s) {
    if (!s->prime) return;
    if (s->tail) s->tail->next = s->prime;
    else s->head = s->prime;
    s->tail = s->prime_tail;
    s->prime = s->prime_tail = NULL;
}

static int fail(smp_live *s, const char *why) {
    fprintf(stderr, "[smp-live] stopped: %s\n", why);
    s->failed = 1;
    if (s->fd >= 0) close(s->fd);
    if (s->listener >= 0) close(s->listener);
    s->fd = s->listener = -1;
    while (s->head) pop(s);
    discard_prime(s);
    return 0;
}

/* Neither audio nor video can block on SDL, player load or a full socket.
 * Retain partial records verbatim. A broken GOP must never be passed on. */
static int pump(smp_live *s) {
    if (s->failed) return 0;
    if (s->fd < 0) {
        if (mono_us() - s->start_us > 15000000) return fail(s, "launch timeout");
        int fd = accept4(s->listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EAGAIN || errno == EINTR) return 1;
            return fail(s, "accept");
        }
        if (!expected_player(fd, s->sha)) {
            close(fd);
            fprintf(stderr, "[smp-live] rejected unexpected player\n");
            return 1;
        }
        s->fd = fd;
        close(s->listener);
        s->listener = -1;
    }
    char ack[16];
    ssize_t n = recv(s->fd, ack, sizeof(ack), MSG_DONTWAIT);
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) return fail(s, "disconnected");
    for (ssize_t i = 0; i < n; ++i) {
        if (ack[i] && strchr("DLPT", ack[i])) {
            fprintf(stderr, "[smp-live] event=%c after first picture=%llu ms video_us=%llu\n",
                    ack[i], (unsigned long long)(s->first_us ? (mono_us()-s->first_us)/1000 : 0),
                    (unsigned long long)(s->video_ns / 1000));
            continue;
        }
        if (ack[i] != 'R' || !s->loading) return fail(s, "unexpected status");
        s->ready = --s->loading == 0;
        if (s->ready) release_prime(s);
        if (s->ready)
            fprintf(stderr, "[smp-live] load returned %llu ms after format\n",
                    (unsigned long long)((mono_us() - s->format_us) / 1000));
    }
    while (s->head) {
        struct pending *p = s->head;
        n = send(s->fd, p->bytes + p->offset, p->size - p->offset, MSG_NOSIGNAL);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) break;
        if (n <= 0) return fail(s, "send");
        p->offset += n;
        if (p->offset == p->size) pop(s);
    }
    return 1;
}

static int enqueue(smp_live *s, uint32_t kind, uint64_t pts_ns,
                   const void *prefix, size_t extra, const void *data, size_t len) {
    smp_record h = {kind, (uint32_t)(extra + len), pts_ns};
    size_t size = sizeof(h) + extra + len;
    if (s->queued + size > 8 * 1024 * 1024 || s->records >= 600)
        return fail(s, "queue limit");
    struct pending *p = malloc(sizeof(*p) + size);
    if (!p) return fail(s, "allocation");
    p->next = NULL;
    p->size = size;
    p->offset = 0;
    memcpy(p->bytes, &h, sizeof(h));
    if (extra) memcpy(p->bytes + sizeof(h), prefix, extra);
    memcpy(p->bytes + sizeof(h) + extra, data, len);
    if (kind == SMP_PICTURE && !s->ready) {
        if (s->prime_tail) s->prime_tail->next = p;
        else s->prime = p;
        s->prime_tail = p;
    } else {
        if (s->tail) s->tail->next = p;
        else s->head = p;
        s->tail = p;
    }
    s->queued += size;
    ++s->records;
    return pump(s);
}

int smp_live_config(smp_live *s, smp_format f, const void *data, size_t len) {
    if (!pump(s)) return 0;
    if (!smp_valid_format(&f) || !len || len > 128 * 1024) return fail(s, "format");
    if (s->config_len == len && !memcmp(&f, &s->format, sizeof(f)) &&
        !memcmp(s->config, data, len)) return 1;
    free(s->config);
    s->config = malloc(len);
    if (!s->config) return fail(s, "configuration");
    memcpy(s->config, data, len);
    s->config_len = len;
    s->format = f;
    s->format_us = mono_us();
    discard_prime(s);
    ++s->loading;
    s->pictures = s->audio = s->ready = 0;
    s->first_us = 0;
    s->skipped_pictures = s->skipped_audio = 0;
    s->samples = s->video_ns = s->audio_ns = s->last_pts = 0;
    return enqueue(s, SMP_FORMAT, 0, NULL, 0, &f, sizeof(f));
}

int smp_live_video(smp_live *s, int hevc, int key, uint64_t pts,
                   const void *data, size_t len) {
    if (!pump(s)) return 0;
    if (!s->config || s->format.hevc != (unsigned)hevc || (!s->pictures && !key)) return 1;
    size_t extra = key ? s->config_len : 0;
    if (!s->first_us) s->first_us = mono_us();
    if (!len || len > SMP_MAX_PICTURE - extra) return fail(s, "picture size");
    /* Do not replay the full window-launch delay. Decode just the most recent
     * group starting at a keyframe in order, with compressed preroll PTS.
     * A sender showing a still screen may send only a single initial IDR. */
    if (!s->pictures || (!s->ready && key)) {
        discard_prime(s);
        s->video_ns = 0;
    } else if (!s->ready) {
        s->video_ns += 1000;
    } else if (s->pictures) {
        uint64_t delta = pts - s->last_pts;
        uint64_t next = s->video_ns + (s->last_pts && delta && delta < 10000000 ?
                        delta * 1000 : 1000000000 / s->format.fps);
        /* After a long static picture the next source delta may include
         * seconds before Load returned. Rejoin the running sample clock. */
        if (s->audio && (next > s->audio_ns + 150000000 || next + 150000000 < s->audio_ns))
            next = s->audio_ns > s->video_ns ? s->audio_ns : s->video_ns + 1000;
        s->video_ns = next;
    }
    s->last_pts = pts;
    ++s->pictures;
    return enqueue(s, SMP_PICTURE, s->video_ns, s->config, extra, data, len);
}

int smp_live_audio(smp_live *s, const void *data, size_t len) {
    if (!pump(s)) return 0;
    if (!s->pictures) return 1;
    if (!len || len > SMP_MAX_ADTS) return fail(s, "ADTS size");
    if (!s->ready) {
        ++s->skipped_audio;
        return 1;
    }
    /* Integer sample positions avoid a per-packet rounding drift. */
    s->audio_ns = s->samples / SMP_RATE * 1000000000 +
                  s->samples % SMP_RATE * 1000000000 / SMP_RATE;
    s->samples += 1024;
    ++s->audio;
    return enqueue(s, SMP_ADTS, s->audio_ns, NULL, 0, data, len);
}

void smp_live_close(smp_live *s) {
    if (!s) return;
    pump(s);
    fprintf(stderr, "[smp-live] skipped_pictures=%u skipped_audio=%u\n",
            s->skipped_pictures, s->skipped_audio);
    fprintf(stderr, "[smp-live] ready=%d failed=%d pictures=%u audio=%u queued=%u video_us=%llu audio_us=%llu\n",
            s->ready, s->failed, s->pictures, s->audio, (unsigned)s->records,
            (unsigned long long)(s->video_ns / 1000), (unsigned long long)(s->audio_ns / 1000));
    if (s->fd >= 0) close(s->fd);
    if (s->listener >= 0) close(s->listener);
    while (s->head) pop(s);
    discard_prime(s);
    free(s->config);
    free(s);
}
