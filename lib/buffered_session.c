#include "buffered_session.h"
#include "live_format.h"
#include "netaddr.h"
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum { QUEUE_BYTES = 2 * 1024 * 1024, QUEUE_FRAMES = 2048 };

struct buffered_session {
    buffered_audio_t *audio;
    pthread_mutex_t lock;
    buffered_control_t control;
    music_view_t view;
    float volume_db;
    uint64_t format, id;
    unsigned spf;
    int listener, client, addrlen;
    uint8_t peer[16], chunk[8192];
    size_t start, end;
    enum buffered_io terminal;
    int worker_finished;
};

void buffered_session_bind_remote(buffered_session_t *s, music_remote_t *remote) {
    s->view.remote = remote;
}

static int prepare(int fd) {
    int flags = fcntl(fd, F_GETFL);
    return flags >= 0 && !fcntl(fd, F_SETFL, flags | O_NONBLOCK) &&
           !fcntl(fd, F_SETFD, FD_CLOEXEC);
}

static int number(plist_t dict, const char *name, uint64_t *value) {
    plist_t n = plist_dict_get_item(dict, name);
    if (!n || !PLIST_IS_UINT(n)) return 0;
    plist_get_uint_val(n, value);
    return 1;
}

buffered_session_t *buffered_session_open(plist_t stream, const uint8_t *local,
    const uint8_t *peer, int address_size, plist_t *response) {
    if (!response) return NULL;
    *response = NULL;
    uint64_t type = 0, format = 0, id = 0, size = 0, spf = 0;
    if (!stream || !PLIST_IS_DICT(stream) || !local || !peer ||
        (address_size != 4 && address_size != 16) ||
        !number(stream, "type", &type) || type != 103 ||
        !number(stream, "audioFormat", &format) || !format || (format & (format-1)) ||
        (plist_dict_get_item(stream, "spf") &&
         (!number(stream, "spf", &spf) || !spf || spf > 4096)) ||
        (plist_dict_get_item(stream, "streamConnectionID") &&
         !number(stream, "streamConnectionID", &id))) return NULL;
    plist_t shk = plist_dict_get_item(stream, "shk");
    if (!shk || !PLIST_IS_DATA(shk)) return NULL;
    const char *key = plist_get_data_ptr(shk, &size);
    if (!key || size != 32) return NULL;

    static const uint8_t any[16];
    struct sockaddr_storage addr;
    if (!memcmp(local, any, address_size)) return NULL;
    socklen_t len = netaddr_sockaddr(&addr, local, address_size, 0);
    int family = addr.ss_family;

    buffered_session_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    if (pthread_mutex_init(&s->lock, NULL)) {
        free(s);
        return NULL;
    }
    s->client = -1;
    s->listener = socket(family, SOCK_STREAM, 0);
    s->format = format;
    const live_format_t *known = live_format_of_mask(format);
    s->view.rate = known && known->rate >= 44100 ? known->rate : 0;
    s->spf = (unsigned)spf;
    s->id = id;
    s->addrlen = address_size;
    memcpy(s->peer, peer, address_size);
    s->audio = buffered_audio_new((const uint8_t *)key, QUEUE_BYTES, QUEUE_FRAMES);
    if (!s->audio || s->listener < 0 || !prepare(s->listener) ||
        bind(s->listener, (struct sockaddr *)&addr, len) || listen(s->listener, 2) ||
        getsockname(s->listener, (struct sockaddr *)&addr, &len)) {
        buffered_session_close(s);
        return NULL;
    }
    unsigned port = ntohs(family == AF_INET ? ((struct sockaddr_in *)&addr)->sin_port :
                                                 ((struct sockaddr_in6 *)&addr)->sin6_port);
    *response = plist_new_dict();
    if (!*response) {
        buffered_session_close(s);
        return NULL;
    }
    plist_dict_set_item(*response, "type", plist_new_uint(103));
    plist_dict_set_item(*response, "dataPort", plist_new_uint(port));
    plist_dict_set_item(*response, "audioBufferSize", plist_new_uint(QUEUE_BYTES));
    return s;
}

unsigned buffered_session_spf(const buffered_session_t *s) { return s->spf; }
uint64_t buffered_session_format(const buffered_session_t *s) { return s->format; }
uint64_t buffered_session_id(const buffered_session_t *s) { return s->id; }

enum buffered_control_result buffered_session_command(buffered_session_t *s,
    const char *method, const void *data, size_t size) {
    if (size > 65536) return BUFFERED_CONTROL_INVALID;
    pthread_mutex_lock(&s->lock);
    enum buffered_control_result result = buffered_control_apply(&s->control, method, data, size);
    if (result == BUFFERED_CONTROL_OK && !strcmp(method, "FLUSHBUFFERED"))
        audio_track_progress(&s->view.track, 0, NULL);
    pthread_mutex_unlock(&s->lock);
    return result;
}

int buffered_session_metadata(buffered_session_t *s, const void *data, size_t size) {
    audio_metadata_t next;
    if (!audio_metadata_parse(data,size,&next) || !next.fields) return 0;
    pthread_mutex_lock(&s->lock);
    music_view_metadata(&s->view,&next);
    pthread_mutex_unlock(&s->lock);
    return 1;
}

void buffered_session_coverart(buffered_session_t *s, const void *data, size_t size) {
    pthread_mutex_lock(&s->lock);
    music_view_art(&s->view,data,size);
    pthread_mutex_unlock(&s->lock);
}

void buffered_session_set_volume(buffered_session_t *s, float db) {
    if (!(db == -144.0f || (db >= -30.0f && db <= 0.0f))) return;
    pthread_mutex_lock(&s->lock);
    s->volume_db = db;
    pthread_mutex_unlock(&s->lock);
}

float buffered_session_volume(buffered_session_t *s) {
    pthread_mutex_lock(&s->lock);
    float db = s->volume_db;
    pthread_mutex_unlock(&s->lock);
    return db;
}

void buffered_session_written(buffered_session_t *s, size_t frames) {
    pthread_mutex_lock(&s->lock);
    s->view.written += frames;
    pthread_mutex_unlock(&s->lock);
}

int buffered_session_view(buffered_session_t *s, audio_metadata_t *track, int32_t *position_ms,
                          music_art_t *art) {
    pthread_mutex_lock(&s->lock);
    music_view_snapshot(&s->view,track,position_ms,art);
    int playing = s->control.anchor.valid && s->control.anchor.rate;
    pthread_mutex_unlock(&s->lock);
    return playing;
}

int audio_progress_parse(const char *data, size_t size, uint32_t ticks[3]) {
    if (!data || !size || size > 65536) return 0;
    const char *p = data, *end = p + size;
    int found = 0;
    while (p < end) {
        const char *line = p;
        while (p < end && *p != '\n') ++p;
        const char *stop = p;
        if (p < end) ++p;
        if (stop > line && stop[-1] == '\r') --stop;
        if (stop-line < 9 || memcmp(line, "progress:", 9)) continue;
        if (found) return -1;
        line += 9;
        while (line < stop && (*line == ' ' || *line == '\t')) ++line;
        for (int i = 0; i < 3; ++i) {
            if (i && (line == stop || *line++ != '/')) return -1;
            if (line == stop || *line < '0' || *line > '9') return -1;
            uint32_t n = 0;
            while (line < stop && *line >= '0' && *line <= '9') {
                unsigned digit = *line++ - '0';
                if (n > (UINT32_MAX - digit) / 10) return -1;
                n = n * 10 + digit;
            }
            ticks[i] = n;
        }
        while (line < stop && (*line == ' ' || *line == '\t')) ++line;
        if (line != stop) return -1;
        found = 1;
    }
    return found;
}

void buffered_session_progress(buffered_session_t *s, const uint32_t ticks[3]) {
    unsigned rate = s->view.rate;
    uint32_t normalized[3];
    if (ticks && ticks[0]-ticks[1] < 3u*rate && ticks[2]-ticks[0] > 3u*rate) {
        /* Sender cursor just before the start of a song. */
        normalized[0] = normalized[1] = ticks[0];
        normalized[2] = ticks[2];
        ticks = normalized;
    }
    pthread_mutex_lock(&s->lock);
    audio_track_progress(&s->view.track, rate, ticks);
    if (s->view.track.length_ms) s->view.anchor = s->view.written;
    pthread_mutex_unlock(&s->lock);
}

int buffered_session_track(buffered_session_t *s, audio_metadata_t *track, int32_t *position_ms) {
    pthread_mutex_lock(&s->lock);
    audio_track_snapshot(&s->view.track, track, position_ms);
    int playing = s->control.anchor.valid && s->control.anchor.rate;
    pthread_mutex_unlock(&s->lock);
    return playing;
}

int buffered_session_peek(buffered_session_t *s, const buffered_frame_t **frame,
                           buffered_anchor_t *anchor, uint64_t *generation) {
    *frame = NULL;
    int result = 0;
    pthread_mutex_lock(&s->lock);
    *anchor = s->control.anchor;
    const buffered_frame_t *f;
    while ((f = buffered_audio_front(s->audio))) {
        int drop = buffered_control_drop(&s->control, f->sequence);
        if (drop < 0) { result = -1; break; }
        if (!drop) {
            if (anchor->valid && anchor->rate) {
                *frame = f;
                result = 1;
            }
            break;
        }
        buffered_audio_pop(s->audio);
    }
    if (generation) *generation = s->control.generation;
    pthread_mutex_unlock(&s->lock);
    return result;
}

int buffered_session_front(buffered_session_t *s, const buffered_frame_t **frame,
                           buffered_anchor_t *anchor) {
    return buffered_session_peek(s,frame,anchor,NULL);
}

void buffered_session_pop(buffered_session_t *s) { buffered_audio_pop(s->audio); }

void buffered_session_worker_finished(buffered_session_t *s) {
    pthread_mutex_lock(&s->lock);
    s->worker_finished = 1;
    pthread_mutex_unlock(&s->lock);
}

int buffered_session_can_replace(buffered_session_t *s) {
    pthread_mutex_lock(&s->lock);
    int finished = s->worker_finished;
    pthread_mutex_unlock(&s->lock);
    return finished;
}

int buffered_session_drained(buffered_session_t *s) {
    return s->terminal == BUFFERED_EOF && !buffered_audio_front(s->audio);
}

static enum buffered_io finish(buffered_session_t *s, enum buffered_io result) {
    if (s->listener >= 0) close(s->listener);
    if (s->client >= 0) close(s->client);
    s->listener = s->client = -1;
    s->terminal = result;
    return result;
}

static int retry(void) {
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}

enum buffered_io buffered_session_pump(buffered_session_t *s, int timeout_ms) {
    if (s->terminal) return s->terminal;
    if (s->start == s->end) {
        struct pollfd p = { s->client >= 0 ? s->client : s->listener, POLLIN, 0 };
        int rc = poll(&p, 1, timeout_ms < 0 ? 0 : timeout_ms > 100 ? 100 : timeout_ms);
        if (!rc || (rc < 0 && errno == EINTR)) return BUFFERED_WAIT;
        if (rc < 0 || (p.revents & POLLNVAL)) return finish(s, BUFFERED_IO_ERROR);
        if (s->client < 0) {
            struct sockaddr_storage addr = {0};
            socklen_t len = sizeof(addr);
            int fd = accept(s->listener, (struct sockaddr *)&addr, &len);
            if (fd < 0) return retry() ? BUFFERED_WAIT : finish(s, BUFFERED_IO_ERROR);
            int size = 0;
            const uint8_t *ip = netaddr_bytes((struct sockaddr *)&addr, &size);
            if (size != s->addrlen || memcmp(ip, s->peer, size) || !prepare(fd)) {
                close(fd);
                return BUFFERED_WAIT;
            }
            close(s->listener);
            s->listener = -1;
            s->client = fd;
            return BUFFERED_WAIT;
        }
        ssize_t n = recv(s->client, s->chunk, sizeof(s->chunk), 0);
        if (n < 0) return retry() ? BUFFERED_WAIT : finish(s, BUFFERED_IO_ERROR);
        if (!n) return finish(s, buffered_audio_complete(s->audio) ?
                              BUFFERED_EOF : BUFFERED_TRUNCATED);
        s->start = 0;
        s->end = (size_t)n;
    }
    size_t used;
    enum buffered_result r = buffered_audio_feed(s->audio, s->chunk+s->start,
                                                  s->end-s->start, &used);
    s->start += used;
    if (r == BUFFERED_FULL) return BUFFERED_DRAIN;
    if (r == BUFFERED_MEMORY) return finish(s, BUFFERED_IO_ERROR);
    if (r != BUFFERED_OK) return finish(s, BUFFERED_INVALID);
    return BUFFERED_RECEIVED;
}

void buffered_session_close(buffered_session_t *s) {
    if (!s) return;
    finish(s, BUFFERED_EOF);
    pthread_mutex_destroy(&s->lock);
    buffered_audio_free(s->audio);
    free(s->view.cover);
    free(s);
}
