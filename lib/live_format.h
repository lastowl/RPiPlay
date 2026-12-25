/* Formats of live (type 96) and buffered (type 103) audio. The numbers are the
 * bits of "audioFormat", as Apple's AirPlaySupport describes them on macOS
 * 27.3.1. Encrypted and APAC formats are not listed: nothing here decodes them. */
#ifndef RPIPLAY_LIVE_FORMAT_H
#define RPIPLAY_LIVE_FORMAT_H
#include <stddef.h>
#include <stdint.h>

/* Codec values are the "ct" field. */
enum { LIVE_PCM = 1, LIVE_ALAC = 2, LIVE_AAC = 4, LIVE_ELD = 8, LIVE_DOLBY = 255 /* no ct known */ };
/* Added to the format number to make a music_open codec. */
enum { RAOP_MUSIC_LIVE = 64, LIVE_MIRROR = 24 };

typedef struct {
    unsigned char number, codec, channels, bits;    /* bits 32 is float */
    unsigned rate, spf;                             /* spf 0: any (PCM) */
} live_format_t;

static const live_format_t live_formats[] = {
    {2, LIVE_PCM, 1, 16, 8000, 0},    {3, LIVE_PCM, 2, 16, 8000, 0},
    {4, LIVE_PCM, 1, 16, 16000, 0},   {5, LIVE_PCM, 2, 16, 16000, 0},
    {6, LIVE_PCM, 1, 16, 24000, 0},   {7, LIVE_PCM, 2, 16, 24000, 0},
    {8, LIVE_PCM, 1, 16, 32000, 0},   {9, LIVE_PCM, 2, 16, 32000, 0},
    {10, LIVE_PCM, 1, 16, 44100, 0},  {11, LIVE_PCM, 2, 16, 44100, 0},
    {12, LIVE_PCM, 1, 24, 44100, 0},  {13, LIVE_PCM, 2, 24, 44100, 0},
    {14, LIVE_PCM, 1, 16, 48000, 0},  {15, LIVE_PCM, 2, 16, 48000, 0},
    {16, LIVE_PCM, 1, 24, 48000, 0},  {17, LIVE_PCM, 2, 24, 48000, 0},
    {18, LIVE_ALAC, 2, 16, 44100, 352}, {19, LIVE_ALAC, 2, 24, 44100, 352},
    {20, LIVE_ALAC, 2, 16, 48000, 352}, {21, LIVE_ALAC, 2, 24, 48000, 352},
    {22, LIVE_AAC, 2, 16, 44100, 1024}, {23, LIVE_AAC, 2, 16, 48000, 1024},
    {24, LIVE_ELD, 2, 16, 44100, 480},  {25, LIVE_ELD, 2, 16, 48000, 480},
    {26, LIVE_ELD, 1, 16, 16000, 480},  {27, LIVE_ELD, 1, 16, 24000, 480},
    {31, LIVE_ELD, 1, 16, 44100, 480},  {32, LIVE_ELD, 1, 16, 48000, 480},
    {38, LIVE_PCM, 8, 16, 48000, 0},
    {39, LIVE_AAC, 6, 16, 48000, 1024}, {40, LIVE_AAC, 8, 16, 48000, 1024},
    {41, LIVE_ELD, 6, 16, 48000, 480},  {42, LIVE_ELD, 8, 16, 48000, 480},
    {43, LIVE_ELD, 1, 16, 32000, 480},
    {44, LIVE_PCM, 6, 16, 48000, 0},
    {45, LIVE_PCM, 1, 32, 48000, 0},  {46, LIVE_PCM, 2, 32, 48000, 0},
    {47, LIVE_PCM, 6, 32, 48000, 0},  {48, LIVE_PCM, 8, 32, 48000, 0},
    /* Dolby Digital Plus. The last two carry Atmos over a 5.1 or 7.1 core. */
    {49, LIVE_DOLBY, 2, 24, 48000, 1536},  {50, LIVE_DOLBY, 6, 24, 48000, 1536},
    {51, LIVE_DOLBY, 8, 24, 48000, 1536},  {52, LIVE_DOLBY, 12, 24, 48000, 1536},
    {53, LIVE_DOLBY, 16, 24, 48000, 1536},
};
enum { LIVE_FORMAT_COUNT = sizeof(live_formats)/sizeof(*live_formats) };

static inline const live_format_t *live_format(unsigned number) {
    for (unsigned i = 0; i < LIVE_FORMAT_COUNT; i++)
        if (live_formats[i].number == number) return live_formats + i;
    return NULL;
}

static inline uint64_t live_format_mask(void) {
    uint64_t mask = 0;
    for (unsigned i = 0; i < LIVE_FORMAT_COUNT; i++)
        if (live_formats[i].codec != LIVE_DOLBY) mask |= 1ULL << live_formats[i].number;
    return mask;
}

/* Buffered audio is scheduled at its own rate, which the outputs must take. */
static inline uint64_t buffered_format_mask(void) {
    uint64_t mask = 0;
    for (unsigned i = 0; i < LIVE_FORMAT_COUNT; i++)
        if (live_formats[i].rate >= 44100) mask |= 1ULL << live_formats[i].number;
    return mask;
}

static inline const live_format_t *live_format_of_mask(uint64_t mask) {
    for (unsigned i = 0; i < LIVE_FORMAT_COUNT; i++)
        if (mask == 1ULL << live_formats[i].number) return live_formats + i;
    return NULL;
}

/* What a stream description means. A zero field is one the sender left out.
 * "audioFormat" decides when present and the rest must agree with it. NULL is
 * a format that cannot be played. */
static inline const live_format_t *
live_format_find(uint64_t mask, uint64_t ct, uint64_t rate, uint64_t spf, uint64_t bits, uint64_t channels) {
    if (!mask) {
        if (!ct) ct = LIVE_ELD;
        if (!rate) rate = 44100;
        if (!channels) channels = 2;
        if (!bits) bits = 16;
    }
    for (unsigned i = 0; i < LIVE_FORMAT_COUNT; i++) {
        const live_format_t *f = live_formats + i;
        if (f->codec == LIVE_DOLBY || (mask && mask != 1ULL << f->number)) continue;
        if ((ct && ct != f->codec) || (rate && rate != f->rate) ||
            (bits && bits != f->bits && (mask ? f->codec <= LIVE_ALAC : 1)) ||
            (channels && channels != f->channels)) continue;
        if (spf && (f->codec == LIVE_PCM ? spf > 4096 : spf != f->spf && !(f->codec == LIVE_ELD && spf == 512)))
            continue;
        return f;
    }
    return NULL;
}
#endif
