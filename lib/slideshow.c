#include "slideshow.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <plist/plist.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

enum { LINKS = 8, MAX_REPLY = 9 * 1024 * 1024, LINK_WAIT_MS = 10000, REPLY_MS = 15000, EVENT_MS = 2000 };

typedef struct {
    int fd;                     /* -1: free */
    int busy, dead;             /* the worker is using it; close it afterwards */
    enum slideshow_link kind;
    video_owner_t owner;
} link_t;

struct slideshow_s {
    logger_t *logger;
    slideshow_show_t show;
    void *cls;
    pthread_mutex_t lock;       /* fields below */
    pthread_mutex_t control;    /* serialises start, stop and join */
    pthread_t thread;
    int started, stop;          /* a thread to join; asked to end */
    video_owner_t owner;
    double seconds;
    link_t links[LINKS];
};

static long long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static int same_owner(const video_owner_t *a, const video_owner_t *b) {
    return a->length == b->length && !memcmp(a->peer, b->peer, a->length) &&
           !strcmp(a->session, b->session);
}

static int stopping(slideshow_t *s) {
    pthread_mutex_lock(&s->lock);
    int stop = s->stop;
    pthread_mutex_unlock(&s->lock);
    return stop;
}

/* Caller holds the lock. */
static void drop(link_t *l) {
    if (l->busy) l->dead = 1;
    else {
        close(l->fd);
        l->fd = -1;
    }
}

static link_t *take(slideshow_t *s, enum slideshow_link kind) {
    link_t *found = NULL;
    pthread_mutex_lock(&s->lock);
    for (int i = 0; i < LINKS && !found; i++) {
        link_t *l = &s->links[i];
        if (l->fd >= 0 && !l->dead && l->kind == kind && same_owner(&l->owner, &s->owner)) found = l;
    }
    if (found) found->busy = 1;
    pthread_mutex_unlock(&s->lock);
    return found;
}

static void give_back(slideshow_t *s, link_t *l, int failed) {
    pthread_mutex_lock(&s->lock);
    l->busy = 0;
    if (failed || l->dead) drop(l);
    pthread_mutex_unlock(&s->lock);
}

/* Wait in short steps so that stopping never waits for the sender. */
static int ready(slideshow_t *s, int fd, short events, long long deadline) {
    while (!stopping(s) && now_ms() < deadline) {
        struct pollfd p = {.fd = fd, .events = events};
        int n = poll(&p, 1, 50);
        if (n > 0) return 1;
        if (n < 0 && errno != EINTR) return 0;
    }
    return 0;
}

static int send_all(slideshow_t *s, int fd, const char *data, size_t size, long long deadline) {
    while (size) {
        if (!ready(s, fd, POLLOUT, deadline)) return -1;
        ssize_t n = send(fd, data, size, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (n <= 0) return -1;
        data += n;
        size -= n;
    }
    return 0;
}

static long content_length(const char *head) {
    static const char name[] = "Content-Length:";
    for (const char *line = strstr(head, "\r\n"); line; line = strstr(line, "\r\n")) {
        line += 2;
        if (strncasecmp(line, name, sizeof(name) - 1)) continue;
        char *end;
        long n = strtol(line + sizeof(name) - 1, &end, 10);
        return *end == '\r' && n >= 0 && n <= MAX_REPLY ? n : -1;
    }
    return 0;
}

/* One request and its complete reply. Returns the HTTP status, or -1. The
 * reply body is NUL-terminated and owned by the caller. */
static int exchange(slideshow_t *s, int fd, const char *request, size_t size,
                    int timeout, char **body, int *length) {
    long long deadline = now_ms() + timeout;
    char head[4096];
    size_t have = 0;
    *body = NULL;
    *length = 0;
    if (send_all(s, fd, request, size, deadline)) return -1;
    char *end = NULL;
    while (!end) {
        if (have == sizeof(head) - 1 || !ready(s, fd, POLLIN, deadline)) return -1;
        ssize_t n = recv(fd, head + have, sizeof(head) - 1 - have, 0);
        if (n <= 0) return -1;
        have += n;
        head[have] = 0;
        end = strstr(head, "\r\n\r\n");
    }
    int status;
    if (sscanf(head, "HTTP/1.%*1[01] %3d", &status) != 1) return -1;
    size_t at = end + 4 - head, extra = have - at;
    end[2] = 0;
    long want = content_length(head);
    if (want < 0 || extra > (size_t)want) return -1;
    char *data = malloc(want + 1);
    if (!data) return -1;
    memcpy(data, head + at, extra);
    while (extra < (size_t)want) {
        ssize_t n = ready(s, fd, POLLIN, deadline) ? recv(fd, data + extra, want - extra, 0) : 0;
        if (n <= 0) {
            free(data);
            return -1;
        }
        extra += n;
    }
    data[want] = 0;
    *body = data;
    *length = (int)want;
    return status;
}

/* A POST /event request, owned by the caller. */
static char *event_request(const char *session, const char *category, const char *state,
                           const char *reason, uint64_t last, int *length) {
    plist_t root = plist_new_dict();
    plist_dict_set_item(root, "category", plist_new_string(category));
    if (last) plist_dict_set_item(root, "lastAssetID", plist_new_uint(last));
    if (reason) plist_dict_set_item(root, "reason", plist_new_string(reason));
    plist_dict_set_item(root, "sessionID", plist_new_uint(1));
    plist_dict_set_item(root, "state", plist_new_string(state));
    char *xml = NULL;
    uint32_t size = 0;
    plist_to_xml(root, &xml, &size);
    plist_free(root);
    char *request = xml ? malloc(size + 512) : NULL;
    if (request) {
        int n = snprintf(request, 512, "POST /event HTTP/1.1\r\nContent-Type: text/x-apple-plist+xml\r\n"
                         "Content-Length: %u\r\nX-Apple-Session-ID: %s\r\n\r\n", size, session);
        memcpy(request + n, xml, size);
        *length = n + size;
    }
    if (xml) plist_mem_free(xml);
    return request;
}

static void report(slideshow_t *s, const char *state, uint64_t last) {
    if (stopping(s)) return;            /* the sender ended it and knows */
    link_t *l = take(s, SLIDESHOW_EVENTS);
    if (!l) return;
    int size, got, status = -1;
    char *reply = NULL, *request = event_request(s->owner.session, "slideshow", state, NULL, last, &size);
    if (request) status = exchange(s, l->fd, request, size, EVENT_MS, &reply, &got);
    free(reply);
    free(request);
    give_back(s, l, status < 0);
}

/* The JPEG for asset n, or NULL at the end of the show. */
static char *fetch(slideshow_t *s, unsigned n, int *size, uint64_t *id) {
    long long deadline = now_ms() + LINK_WAIT_MS;
    char request[384], *body = NULL, *jpeg = NULL;
    int length = 0, status = -1;
    int bytes = snprintf(request, sizeof(request), "GET /slideshows/1/assets/%u HTTP/1.1\r\n"
                         "Content-Length: 0\r\nAccept: application/x-apple-binary-plist\r\n"
                         "X-Apple-Session-ID: %s\r\n\r\n", n, s->owner.session);
    /* Several connections are offered. Another one may outlive a failure. */
    while (status < 0 && !stopping(s) && now_ms() < deadline) {
        link_t *l = take(s, SLIDESHOW_ASSETS);
        if (!l) {
            usleep(50000);
            continue;
        }
        status = exchange(s, l->fd, request, bytes, REPLY_MS, &body, &length);
        give_back(s, l, status < 0);
    }
    if (status == 200 && length > 8 && !memcmp(body, "bplist00", 8)) {
        plist_t root = NULL;
        plist_from_bin(body, length, &root);
        plist_t data = root ? plist_dict_get_item(root, "data") : NULL;
        plist_t info = root ? plist_dict_get_item(root, "info") : NULL;
        plist_t number = info && PLIST_IS_DICT(info) ? plist_dict_get_item(info, "id") : NULL;
        *id = n;
        if (number && PLIST_IS_UINT(number)) plist_get_uint_val(number, id);
        if (data && PLIST_IS_DATA(data)) {
            uint64_t got = 0;
            const char *p = plist_get_data_ptr(data, &got);
            if (p && got && (jpeg = malloc(got))) {
                memcpy(jpeg, p, got);
                *size = (int)got;
            }
        }
        if (root) plist_free(root);
    }
    if (!jpeg && !stopping(s))
        logger_log(s->logger, LOGGER_INFO, "[slideshow] no picture %u (status %d)", n, status);
    free(body);
    return jpeg;
}

static void *run(void *arg) {
    slideshow_t *s = arg;
    uint64_t id = 0, last = 0;
    long long next = 0;
    unsigned n = 0;
    report(s, "loading", 0);
    while (!stopping(s)) {
        int size = 0;
        char *jpeg = fetch(s, n + 1, &size, &id);
        if (!jpeg) break;
        while (now_ms() < next && !stopping(s)) usleep(20000);
        int shown = !stopping(s) && s->show(s->cls, &s->owner, n == 0, jpeg, size);
        free(jpeg);
        if (!shown) break;
        n++;
        last = id;
        pthread_mutex_lock(&s->lock);
        next = now_ms() + (long long)(s->seconds * 1000);
        pthread_mutex_unlock(&s->lock);
        report(s, "playing", last);
    }
    logger_log(s->logger, LOGGER_INFO, "[slideshow] ended after %u pictures", n);
    report(s, "stopped", last);
    return NULL;
}

slideshow_t *slideshow_init(logger_t *logger, slideshow_show_t show, void *cls) {
    slideshow_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->logger = logger;
    s->show = show;
    s->cls = cls;
    pthread_mutex_init(&s->lock, NULL);
    pthread_mutex_init(&s->control, NULL);
    for (int i = 0; i < LINKS; i++) s->links[i].fd = -1;
    return s;
}

void slideshow_link(slideshow_t *s, const video_owner_t *owner, enum slideshow_link kind, int fd) {
    if (fd < 0) return;
    if (!s) {
        close(fd);
        return;
    }
    link_t *use = NULL;
    pthread_mutex_lock(&s->lock);
    for (int i = 0; i < LINKS; i++) {
        link_t *l = &s->links[i];
        char c;
        /* Forget connections their sender has closed. */
        if (l->fd >= 0 && !l->busy && recv(l->fd, &c, 1, MSG_PEEK | MSG_DONTWAIT) == 0) drop(l);
        if (l->fd < 0) use = l;
    }
    if (use) {
        use->fd = fd;
        use->busy = use->dead = 0;
        use->kind = kind;
        use->owner = *owner;
    }
    pthread_mutex_unlock(&s->lock);
    if (!use) {
        logger_log(s->logger, LOGGER_WARNING, "[slideshow] too many reverse connections");
        close(fd);
    }
}

/* Caller holds control. */
static void finish(slideshow_t *s) {
    if (!s->started) return;
    pthread_mutex_lock(&s->lock);
    s->stop = 1;
    pthread_mutex_unlock(&s->lock);
    pthread_join(s->thread, NULL);
    s->started = 0;
}

int slideshow_play(slideshow_t *s, const video_owner_t *owner, double seconds) {
    if (!s) return -1;
    pthread_mutex_lock(&s->control);
    finish(s);                          /* a repeated start begins again */
    s->stop = 0;
    s->owner = *owner;
    s->seconds = seconds;
    s->started = !pthread_create(&s->thread, NULL, run, s);
    int result = s->started ? 0 : -1;
    pthread_mutex_unlock(&s->control);
    return result;
}

void slideshow_stop(slideshow_t *s, const video_owner_t *owner) {
    if (!s) return;
    pthread_mutex_lock(&s->control);
    if (s->started && (!owner || same_owner(&s->owner, owner))) finish(s);
    pthread_mutex_unlock(&s->control);
}

int slideshow_video_event(slideshow_t *s, const video_owner_t *owner, const char *state, const char *reason) {
    int size = 0, sent = 0;
    char *request = s ? event_request(owner->session, "video", state, reason, 0, &size) : NULL;
    if (!request) return 0;
    pthread_mutex_lock(&s->lock);
    for (int i = 0; i < LINKS && !sent; i++) {
        link_t *l = &s->links[i];
        char old[512];
        ssize_t n;
        if (l->fd < 0 || l->dead || l->busy || l->kind != SLIDESHOW_EVENTS || !same_owner(&l->owner, owner)) continue;
        /* Replies to earlier events say nothing we need. */
        while ((n = recv(l->fd, old, sizeof(old), MSG_DONTWAIT)) > 0) {}
        sent = n < 0 && send(l->fd, request, size, MSG_NOSIGNAL | MSG_DONTWAIT) == size;
        if (!sent) drop(l);             /* closed, or stuck with a partial request */
    }
    pthread_mutex_unlock(&s->lock);
    free(request);
    return sent;
}

void slideshow_evict(slideshow_t *s, const video_owner_t *owner, const char *category) {
    if (!s) return;
    slideshow_stop(s, owner);           /* its worker no longer uses the links */
    int size = 0;
    char *request = event_request(owner->session, category, "stopped", NULL, 0, &size);
    pthread_mutex_lock(&s->lock);
    for (int i = 0; i < LINKS; i++) {
        link_t *l = &s->links[i];
        if (l->fd < 0 || l->dead || !same_owner(&l->owner, owner)) continue;
        if (request && l->kind == SLIDESHOW_EVENTS && !l->busy)
            send(l->fd, request, size, MSG_NOSIGNAL | MSG_DONTWAIT);
        drop(l);
    }
    pthread_mutex_unlock(&s->lock);
    free(request);
}

void slideshow_destroy(slideshow_t *s) {
    if (!s) return;
    slideshow_stop(s, NULL);
    for (int i = 0; i < LINKS; i++)
        if (s->links[i].fd >= 0) close(s->links[i].fd);
    pthread_mutex_destroy(&s->lock);
    pthread_mutex_destroy(&s->control);
    free(s);
}
