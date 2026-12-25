#include "volume_watch.h"
#include "music_remote.h"
#include "tv_volume.h"
#include "webos_av.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct {
    music_remote_t *remote;
    pthread_t thread;
    int stop[2];
} watch_t;

static pid_t subscribe(int *out) {
    int fd[2];
    if (pipe(fd)) return -1;
    fcntl(fd[0], F_SETFD, FD_CLOEXEC);
    fcntl(fd[1], F_SETFD, FD_CLOEXEC);
    long limit = sysconf(_SC_OPEN_MAX);
    if (limit < 0) limit = 1024;
    pid_t parent = getpid(), child = fork();
    if (!child) {
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) || getppid() != parent ||
            dup2(fd[1], STDOUT_FILENO) < 0) _exit(1);
        int input = open("/dev/null", O_RDONLY);
        if (input < 0 || dup2(input, STDIN_FILENO) < 0) _exit(3);
        for (long i = 3; i < limit; ++i) close(i);
        execl("/usr/bin/luna-send", "luna-send", "-n", "1000000",
              "luna://com.webos.audio/getVolume", "{\"subscribe\":true}", (char *)NULL);
        _exit(2);
    }
    close(fd[1]);
    if (child < 0) { close(fd[0]); return -1; }
    *out = fd[0];
    return child;
}

static void *worker(void *ctx) {
    watch_t *w = ctx;
    int in, volume = 0, muted = 0, pending = 0;
    char buf[1024];
    size_t used = 0;
    pid_t child = subscribe(&in);
    if (child < 0) return NULL;
    struct pollfd fds[2] = {{w->stop[0], POLLIN, 0}, {in, POLLIN, 0}};
    for (;;) {
        int rc = poll(fds, 2, pending ? VOLUME_SETTLE_MS : -1);
        if (rc < 0 && errno == EINTR) continue;
        if (rc < 0 || fds[0].revents) break;
        if (!rc) {
            float db;
            int report = webos_volume_changed(volume, muted, &db);
            if (report >= 0) pending = 0;
            if (report > 0) {
                fprintf(stderr, "[volume] TV %d%s: telling the sender %.1f dB\n",
                        volume, muted ? " muted" : "", db);
                music_remote_volume(w->remote, db);
            }
            continue;
        }
        ssize_t n = read(in, buf + used, sizeof(buf) - 1 - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        used += n;
        buf[used] = 0;
        char *line = buf, *next;
        while ((next = strchr(line, '\n'))) {
            *next++ = 0;
            if (tv_volume_parse(line, &volume, &muted)) pending = 1;
            line = next;
        }
        used -= line - buf;
        memmove(buf, line, used);
        if (used == sizeof(buf) - 1) break;
    }
    close(in);
    kill(child, SIGTERM);
    while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
    return NULL;
}

void *volume_watch_start(struct music_remote *remote) {
    if (!remote || geteuid()) return NULL;
    watch_t *w = calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->remote = remote;
    if (pipe(w->stop)) { free(w); return NULL; }
    fcntl(w->stop[0], F_SETFD, FD_CLOEXEC);
    fcntl(w->stop[1], F_SETFD, FD_CLOEXEC);
    if (pthread_create(&w->thread, NULL, worker, w)) {
        close(w->stop[0]);
        close(w->stop[1]);
        free(w);
        return NULL;
    }
    return w;
}

void volume_watch_stop(void *ctx) {
    watch_t *w = ctx;
    if (!w) return;
    close(w->stop[1]);          /* wakes the worker with a hang-up */
    pthread_join(w->thread, NULL);
    close(w->stop[0]);
    free(w);
}
