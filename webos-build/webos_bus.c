/*
 * Luna bus calls for the webOS renderers.
 *
 * Rooted (the boot chain's rpiplay-start.sh), a call is a luna-send process,
 * as before: that only works as root in the TV's real root filesystem.
 *
 * Without root, in plain Developer Mode, rpiplay runs under the app's JS
 * service (com.rpiplay.airplay.service), which has bus access where a
 * dev-mode process does not. The service starts it with RPIPLAY_BUS_FD set to
 * a socket, and each call is one line on it:
 *
 *   rpiplay -> service   <id> <uri> <json payload>\n
 *   service -> rpiplay   <id> <json reply>\n
 *
 * Replies are matched by id; a call with no reply within its timeout fails as
 * a failed luna-send would.
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include "webos_av.h"

#define MAX_PENDING 8
#define REPLY_MAX 1024

static int bus_fd = -2;                 /* -2: not looked up yet, -1: rooted */
static pthread_mutex_t bus_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t bus_cond = PTHREAD_COND_INITIALIZER;
static unsigned int next_id = 1;

static struct {
    unsigned int id;                    /* 0: free slot */
    int done;
    char reply[REPLY_MAX];
} pending[MAX_PENDING];

static void deliver(const char *line) {
    char *end;
    unsigned long id = strtoul(line, &end, 10);
    if (end == line || *end != ' ') return;
    pthread_mutex_lock(&bus_lock);
    for (int i = 0; i < MAX_PENDING; i++) {
        if (pending[i].id == id && !pending[i].done) {
            snprintf(pending[i].reply, REPLY_MAX, "%s", end + 1);
            pending[i].done = 1;
            pthread_cond_broadcast(&bus_cond);
            break;
        }
    }
    pthread_mutex_unlock(&bus_lock);
}

static void *reader(void *arg) {
    (void)arg;
    char buf[4096];
    size_t fill = 0;
    for (;;) {
        ssize_t n = read(bus_fd, buf + fill, sizeof(buf) - 1 - fill);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            /* The service went away: nothing will answer again. */
            fprintf(stderr, "[webos-bus] service closed the bus socket, exiting\n");
            exit(1);
        }
        fill += n;
        buf[fill] = 0;
        char *start = buf, *nl;
        while ((nl = strchr(start, '\n')) != NULL) {
            *nl = 0;
            deliver(start);
            start = nl + 1;
        }
        fill = strlen(start);
        memmove(buf, start, fill);
        if (fill == sizeof(buf) - 1) fill = 0;  /* a line too long to be a reply */
    }
    return NULL;
}

int webos_bus_helper(void) {
    pthread_mutex_lock(&bus_lock);
    if (bus_fd == -2) {
        const char *fd = getenv("RPIPLAY_BUS_FD");
        bus_fd = fd && *fd ? atoi(fd) : -1;
        if (bus_fd >= 0) {
            pthread_t t;
            if (pthread_create(&t, NULL, reader, NULL) == 0) {
                pthread_detach(t);
                printf("[webos-bus] helper mode: bus calls go to the app's service on fd %d\n", bus_fd);
            } else {
                bus_fd = -1;
            }
        }
    }
    int helper = bus_fd >= 0;
    pthread_mutex_unlock(&bus_lock);
    return helper;
}

static int call_luna_send(const char *uri, const char *payload, char *out, int out_len, int timeout_ms) {
    char cmd[640];
    /* the notification service wants a known app as the sender ("Unknown
     * Source" otherwise); other calls go out as before */
    const char *as = strstr(uri, "com.webos.notification/") ? "-a com.rpiplay.airplay " : "";
    snprintf(cmd, sizeof(cmd), "luna-send -n 1 -w %d %s%s '%s' 2>/dev/null", timeout_ms, as, uri, payload);
    FILE *fp = popen(cmd, "r");
    if (!fp) return 0;
    char line[REPLY_MAX];
    int ok = fgets(line, sizeof(line), fp) != NULL;
    pclose(fp);
    if (ok && out && out_len > 0) snprintf(out, out_len, "%s", line);
    return ok;
}

static int call_service(const char *uri, const char *payload, char *out, int out_len, int timeout_ms) {
    char line[768];
    int slot = -1;
    unsigned int id;

    pthread_mutex_lock(&bus_lock);
    for (int i = 0; i < MAX_PENDING; i++) {
        if (!pending[i].id) { slot = i; break; }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&bus_lock);
        return 0;
    }
    id = next_id++;
    if (!next_id) next_id = 1;
    pending[slot].id = id;
    pending[slot].done = 0;
    int len = snprintf(line, sizeof(line), "%u %s %s\n", id, uri, payload);
    int sent = len > 0 && len < (int)sizeof(line) && write(bus_fd, line, len) == len;

    struct timeval now;
    struct timespec until;
    gettimeofday(&now, NULL);
    until.tv_sec = now.tv_sec + timeout_ms / 1000;
    until.tv_nsec = now.tv_usec * 1000L + (timeout_ms % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
    while (sent && !pending[slot].done) {
        if (pthread_cond_timedwait(&bus_cond, &bus_lock, &until) == ETIMEDOUT) break;
    }
    int ok = sent && pending[slot].done;
    if (ok && out && out_len > 0) snprintf(out, out_len, "%s", pending[slot].reply);
    pending[slot].id = 0;
    pthread_mutex_unlock(&bus_lock);
    return ok;
}

int webos_bus_call(const char *uri, const char *payload, char *out, int out_len, int timeout_ms) {
    if (webos_bus_helper()) return call_service(uri, payload, out, out_len, timeout_ms);
    return call_luna_send(uri, payload, out, out_len, timeout_ms);
}
