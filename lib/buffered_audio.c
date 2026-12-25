#include "buffered_audio.h"
#include "crypto.h"
#include <openssl/crypto.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

enum { PREFIX = 2, HEADER = 12, TAG = 16, NONCE = 8,
       OVERHEAD = PREFIX + HEADER + TAG + NONCE };

struct frame {
    struct frame *next;
    buffered_frame_t info;
    uint8_t bytes[];
};

struct buffered_audio {
    uint8_t key[32], record[UINT16_MAX];
    size_t have, count, bytes, max_frames, max_bytes;
    struct frame *first, *last;
    enum buffered_result error;
    unsigned empty_records;
};

static uint32_t read32(const uint8_t *p) {
    return ((uint32_t)p[0]<<24) | ((uint32_t)p[1]<<16) | ((uint32_t)p[2]<<8) | p[3];
}

buffered_audio_t *buffered_audio_new(const uint8_t key[32], size_t max_bytes, size_t max_frames) {
    if (!key || !max_frames || max_bytes < UINT16_MAX - OVERHEAD) return NULL;
    buffered_audio_t *s = calloc(1, sizeof(*s));
    if (s) {
        memcpy(s->key, key, sizeof(s->key));
        s->max_bytes = max_bytes;
        s->max_frames = max_frames;
    }
    return s;
}

const buffered_frame_t *buffered_audio_front(const buffered_audio_t *s) {
    return s->first ? &s->first->info : NULL;
}

void buffered_audio_pop(buffered_audio_t *s) {
    struct frame *f = s->first;
    if (!f) return;
    s->first = f->next;
    if (!s->first) s->last = NULL;
    s->count--;
    s->bytes -= f->info.size;
    OPENSSL_cleanse(f->bytes, f->info.size);
    free(f);
}

void buffered_audio_clear(buffered_audio_t *s) {
    while (s->first) buffered_audio_pop(s);
}

void buffered_audio_free(buffered_audio_t *s) {
    if (!s) return;
    buffered_audio_clear(s);
    OPENSSL_cleanse(s, sizeof(*s));
    free(s);
}

int buffered_audio_complete(const buffered_audio_t *s) {
    return !s->have && !s->error;
}

static enum buffered_result empty_record(buffered_audio_t *s, size_t total) {
    if (++s->empty_records <= 3)
        fprintf(stderr, "[buffered] empty record bytes=%zu\n",total);
    return BUFFERED_OK;
}

static enum buffered_result enqueue(buffered_audio_t *s, size_t total) {
    const uint8_t *p = s->record + PREFIX;
    /* A header-only boundary carries no audio. It cannot affect the
     * clock, queue or seek state. Only RTSP controls drive a flush. */
    if (total == PREFIX + HEADER) {
        if (p[0] == 0x80 && read32(p+8) == 0) return empty_record(s,total);
        return BUFFERED_FORMAT;
    }
    size_t size = total - OVERHEAD;
    /* A zero-length encrypted record must still authenticate. */
    uint8_t scratch[16];
    struct frame *f = size ? malloc(sizeof(*f) + size) : NULL;
    if (size && !f) return BUFFERED_MEMORY;
    uint8_t nonce[12] = {0};
    memcpy(nonce + 4, s->record + total - NONCE, NONCE);
    int n = chacha20_poly1305_decrypt_aad(s->key, nonce, p + 4, 8, p + HEADER,
                                           (int)size, p + HEADER + size, size ? f->bytes : scratch);
    if (!size) return n == 0 ? empty_record(s,total) : BUFFERED_AUTH;
    if (n != (int)size) {
        OPENSSL_cleanse(f->bytes, size);
        free(f);
        return BUFFERED_AUTH;
    }
    f->info = (buffered_frame_t){ read32(p) & 0xffffff, read32(p + 4),
                                  read32(p + 8), size, f->bytes };
    f->next = NULL;
    if (s->last) s->last->next = f;
    else s->first = f;
    s->last = f;
    s->count++;
    s->bytes += size;
    return BUFFERED_OK;
}

enum buffered_result buffered_audio_feed(buffered_audio_t *s, const uint8_t *data,
                                         size_t size, size_t *consumed) {
    *consumed = 0;
    if (s->error) return s->error;
    while (*consumed < size) {
        if (s->count == s->max_frames) return BUFFERED_FULL;
        size_t total = PREFIX;
        if (s->have >= PREFIX) {
            total = (size_t)s->record[0] * 256 + s->record[1];
            if (total > OVERHEAD && total - OVERHEAD > s->max_bytes - s->bytes) return BUFFERED_FULL;
        }
        size_t take = total - s->have;
        if (take > size - *consumed) take = size - *consumed;
        memcpy(s->record + s->have, data + *consumed, take);
        s->have += take;
        *consumed += take;
        if (s->have != total) continue;
        if (total == PREFIX) {
            size_t declared = (size_t)s->record[0] * 256 + s->record[1];
            if (declared < OVERHEAD && declared != PREFIX + HEADER) {
                fprintf(stderr, "[buffered] invalid length=%zu\n",declared);
                return s->error = BUFFERED_FORMAT;
            }
            continue;
        }
        s->error = enqueue(s, total);
        if (s->error) {
            fprintf(stderr, "[buffered] record rejected bytes=%zu reason=%s zero_ssrc=%d\n",
                    total, s->error == BUFFERED_AUTH ? "authentication" :
                    s->error == BUFFERED_MEMORY ? "allocation" : "format",
                    read32(s->record+PREFIX+8) == 0);
            return s->error;
        }
        s->have = 0;
    }
    return BUFFERED_OK;
}
