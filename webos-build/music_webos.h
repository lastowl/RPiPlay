#ifndef MUSIC_WEBOS_H
#define MUSIC_WEBOS_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WEBOS_MUSIC_TOKEN_LEN 32
#define WEBOS_MUSIC_RESPONSE_SIZE (4 + 4096 * 2 * 2)
#define WEBOS_MUSIC_TEXT_SIZE 512
#define WEBOS_MUSIC_METADATA_SIZE (2 * 6 * WEBOS_MUSIC_TEXT_SIZE + 32)

void *webos_alac_start(void);
void webos_alac_process(void *handle, const unsigned char *data, unsigned int size);
void webos_alac_metadata(void *handle, const unsigned char *data, unsigned int size);
void webos_alac_flush(void *handle);
void webos_alac_stop(void *handle);

/* A response contains a 32-bit reset counter followed by interleaved S16LE. */
int webos_music_read(const char *token, unsigned char *response);
int webos_music_read_metadata(const char *token, char *response);
int webos_launch_music(const char *token);

#ifdef __cplusplus
}
#endif

#endif
