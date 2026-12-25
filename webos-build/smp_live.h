#ifndef RPIPLAY_SMP_LIVE_H
#define RPIPLAY_SMP_LIVE_H
#include "smp_link.h"

/* Serialized by the existing renderer lock. */
typedef struct smp_live smp_live;
smp_live *smp_live_open(const char *app, const char *sha);
int smp_live_config(smp_live *s, smp_format format, const void *data, size_t len);
int smp_live_video(smp_live *s, int hevc, int key, uint64_t pts_us,
                   const void *data, size_t len);
int smp_live_audio(smp_live *s, const void *data, size_t len);
void smp_live_close(smp_live *s);
#endif
