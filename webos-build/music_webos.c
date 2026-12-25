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

#define PCM_CAPACITY 11025
#define MAX_ALAC_PACKET 32768

typedef struct {
    AVCodecContext *decoder;
    AVPacket *packet;
    AVFrame *frame;
    char token[WEBOS_MUSIC_TOKEN_LEN + 1];
    int16_t pcm[PCM_CAPACITY][2];
    unsigned read_pos;
    unsigned count;
    uint32_t generation;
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
