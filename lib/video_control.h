#ifndef RPIPLAY_VIDEO_CONTROL_H
#define RPIPLAY_VIDEO_CONTROL_H
#include <stdio.h>
#include <string.h>

enum video_command { VIDEO_OPEN, VIDEO_STATUS, VIDEO_RATE, VIDEO_SEEK, VIDEO_STOP,
                     VIDEO_TRACKS /* asset: JSON choice for the player page */,
                     PHOTO_SHOW, PHOTO_CACHE, PHOTO_CACHED,
                     PHOTO_NEXT /* only while this owner's photo is on screen */ };
typedef struct {
    const void *queue; /* AP2 queue connection, NULL for direct HTTP */
    unsigned char peer[16];
    int length;
    char session[128];
} video_owner_t;

/* The tracks on the screen, whoever chose them. An empty subtitle is "off". */
typedef struct {
    int known;
    char audio[65], audio_lang[24], subtitle[65], subtitle_lang[24];
    char audio_id[8], subtitle_id[8];   /* the sender's number for it, or "" */
} video_tracks_t;

/* From the page: audio=..&al=..&sub=..&sl=..&ai=..&si=.. with %XX escapes. Zero
 * unless they are there and fit; the last two may be missing. The names came from a playlist, so clean them. */
static inline int video_tracks_read(const char *query, video_tracks_t *out) {
    static const char *const key[] = {"audio=", "al=", "sub=", "sl=", "ai=", "si="};
    char *to[] = {out->audio, out->audio_lang, out->subtitle, out->subtitle_lang,
                  out->audio_id, out->subtitle_id};
    static const size_t cap[] = {sizeof(out->audio), sizeof(out->audio_lang),
                                 sizeof(out->subtitle), sizeof(out->subtitle_lang),
                                 sizeof(out->audio_id), sizeof(out->subtitle_id)};
    memset(out, 0, sizeof(*out));
    for (int i = 0; i < 6; i++) {
        size_t n = 0;
        if (strncmp(query, key[i], strlen(key[i]))) return 0;
        for (query += strlen(key[i]); *query && !strchr("& \r\n", *query); query++) {
            unsigned c = (unsigned char)*query;
            if (c == '%') {
                if (sscanf(query + 1, "%2x", &c) != 1 || !query[1] || !query[2]) return 0;
                query += 2;
            }
            if (c < 32 || c == 127 || c == '"' || c == '\\') continue;
            if (n + 1 >= cap[i]) return 0;
            to[i][n++] = (char)c;
        }
        if (i == 3 && *query != '&') break;         /* no numbers */
        if (i < 5 && *query++ != '&') return 0;
    }
    return out->known = 1;
}

typedef struct {
    video_tracks_t tracks;
    double duration, position, buffered;
    int ready, playing, ended;
} video_status_t;

typedef struct {
    enum video_command command;
    video_owner_t owner;
    const char *url;
    const char *asset;
    const char *jpeg;
    int jpeg_size;
    double value;
    int fractional;
    video_status_t status;
} video_control_t;
#endif
