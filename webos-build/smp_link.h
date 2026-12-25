/* Private same-TV stream between the receiver and the native SDL window.
 * Both ends use the ARM host byte order. No network listener or media file. */
#ifndef RPIPLAY_SMP_LINK_H
#define RPIPLAY_SMP_LINK_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>

enum { SMP_FORMAT = 1, SMP_PICTURE, SMP_ADTS, SMP_LINK_VERSION = 1,
       SMP_MAX_PICTURE = 4 * 1024 * 1024, SMP_MAX_ADTS = 8191, SMP_RATE = 44100 };
typedef struct { uint32_t kind, length; uint64_t pts_ns; } smp_record;
typedef struct { uint32_t version, hevc, width, height, fps, rate; } smp_format;

static inline int smp_valid_format(const smp_format *f) {
    return f->version == SMP_LINK_VERSION && f->hevc <= 1 &&
           f->width && f->height && f->width <= 4096 && f->height <= 4096 &&
           f->width * f->height <= 4096 * 2160 &&
           (f->fps == 30 || f->fps == 60) && f->rate == SMP_RATE;
}

static inline socklen_t smp_address(struct sockaddr_un *addr, const char *app) {
    static const char prefix[] = "com.rpiplay.init";
    const size_t n = sizeof(prefix) - 1;
    if (!app || strncmp(app, prefix, n) || strlen(app + n) != 8 ||
        strspn(app + n, "0123456789abcdef") != 8) return 0;
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    memcpy(addr->sun_path + 1, app, n + 8); /* Linux abstract namespace */
    return offsetof(struct sockaddr_un, sun_path) + 1 + n + 8;
}
#endif
