#include "music_status.h"
#include <stdio.h>
#include <string.h>

void music_status_begin(music_status_t *s, void *owner, const unsigned char random[16]) {
    memset(s, 0, sizeof(*s));
    s->owner = owner;
    s->position_ms = -1;
    for (int i = 0; i < 16; i++)
        snprintf(s->token + 2*i, 3, "%02x", random[i]);
}

void music_status_update(music_status_t *s, void *owner, const audio_metadata_t *track,
                         int playing, int32_t position_ms) {
    if (!owner || owner != s->owner) return;
    if (track) s->track = *track;
    s->playing = !!playing;
    s->position_ms = position_ms;
}

int music_status_end(music_status_t *s, void *owner) {
    if (!owner || owner != s->owner) return 0;
    memset(s, 0, sizeof(*s));
    return 1;
}

/* audio_metadata_parse validates UTF-8. Escape the additional bytes that
 * JSON strings reserve, including embedded tabs and line breaks. */
static char *quoted(char *out, const char *key, const char *value) {
    static const char hex[] = "0123456789abcdef";
    out += sprintf(out, ",\"%s\":\"", key);
    for (size_t i = 0; i < AUDIO_METADATA_TEXT_SIZE && value[i]; i++) {
        unsigned char c = (unsigned char)value[i];
        if (c < 32) {
            memcpy(out, "\\u00", 4);
            out += 4;
            *out++ = hex[c >> 4];
            *out++ = hex[c & 15];
        } else {
            if (c == '"' || c == '\\') *out++ = '\\';
            *out++ = (char)c;
        }
    }
    *out++ = '"';
    return out;
}

/* Only let the local player request a positive, canonical revision. */
uint32_t music_art_request(const music_status_t *s, int loopback, const char *request) {
    const char *prefix = "GET /music/";
    if (!loopback || !s->owner || strncmp(request,prefix,strlen(prefix))) return 0;
    const char *p = request + strlen(prefix);
    if (strncmp(p,s->token,32) || strncmp(p+32,"/art/",5)) return 0;
    p += 37;
    if (*p < '1' || *p > '9') return 0;
    uint32_t n = 0;
    while (*p >= '0' && *p <= '9') {
        unsigned digit = *p++ - '0';
        if (n > (UINT32_MAX-digit)/10) return 0;
        n = n*10 + digit;
    }
    return (!strncmp(p," HTTP/1.1\r\n",11) || !strncmp(p," HTTP/1.0\r\n",11)) ? n : 0;
}

enum music_key music_key_request(const music_status_t *s, int loopback, const char *request) {
    static const char prefix[] = "POST /music/";
    static const struct { const char *path; enum music_key key; } actions[] = {
        {"/control/play", MUSIC_PLAY}, {"/control/pause", MUSIC_PAUSE},
        {"/control/toggle", MUSIC_TOGGLE}, {"/control/next", MUSIC_NEXT},
        {"/control/previous", MUSIC_PREVIOUS}, {"/control/forward", MUSIC_FORWARD},
        {"/control/forward-end", MUSIC_FORWARD_END}, {"/control/rewind", MUSIC_REWIND},
        {"/control/rewind-end", MUSIC_REWIND_END},
        {"/control/skip-forward", MUSIC_SKIP_FORWARD}, {"/control/skip-back", MUSIC_SKIP_BACK}
    };
    if (!loopback || !s->owner || strncmp(request,prefix,sizeof(prefix)-1)) return MUSIC_NONE;
    const char *path = request + sizeof(prefix)-1;
    if (strncmp(path,s->token,32)) return MUSIC_NONE;
    path += 32;
    for (size_t i = 0; i < sizeof(actions)/sizeof(actions[0]); i++) {
        size_t n = strlen(actions[i].path);
        if (!strncmp(path,actions[i].path,n) &&
            (!strncmp(path+n," HTTP/1.1\r\n",11) || !strncmp(path+n," HTTP/1.0\r\n",11)))
            return actions[i].key;
    }
    return MUSIC_NONE;
}

int music_status_reply(const music_status_t *s, int loopback, const char *request,
                       char body[MUSIC_JSON_CAPACITY]) {
    static const char prefix[] = "GET /music/";
    if (!loopback || !s->owner || strncmp(request, prefix, sizeof(prefix)-1)) return 0;
    const char *path = request + sizeof(prefix)-1;
    if (strncmp(path, s->token, 32)) return 0;
    if (strncmp(path+32, " HTTP/1.1\r\n", 11) && strncmp(path+32, " HTTP/1.0\r\n", 11))
        return 0;
    const audio_metadata_t *t = &s->track;
    char *p = body;
    p += sprintf(p, "{\"playing\":%s", s->playing ? "true" : "false");
    if (s->controls) p += sprintf(p, ",\"controls\":true");
    if (t->fields & AUDIO_METADATA_TITLE) p = quoted(p, "title", t->title);
    if (t->fields & AUDIO_METADATA_ARTIST) p = quoted(p, "artist", t->artist);
    if (t->fields & AUDIO_METADATA_ALBUM) p = quoted(p, "album", t->album);
    if (t->fields & AUDIO_METADATA_DURATION)
        p += sprintf(p, ",\"durationMs\":%lu", (unsigned long)t->duration_ms);
    if (s->estimated)
        p += sprintf(p, ",\"estimated\":true");
    if (s->artwork_version)
        p += sprintf(p, ",\"artworkVersion\":%lu", (unsigned long)s->artwork_version);
    if (s->position_ms >= 0)
        p += sprintf(p, ",\"positionMs\":%ld", (long)s->position_ms);
    *p++ = '}';
    *p = 0;
    return (int)(p-body);
}
