#ifndef RPIPLAY_MUSIC_STATUS_H
#define RPIPLAY_MUSIC_STATUS_H

#include "audio_metadata.h"
#include "music_remote.h"

/* Three UTF-8 strings, each byte potentially escaped as \u00xx. */
#define MUSIC_JSON_CAPACITY (3 * 6 * AUDIO_METADATA_TEXT_SIZE + 224)

/* The renderer serializes all access using its existing player lock. */
typedef struct {
    void *owner;
    char token[33];
    audio_metadata_t track;
    int playing;
    int32_t position_ms;
    int estimated;
    int controls;
    uint32_t artwork_version;
} music_status_t;

void music_status_begin(music_status_t *s, void *owner, const unsigned char random[16]);
void music_status_update(music_status_t *s, void *owner, const audio_metadata_t *track,
                         int playing, int32_t position_ms);
int music_status_end(music_status_t *s, void *owner);
/* Returns zero for an inactive session, non-loopback peer or invalid request. */
uint32_t music_art_request(const music_status_t *s, int loopback, const char *request);
enum music_key music_key_request(const music_status_t *s, int loopback, const char *request);
int music_status_reply(const music_status_t *s, int loopback, const char *request,
                       char body[MUSIC_JSON_CAPACITY]);

#endif
