#include "audio_metadata.h"

#include <string.h>

static uint32_t read_be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
           (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

/* Check the whole field, including bytes beyond the display limit. */
static int read_text(const uint8_t *p, size_t size, char *dest,
                     unsigned field, audio_metadata_t *out) {
    size_t pos = 0, prefix = 0;
    while (pos < size) {
        uint8_t lead = p[pos++];
        unsigned extra;
        if (lead == 0) return 0;
        if (lead < 0x80) extra = 0;
        else if (lead >= 0xc2 && lead <= 0xdf) extra = 1;
        else if (lead >= 0xe0 && lead <= 0xef) extra = 2;
        else if (lead >= 0xf0 && lead <= 0xf4) extra = 3;
        else return 0;
        if (extra > size - pos) return 0;
        /* Exclude overlong encodings, UTF-16 surrogates and values above U+10FFFF. */
        if ((lead == 0xe0 && p[pos] < 0xa0) || (lead == 0xed && p[pos] >= 0xa0) ||
            (lead == 0xf0 && p[pos] < 0x90) || (lead == 0xf4 && p[pos] >= 0x90))
            return 0;
        for (unsigned i = 0; i < extra; i++)
            if ((p[pos++] & 0xc0) != 0x80) return 0;
        if (pos < AUDIO_METADATA_TEXT_SIZE) prefix = pos;
    }
    memset(dest, 0, AUDIO_METADATA_TEXT_SIZE);
    memcpy(dest, p, prefix);
    out->fields |= field;
    out->truncated &= ~field;
    if (prefix < size) out->truncated |= field;
    return 1;
}

static int parse_tags(const uint8_t *p, size_t remaining, unsigned depth,
                      audio_metadata_t *out, enum audio_player_state *state,
                      char **next, char *end) {
    while (remaining) {
        if (remaining < 8) return 0;
        const uint8_t *tag = p;
        uint32_t length = read_be32(p + 4);
        p += 8;
        remaining -= 8;
        if (length > remaining) return 0;

        if (next && *next == end) {
            end[-1] = '+';
        } else if (next) {
            for (int i = 0; i < 4; i++) {
                unsigned c = tag[i];
                *(*next)++ = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                 (c >= '0' && c <= '9') ? (char)c : '?';
            }
            *(*next)++ = ' ';
        }
        if (!memcmp(tag, "minm", 4)) {
            if (!read_text(p, length, out->title, AUDIO_METADATA_TITLE, out)) return 0;
        } else if (!memcmp(tag, "asar", 4)) {
            if (!read_text(p, length, out->artist, AUDIO_METADATA_ARTIST, out)) return 0;
        } else if (!memcmp(tag, "asal", 4)) {
            if (!read_text(p, length, out->album, AUDIO_METADATA_ALBUM, out)) return 0;
        } else if (state && !memcmp(tag, "caps", 4)) {
            if (length == 1 && p[0] >= AUDIO_PLAYER_STOPPED && p[0] <= AUDIO_PLAYER_PLAYING)
                *state = (enum audio_player_state)p[0];
        } else if (!memcmp(tag, "astm", 4)) {
            if (length != 4) return 0;
            out->duration_ms = read_be32(p);
            out->fields |= AUDIO_METADATA_DURATION;
        } else if (!memcmp(tag, "mlit", 4) || !memcmp(tag, "mlcl", 4) ||
                   !memcmp(tag, "mdcl", 4) || !memcmp(tag, "adbs", 4) ||
                   !memcmp(tag, "apso", 4)) {
            if (depth >= AUDIO_METADATA_MAX_DEPTH ||
                !parse_tags(p, length, depth + 1, out, state, next, end)) return 0;
        }
        /* Unknown tags are opaque. Their values can contain binary data. */
        remaining -= length;
        p += length;
    }
    return 1;
}

int audio_metadata_tags(const void *buffer, size_t size, char tags[AUDIO_TAG_LIST_SIZE]) {
    audio_metadata_t ignored = {0};
    char *next = tags;
    if (!tags) return 0;
    if (size > AUDIO_METADATA_MAX_BYTES || (!buffer && size) ||
        !parse_tags(buffer, size, 0, &ignored, NULL, &next, tags + AUDIO_TAG_LIST_SIZE - 1)) {
        tags[0] = 0;
        return 0;
    }
    if (next > tags && next[-1] == ' ') --next;
    *next = 0;
    return 1;
}

int audio_metadata_parse(const void *buffer, size_t size, audio_metadata_t *out) {
    return audio_metadata_parse_state(buffer, size, out, NULL);
}

int audio_metadata_parse_state(const void *buffer, size_t size, audio_metadata_t *out,
                               enum audio_player_state *state) {
    if (state) *state = AUDIO_PLAYER_UNKNOWN;
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    if (size > AUDIO_METADATA_MAX_BYTES || (!buffer && size)) return 0;
    if (!parse_tags(buffer, size, 0, out, state, NULL, NULL)) {
        if (state) *state = AUDIO_PLAYER_UNKNOWN;
        memset(out, 0, sizeof(*out));
        return 0;
    }
    return 1;
}

int audio_track_metadata(audio_track_t *t, const void *data, size_t size) {
    audio_metadata_t track;
    if (!audio_metadata_parse(data, size, &track) || !track.fields) return 0;
    /* Progress can precede the first DMAP update. Repeated metadata for
     * the same song should not erase a seek or pause position. */
    const audio_metadata_t *old = &t->metadata;
    if (old->fields && (old->fields != track.fields ||
        old->duration_ms != track.duration_ms || strcmp(old->title, track.title) ||
        strcmp(old->artist, track.artist) || strcmp(old->album, track.album)))
        t->length_ms = 0;
    t->metadata = track;
    return 1;
}

void audio_track_progress(audio_track_t *t, unsigned rate, const uint32_t ticks[3]) {
    t->length_ms = 0;
    if (!ticks || !rate) return;
    /* Modulo subtraction handles wrap. Reject ambiguous half-ring spans. */
    uint32_t elapsed = ticks[1] - ticks[0];
    uint32_t length = ticks[2] - ticks[0];
    if (elapsed > length || length > INT32_MAX) return;
    uint64_t length_ms = (uint64_t)length * 1000 / rate;
    if (length_ms > INT32_MAX) return;
    t->elapsed_ms = (uint32_t)((uint64_t)elapsed * 1000 / rate);
    t->length_ms = (uint32_t)length_ms;
}

void audio_track_snapshot(const audio_track_t *t, audio_metadata_t *track, int32_t *position) {
    *track = t->metadata;
    if (position) *position = -1;
    if (!t->length_ms) return;
    if (!track->duration_ms) {
        track->fields |= AUDIO_METADATA_DURATION;
        track->duration_ms = t->length_ms;
    }
    if (position && t->elapsed_ms <= track->duration_ms)
        *position = (int32_t)t->elapsed_ms;
}
