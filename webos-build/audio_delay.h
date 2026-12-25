#ifndef RPIPLAY_AUDIO_DELAY_H
#define RPIPLAY_AUDIO_DELAY_H

#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* The audio output delay is the sink's own latency plus this trim: how much
 * later sound leaves the speakers than the sink reports. Only a microphone
 * can tell. OpenMAX already includes the delay measured on a 49UF850V, so this
 * is for a soundbar or another TV. Zero by default. Whole milliseconds. */
enum { AUDIO_DELAY_LIMIT_MS = 500 };

static inline int audio_delay_parse(const char *text, size_t length) {
    int ms = 0;
    if (length && text[length-1] == '\n') length--;
    if (!length || length > 3) return -1;
    for (size_t i = 0; i < length; i++) {
        if (text[i] < '0' || text[i] > '9') return -1;
        ms = ms*10 + text[i] - '0';
    }
    return ms <= AUDIO_DELAY_LIMIT_MS ? ms : -1;
}

/* Read once per session, under the same rules as the audio output choice:
 * the file wins, and a missing, unsafe or malformed one means zero. */
static inline uint64_t audio_delay_trim_ns(void) {
    const char *path = getenv("RPIPLAY_AUDIO_DELAY_FILE"), *text = getenv("RPIPLAY_AUDIO_DELAY");
    int ms = -1;
    if (path && *path) {
        int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            struct stat st;
            char buf[8];
            ssize_t n = -1;
            if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
                !(st.st_mode & 022) && st.st_size > 0 && st.st_size < (off_t)sizeof(buf))
                n = read(fd, buf, sizeof(buf));
            close(fd);
            if (n > 0) ms = audio_delay_parse(buf, (size_t)n);
        }
    } else if (text) ms = audio_delay_parse(text, strlen(text));
    return ms > 0 ? (uint64_t)ms * 1000000 : 0;
}
#endif
