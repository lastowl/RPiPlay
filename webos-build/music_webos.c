/* Standalone AirPlay ALAC playback through the webOS app's Web Audio player. */
#include "music_webos.h"
#include <libavcodec/avcodec.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/mem.h>
#include <openssl/rand.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PCM_CAPACITY 11025
#define MAX_ALAC_PACKET 32768
#define MAX_DMAP_SIZE 65536
#define ARTWORK_PAIR_WINDOW_MS 750
#define ARTWORK_TIMESTAMP_SLOP 44100U

typedef struct {
    char title[WEBOS_MUSIC_TEXT_SIZE + 1];
    char artist[WEBOS_MUSIC_TEXT_SIZE + 1];
    char album[WEBOS_MUSIC_TEXT_SIZE + 1];
    int has_title;
    int has_artist;
    int has_album;
} music_metadata_t;

typedef struct {
    AVCodecContext *decoder;
    AVPacket *packet;
    AVFrame *frame;
    char token[WEBOS_MUSIC_TOKEN_LEN + 1];
    int16_t pcm[PCM_CAPACITY][2];
    unsigned read_pos;
    unsigned count;
    uint32_t generation;
    music_metadata_t metadata;
    uint64_t metadata_timestamp;
    long long metadata_received_ms;
    unsigned char *artwork;
    size_t artwork_size;
    const char *artwork_type;
    uint64_t artwork_timestamp;
    uint32_t artwork_revision;
    long long artwork_received_ms;
    int reported_pcm;
    int reported_error;
} music_stream_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static music_stream_t *active_stream;

static int open_decoder(music_stream_t *stream) {
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_ALAC);
    if (!codec) return 0;
    stream->decoder = avcodec_alloc_context3(codec);
    stream->packet = av_packet_alloc();
    stream->frame = av_frame_alloc();
    if (!stream->decoder || !stream->packet || !stream->frame) return 0;

    /* The AirPlay 44.1 kHz / 16-bit stereo profile's ALAC configuration atom. */
    static const unsigned char config[] = {
        0, 0, 0, 36, 'a', 'l', 'a', 'c', 0, 0, 0, 0,
        0, 0, 1, 96, 0, 16, 40, 10, 14, 2, 0, 255,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 172, 68
    };
    stream->decoder->extradata = av_mallocz(sizeof(config) + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!stream->decoder->extradata) return 0;
    memcpy(stream->decoder->extradata, config, sizeof(config));
    stream->decoder->extradata_size = sizeof(config);
    stream->decoder->thread_count = 1;
    return avcodec_open2(stream->decoder, codec, NULL) == 0;
}

void *webos_alac_start(void) {
    music_stream_t *stream = calloc(1, sizeof(*stream));
    if (!stream) return NULL;
    unsigned char random[WEBOS_MUSIC_TOKEN_LEN / 2];
    if (!open_decoder(stream) || RAND_bytes(random, sizeof(random)) != 1) {
        webos_alac_stop(stream);
        return NULL;
    }
    for (size_t i = 0; i < sizeof(random); i++)
        snprintf(stream->token + 2 * i, 3, "%02x", random[i]);
    stream->generation = 1;

    pthread_mutex_lock(&lock);
    active_stream = stream;
    pthread_mutex_unlock(&lock);
    if (!webos_launch_music(stream->token)) {
        webos_alac_stop(stream);
        return NULL;
    }
    printf("[webos-music] ALAC player started (44100 Hz, 16-bit stereo)\n");
    fflush(stdout);
    return stream;
}

static void queue_frame(music_stream_t *stream) {
    AVFrame *frame = stream->frame;
    if (frame->format != AV_SAMPLE_FMT_S16P || frame->ch_layout.nb_channels != 2 ||
        frame->sample_rate != 44100 || frame->nb_samples < 1 || frame->nb_samples > 352)
        return;

    const int16_t *left = (const int16_t *)frame->extended_data[0];
    const int16_t *right = (const int16_t *)frame->extended_data[1];
    pthread_mutex_lock(&lock);
    if (active_stream == stream) {
        for (int i = 0; i < frame->nb_samples; i++) {
            if (stream->count == PCM_CAPACITY) {
                stream->read_pos = (stream->read_pos + 1) % PCM_CAPACITY;
                stream->count--;
            }
            unsigned pos = (stream->read_pos + stream->count) % PCM_CAPACITY;
            stream->pcm[pos][0] = left[i];
            stream->pcm[pos][1] = right[i];
            stream->count++;
        }
    }
    pthread_mutex_unlock(&lock);
    if (!stream->reported_pcm) {
        printf("[webos-music] Decoded %d ALAC frames to PCM\n", frame->nb_samples);
        fflush(stdout);
        stream->reported_pcm = 1;
    }
}

void webos_alac_process(void *handle, const unsigned char *data, unsigned int size) {
    music_stream_t *stream = handle;
    if (!size || size > MAX_ALAC_PACKET || av_new_packet(stream->packet, (int)size) < 0)
        return;
    memcpy(stream->packet->data, data, size);
    int ret = avcodec_send_packet(stream->decoder, stream->packet);
    av_packet_unref(stream->packet);
    if (ret >= 0) {
        while ((ret = avcodec_receive_frame(stream->decoder, stream->frame)) == 0) {
            queue_frame(stream);
            av_frame_unref(stream->frame);
        }
    }
    if (ret < 0 && ret != AVERROR(EAGAIN) && !stream->reported_error) {
        printf("[webos-music] ALAC decode failed (%d)\n", ret);
        fflush(stdout);
        stream->reported_error = 1;
    }
}

static void copy_dmap_text(char *text, const unsigned char *value, size_t size) {
    if (size > WEBOS_MUSIC_TEXT_SIZE) {
        size = WEBOS_MUSIC_TEXT_SIZE;
        while (size && (value[size] & 0xc0) == 0x80) size--;
    }
    memcpy(text, value, size);
    text[size] = '\0';
}

/* DMAP records are a four-byte tag, a big-endian length and that many bytes. */
static int parse_dmap(music_metadata_t *result, const unsigned char *data,
                      size_t remaining, unsigned depth) {
    if (depth > 4) return 0;
    while (remaining >= 8) {
        uint32_t length = AV_RB32(data + 4);
        if (length > remaining - 8) return 0;
        const unsigned char *value = data + 8;
        if (!memcmp(data, "minm", 4)) {
            copy_dmap_text(result->title, value, length);
            result->has_title = 1;
        } else if (!memcmp(data, "asar", 4)) {
            copy_dmap_text(result->artist, value, length);
            result->has_artist = 1;
        } else if (!memcmp(data, "asal", 4)) {
            copy_dmap_text(result->album, value, length);
            result->has_album = 1;
        } else if (!memcmp(data, "mlit", 4) || !memcmp(data, "mlcl", 4) ||
                   !memcmp(data, "adbs", 4)) {
            if (!parse_dmap(result, value, length, depth + 1)) return 0;
        }
        data += 8 + length;
        remaining -= 8 + length;
    }
    return remaining == 0;
}

static long long music_now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return 1000LL * now.tv_sec + now.tv_nsec / 1000000;
}

/* A cover and its text normally share an RTP stamp. Some clients send
 * separate nearby stamps for the same item. Only use that fallback when
 * the two messages also arrived close together. Unsigned subtraction
 * preserves proximity when a 32-bit RTP timestamp wraps. */
static int artwork_matches(const music_stream_t *stream, uint64_t timestamp, long long now) {
    if (timestamp && stream->artwork_timestamp == timestamp) return 1;
    if (llabs(now - stream->artwork_received_ms) > ARTWORK_PAIR_WINDOW_MS) return 0;
    if (!timestamp || !stream->artwork_timestamp) return 1;
    uint32_t distance = (uint32_t)(timestamp - stream->artwork_timestamp);
    return distance <= ARTWORK_TIMESTAMP_SLOP ||
           (uint32_t)(0U - distance) <= ARTWORK_TIMESTAMP_SLOP;
}

static int artwork_visible(const music_stream_t *stream) {
    return stream->artwork && (!stream->metadata_timestamp || !stream->artwork_timestamp ||
           artwork_matches(stream, stream->metadata_timestamp, stream->metadata_received_ms));
}

static void clear_artwork(music_stream_t *stream) {
    free(stream->artwork);
    stream->artwork = NULL;
    stream->artwork_size = 0;
    stream->artwork_timestamp = 0;
}

void webos_alac_metadata(void *handle, const unsigned char *data, unsigned int size, uint64_t timestamp) {
    music_stream_t *stream = handle;
    music_metadata_t next = {0};
    if (!data || size > MAX_DMAP_SIZE || !parse_dmap(&next, data, size, 0) ||
        (!next.has_title && !next.has_artist && !next.has_album)) return;

    pthread_mutex_lock(&lock);
    long long now = music_now_ms();
    int new_title = next.has_title && strcmp(stream->metadata.title, next.title);
    int new_album = next.has_album ? strcmp(stream->metadata.album, next.album) : new_title;
    if (new_album && stream->artwork) {
        int belongs_to_old_album = stream->metadata_timestamp &&
            stream->artwork_timestamp == stream->metadata_timestamp &&
            stream->artwork_timestamp != timestamp;
        if (belongs_to_old_album || !artwork_matches(stream, timestamp, now)) {
            clear_artwork(stream);
        }
    } else if (timestamp && artwork_visible(stream)) {
        /* Keep album artwork when the sender reuses it for the next track. */
        stream->artwork_timestamp = timestamp;
    }
    if (new_title && !next.has_artist) stream->metadata.artist[0] = '\0';
    if (new_title && !next.has_album) stream->metadata.album[0] = '\0';
    if (next.has_title) strcpy(stream->metadata.title, next.title);
    if (next.has_artist) strcpy(stream->metadata.artist, next.artist);
    if (next.has_album) strcpy(stream->metadata.album, next.album);
    if (timestamp || new_title || new_album) {
        stream->metadata_timestamp = timestamp;
        stream->metadata_received_ms = now;
    }
    pthread_mutex_unlock(&lock);
}

void webos_alac_artwork(void *handle, const unsigned char *data, unsigned int size, uint64_t timestamp) {
    music_stream_t *stream = handle;
    const char *type = NULL;
    unsigned char *copy = NULL;
    if (size) {
        if (size > 2 * 1024 * 1024 || !data) return;
        if (size >= 8 && !memcmp(data, "\x89PNG\r\n\x1a\n", 8)) {
            type = "image/png";
        } else if (size >= 3 && data[0] == 0xff && data[1] == 0xd8 && data[2] == 0xff) {
            type = "image/jpeg";
        } else {
            return;
        }
        copy = malloc(size);
        if (!copy) return;
        memcpy(copy, data, size);
    }
    pthread_mutex_lock(&lock);
    clear_artwork(stream);
    stream->artwork = copy;
    stream->artwork_size = size;
    stream->artwork_type = type;
    stream->artwork_timestamp = timestamp;
    stream->artwork_received_ms = music_now_ms();
    if (++stream->artwork_revision == 0) stream->artwork_revision++;
    int visible = artwork_visible(stream);
    pthread_mutex_unlock(&lock);
    printf("[webos-music] artwork received (%u bytes, visible=%d)\n", size, visible);
    fflush(stdout);
}

static char *write_json_string(char *out, const char *text) {
    static const char hex[] = "0123456789abcdef";
    *out++ = '"';
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (*p < 0x20) {
            memcpy(out, "\\u00", 4);
            out[4] = hex[*p >> 4];
            out[5] = hex[*p & 15];
            out += 6;
        } else {
            if (*p == '"' || *p == '\\') *out++ = '\\';
            *out++ = (char)*p;
        }
    }
    *out++ = '"';
    return out;
}

int webos_music_read_metadata(const char *token, char *response) {
    pthread_mutex_lock(&lock);
    music_stream_t *stream = active_stream;
    if (!stream || strcmp(token, stream->token) != 0) {
        pthread_mutex_unlock(&lock);
        return -1;
    }
    char *out = response;
    memcpy(out, "{\"title\":", 9);
    out = write_json_string(out + 9, stream->metadata.title);
    memcpy(out, ",\"artist\":", 10);
    out = write_json_string(out + 10, stream->metadata.artist);
    memcpy(out, ",\"album\":", 9);
    out = write_json_string(out + 9, stream->metadata.album);
    out += snprintf(out, 32, ",\"artwork\":%u}",
                    artwork_visible(stream) ? (unsigned)stream->artwork_revision : 0U);
    pthread_mutex_unlock(&lock);
    return (int)(out - response);
}

unsigned char *webos_music_copy_artwork(const char *token, size_t *size, const char **type) {
    unsigned char *copy = NULL;
    pthread_mutex_lock(&lock);
    music_stream_t *stream = active_stream;
    if (stream && !strcmp(token, stream->token) && artwork_visible(stream)) {
        copy = malloc(stream->artwork_size);
        if (copy) {
            *size = stream->artwork_size;
            *type = stream->artwork_type;
            memcpy(copy, stream->artwork, *size);
        }
    }
    pthread_mutex_unlock(&lock);
    return copy;
}

void webos_alac_flush(void *handle) {
    music_stream_t *stream = handle;
    avcodec_flush_buffers(stream->decoder);
    pthread_mutex_lock(&lock);
    stream->read_pos = 0;
    stream->count = 0;
    stream->generation++;
    pthread_mutex_unlock(&lock);
}

void webos_alac_stop(void *handle) {
    music_stream_t *stream = handle;
    pthread_mutex_lock(&lock);
    if (active_stream == stream) active_stream = NULL;
    pthread_mutex_unlock(&lock);
    clear_artwork(stream);
    av_packet_free(&stream->packet);
    av_frame_free(&stream->frame);
    avcodec_free_context(&stream->decoder);
    free(stream);
}

int webos_music_read(const char *token, unsigned char *response) {
    pthread_mutex_lock(&lock);
    music_stream_t *stream = active_stream;
    if (!stream || strcmp(token, stream->token) != 0) {
        pthread_mutex_unlock(&lock);
        return -1;
    }
    AV_WL32(response, stream->generation);
    unsigned max_frames = (WEBOS_MUSIC_RESPONSE_SIZE - 4) / sizeof(stream->pcm[0]);
    unsigned frames = stream->count < max_frames ? stream->count : max_frames;
    for (unsigned i = 0; i < frames; i++) {
        unsigned pos = (stream->read_pos + i) % PCM_CAPACITY;
        AV_WL16(response + 4 + 4 * i, (uint16_t)stream->pcm[pos][0]);
        AV_WL16(response + 6 + 4 * i, (uint16_t)stream->pcm[pos][1]);
    }
    stream->read_pos = (stream->read_pos + frames) % PCM_CAPACITY;
    stream->count -= frames;
    pthread_mutex_unlock(&lock);
    return 4 + 4 * frames;
}
