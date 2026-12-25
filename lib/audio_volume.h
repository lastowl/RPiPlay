#ifndef RPIPLAY_AUDIO_VOLUME_H
#define RPIPLAY_AUDIO_VOLUME_H

#include <stddef.h>
#include <string.h>

/* AirPlay text/parameters uses decimal dB with a period in every locale.
 * Check the exact range before rounding to float, including the mute sentinel. */
static inline int audio_volume_decimal(const char *p, const char *end, float *db) {
    if (p == end || end-p > 32) return 0;
    int negative = *p == '-';
    if (negative || *p == '+') ++p;
    if (p == end || *p < '0' || *p > '9') return 0;
    unsigned whole = 0;
    while (p < end && *p >= '0' && *p <= '9') {
        whole = whole * 10 + (unsigned)(*p++ - '0');
        if (whole > 144) return 0;
    }
    double fraction = 0;
    if (p < end) {
        if (*p++ != '.' || p == end) return 0;
        double place = 0.1;
        for (; p < end; ++p, place *= 0.1) {
            if (*p < '0' || *p > '9') return 0;
            fraction += (*p - '0') * place;
        }
    }
    if (!negative && (whole || fraction)) return 0;
    if (whole >= 30 && (fraction || (whole != 30 && whole != 144))) return 0;
    *db = (float)-(whole + fraction);
    return 1;
}

/* A NULL output selects GET syntax. Only commit a SET after checking
 * all lines, so a duplicate or malformed request cannot move the slider. */
static inline int audio_volume_find(const char *data, size_t size, float *db) {
    if (!size) return 0;
    if (!data || size > 65536 || memchr(data, '\0', size)) return -1;
    const char *p = data, *end = data + size;
    int found = 0;
    float value = 0;
    while (p < end) {
        const char *line = p;
        while (p < end && *p != '\n') ++p;
        const char *stop = p;
        if (p < end) {
            ++p;
            if (stop > line && stop[-1] == '\r') --stop;
        }
        if (memchr(line, '\r', (size_t)(stop-line))) return -1;
        while (line < stop && (*line == ' ' || *line == '\t')) ++line;
        while (stop > line && (stop[-1] == ' ' || stop[-1] == '\t')) --stop;
        if (stop-line < 6 || memcmp(line, "volume", 6)) continue;
        line += 6;
        if (line < stop && *line != ':' && *line != ' ' && *line != '\t') continue;
        if (found) return -1;
        if (db) {
            if (line == stop || *line++ != ':') return -1;
            while (line < stop && (*line == ' ' || *line == '\t')) ++line;
            if (!audio_volume_decimal(line, stop, &value)) return -1;
        } else if (line != stop) return -1;
        found = 1;
    }
    if (found && db) *db = value;
    return found;
}

/* 1 valid, 0 absent, -1 malformed. The output is untouched on failure. */
static inline int audio_volume_parse(const char *data, size_t size, float *db) {
    return db ? audio_volume_find(data, size, db) : -1;
}

static inline int audio_volume_query(const char *data, size_t size) {
    return audio_volume_find(data, size, NULL) == 1;
}

#endif
