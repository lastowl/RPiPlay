#ifndef RPIPLAY_AUDIO_BACKEND_H
#define RPIPLAY_AUDIO_BACKEND_H

#include <stdlib.h>
#include <string.h>
#ifndef TEST_WORKER
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

/* Read once per session. Only the supervisor or service supplies the path.
 * Never follow a symlink or wait for a writer. Return static strings only. */
static inline const char *webos_audio_backend(void) {
    const char *choice = getenv("RPIPLAY_AUDIO_BACKEND");
#ifndef TEST_WORKER
    const char *path = getenv("RPIPLAY_AUDIO_BACKEND_FILE");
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
            if (n == 6 && !memcmp(buf, "omx24\n", 6)) return "omx24";
            if (n == 4 && !memcmp(buf, "omx\n", 4)) return "omx";
            if (n == 6 && !memcmp(buf, "pulse\n", 6)) return "pulse";
            if (n == 5 && !memcmp(buf, "auto\n", 5)) return "auto";
            return "auto";
        }
        return "auto";
    }
#endif
    if (choice && !strcmp(choice, "omx24")) return "omx24";
    if (choice && !strcmp(choice, "omx")) return "omx";
    if (choice && !strcmp(choice, "pulse")) return "pulse";
    return "auto";
}

/* Keep narrow input at 16 bits even when the user requests full precision. */
static inline unsigned webos_backend_bits(const char *choice, int wide) {
    if (!strcmp(choice, "omx24")) return wide ? 24 : 16;
    return !strcmp(choice, "omx") ? 16 : 0;
}

/* Auto uses OpenMAX for music on a rooted TV whose profile prefers it
 * (audio_profile.h). Everywhere else Auto means PulseAudio. The choice also
 * allows one switch to the other output in a session. */
static inline int webos_auto_recovery(const char *choice, int prefer_omx, int rooted) {
    return prefer_omx && rooted && !strcmp(choice, "auto");
}
#endif
