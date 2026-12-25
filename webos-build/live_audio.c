#include "live_audio.h"
#include "live_format.h"
#include "aacdecoder_lib.h"
#ifdef RPIPLAY_WITH_ALAC
#include "buffered_alac.h"
#include <libavcodec/avcodec.h>
#include <libavutil/dict.h>
#endif
#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { MAX_IN = 4096, TAPS = 32 };
/* The orders a PCM packet can be in. Apple's table gives little-endian; RTP
 * defines big-endian. Listen to which of them sounds like sound. */
enum { ORDER_UNKNOWN, ORDER_LITTLE, ORDER_BIG };

struct live_audio {
    live_format_t format;
    unsigned spf, out_rate;
    HANDLE_AACDECODER aac;
    int config, configs, decoded;       /* which layout, of how many to try */
#ifdef RPIPLAY_WITH_ALAC
    buffered_alac_t *alac;
    AVCodecContext *dolby;
    AVFrame *frame;
    AVPacket *packet;
#endif
    int order, votes;
    /* Rational resampler: out = in * up / down */
    unsigned up, down, phase, held;
    float *coef;
    float history[(TAPS + MAX_IN)*2];
    float in[MAX_IN*2];
    int32_t wide[MAX_IN*2];
};

static unsigned gcd(unsigned a, unsigned b) {
    while (b) { unsigned t = a % b; a = b; b = t; }
    return a;
}

static double bessel(double x) {
    double sum = 1, term = 1;
    for (int i = 1; i < 25; i++) {
        term *= x*x / (4.0*i*i);
        sum += term;
    }
    return sum;
}

static int resampler_open(live_audio_t *a) {
    unsigned g = gcd(a->out_rate, a->format.rate);
    a->up = a->out_rate / g;
    a->down = a->format.rate / g;
    if (a->up == a->down) return 1;
    a->coef = malloc(a->up * TAPS * sizeof(float));
    if (!a->coef) return 0;
    double cutoff = (a->out_rate < a->format.rate ? (double)a->out_rate / a->format.rate : 1) * 0.95;
    for (unsigned p = 0; p < a->up; p++) {
        double sum = 0;
        float *c = a->coef + p*TAPS;
        for (int i = 0; i < TAPS; i++) {
            double x = i - (TAPS/2 - 1) - (double)p / a->up, w = x / (TAPS/2);
            double sinc = fabs(x) < 1e-9 ? cutoff : sin(M_PI*x*cutoff) / (M_PI*x);
            double v = fabs(w) >= 1 ? 0 : sinc * bessel(8*sqrt(1 - w*w)) / bessel(8);
            c[i] = (float)v;
            sum += v;
        }
        for (int i = 0; i < TAPS; i++) c[i] = (float)(c[i] / sum);
    }
    return 1;
}

/* AudioSpecificConfig, as aacDecoder_ConfigRaw reads it. */
typedef struct { UCHAR data[8]; unsigned bits; } asc_t;
static void put(asc_t *c, unsigned n, unsigned value) {
    while (n--) {
        if (value >> n & 1) c->data[c->bits/8] |= (UCHAR)(128 >> c->bits%8);
        c->bits++;
    }
}

static int aac_open(live_audio_t *a) {
    static const unsigned rates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000};
    static const unsigned char eight[] = {7, 14, 12};
    const live_format_t *f = &a->format;
    unsigned index = 0;
    while (index < 12 && rates[index] != f->rate) index++;
    a->configs = f->channels == 8 ? 3 : 1;
    unsigned layout = f->channels == 8 ? eight[a->config] : f->channels;
    asc_t c = {{0}, 0};
    if (f->codec == LIVE_ELD) {
        put(&c, 5, 31); put(&c, 6, 39 - 32);
        put(&c, 4, index); put(&c, 4, layout);
        put(&c, 1, a->spf == 480);
        put(&c, 4, 0);          /* resilience tools and low delay SBR off */
        put(&c, 4, 0);          /* no more extensions */
    } else {
        put(&c, 5, 2);
        put(&c, 4, index); put(&c, 4, layout);
        put(&c, 3, 0);
    }
    if (a->aac) aacDecoder_Close(a->aac);
    a->aac = aacDecoder_Open(TT_MP4_RAW, 1);
    if (!a->aac) return 0;
    UCHAR *data = c.data;
    UINT size = (c.bits + 7) / 8;
    if (aacDecoder_ConfigRaw(a->aac, &data, &size) == AAC_DEC_OK &&
        aacDecoder_SetParam(a->aac, AAC_PCM_MAX_OUTPUT_CHANNELS, 2) == AAC_DEC_OK) return 1;
    aacDecoder_Close(a->aac);
    a->aac = NULL;
    return 0;
}

#ifdef RPIPLAY_WITH_ALAC
/* Dolby Digital decodes with the same decoder. An Atmos stream plays its
 * ordinary channels, which hold the whole mix. */
static int dolby_open(live_audio_t *a) {
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_EAC3);
    a->dolby = codec ? avcodec_alloc_context3(codec) : NULL;
    a->frame = av_frame_alloc();
    a->packet = av_packet_alloc();
    if (!a->dolby || !a->frame || !a->packet) return 0;
    a->dolby->thread_count = 1;
    AVDictionary *options = NULL;
    av_dict_set(&options, "downmix", "stereo", 0);
    int ok = avcodec_open2(a->dolby, codec, &options) >= 0;
    av_dict_free(&options);
    return ok;
}

static int dolby(live_audio_t *a, const uint8_t *data, size_t size) {
    if (av_new_packet(a->packet, (int)size) < 0) return -1;
    memcpy(a->packet->data, data, size);
    int ret = avcodec_send_packet(a->dolby, a->packet), total = 0;
    av_packet_unref(a->packet);
    AVFrame *f = a->frame;
    while (ret >= 0 && avcodec_receive_frame(a->dolby, f) >= 0) {
        int channels = f->ch_layout.nb_channels, n = f->nb_samples;
        if (f->format != AV_SAMPLE_FMT_FLTP || f->sample_rate != (int)a->format.rate || channels < 1 ||
            channels > 2 || n < 1 || total + n > MAX_IN || (f->flags & AV_FRAME_FLAG_CORRUPT)) {
            ret = -1;
            break;
        }
        const float *l = (const float *)f->data[0], *r = (const float *)f->data[channels-1];
        for (int i = 0; i < n; i++) {
            a->in[2*(total+i)] = l[i];
            a->in[2*(total+i)+1] = r[i];
        }
        total += n;
    }
    if (ret >= 0 && total) return total;
    avcodec_flush_buffers(a->dolby);
    return -1;
}
#endif

live_audio_t *live_audio_new(unsigned number, unsigned spf, unsigned out_rate) {
    const live_format_t *f = live_format(number);
    if (!f || (out_rate != 44100 && out_rate != 48000)) return NULL;
    live_audio_t *a = calloc(1, sizeof(*a));
    if (!a) return NULL;
    a->format = *f;
    a->spf = spf && f->codec == LIVE_ELD ? spf : f->spf;
    a->out_rate = out_rate;
    int ok = resampler_open(a);
    if (ok && (f->codec == LIVE_AAC || f->codec == LIVE_ELD)) ok = aac_open(a);
#ifdef RPIPLAY_WITH_ALAC
    if (ok && f->codec == LIVE_ALAC) ok = (a->alac = buffered_alac_new(f->rate, 2, f->bits, spf ? spf : f->spf)) != NULL;
    if (ok && f->codec == LIVE_DOLBY) ok = dolby_open(a);
#else
    if (f->codec == LIVE_ALAC || f->codec == LIVE_DOLBY) ok = 0;
#endif
    if (ok) return a;
    live_audio_free(a);
    return NULL;
}

void live_audio_free(live_audio_t *a) {
    if (!a) return;
    if (a->aac) aacDecoder_Close(a->aac);
#ifdef RPIPLAY_WITH_ALAC
    buffered_alac_free(a->alac);
    avcodec_free_context(&a->dolby);
    av_frame_free(&a->frame);
    av_packet_free(&a->packet);
#endif
    free(a->coef);
    free(a);
}

void live_audio_reset(live_audio_t *a) {
    if (!a) return;
    a->phase = a->held = 0;
    if (a->format.codec == LIVE_AAC || a->format.codec == LIVE_ELD) aac_open(a);
#ifdef RPIPLAY_WITH_ALAC
    if (a->alac) buffered_alac_reset(a->alac);
    if (a->dolby) avcodec_flush_buffers(a->dolby);
#endif
}

static int32_t sample(const uint8_t *p, unsigned width, int big) {
    uint32_t v = 0;
    for (unsigned i = 0; i < width; i++) v = v << 8 | p[big ? i : width-1-i];
    return (int32_t)(v << (32 - 8*width));
}

static float value(const uint8_t *p, unsigned width, int big) {
    int32_t v = sample(p, width, big);
    if (width < 4) return (float)v / 2147483648.0f;
    float f;
    memcpy(&f, &v, 4);
    return f > -16 && f < 16 ? f : 0;       /* also drops NaN */
}

/* Bytes read the wrong way round jump about, and floats turn into nonsense. */
static void find_order(live_audio_t *a, const uint8_t *p, size_t frames) {
    unsigned width = a->format.bits/8, stride = width*a->format.channels;
    if (a->votes >= 4 || a->votes <= -4) return;
    double rough[2] = {0, 0};
    if (width == 4) {
        for (size_t i = 0; i < frames*a->format.channels; i++)
            for (int big = 0; big < 2; big++) {
                int32_t v = sample(p + i*4, 4, big);
                unsigned exponent = (uint32_t)v >> 23 & 255;
                if (v && (exponent < 80 || exponent > 130)) rough[big]++;
            }
    } else for (size_t at = stride; at < frames*stride; at += width)     /* any channel may be silent */
        for (int big = 0; big < 2; big++)
            rough[big] += fabs((double)sample(p + at, width, big) - sample(p + at - stride, width, big));
    if (rough[0] == rough[1]) return;
    a->votes += rough[0] < rough[1] ? 1 : -1;
    a->order = a->votes > 0 ? ORDER_LITTLE : a->votes < 0 ? ORDER_BIG : a->order;
}

static int pcm(live_audio_t *a, const uint8_t *p, size_t size) {
    unsigned width = a->format.bits/8, channels = a->format.channels, stride = width*channels;
    size_t frames = size / stride;
    if (!frames || size % stride || frames > MAX_IN) return -1;
    find_order(a, p, frames);
    int big = a->order == ORDER_BIG;
    const float k = 0.70710678f;
    for (size_t i = 0; i < frames; i++, p += stride) {
        float c[8];
        for (unsigned n = 0; n < channels; n++) c[n] = value(p + n*width, width, big);
        float l = c[0], r = channels > 1 ? c[1] : c[0];
        if (channels == 6) {            /* C L R Ls Rs LFE */
            l = (c[1] + k*(c[0] + c[3])) / (1 + 2*k);
            r = (c[2] + k*(c[0] + c[4])) / (1 + 2*k);
        } else if (channels == 8) {     /* L R C LFE Ls Rs and a pair above */
            l = (c[0] + k*(c[2] + c[4] + c[6])) / (1 + 3*k);
            r = (c[1] + k*(c[2] + c[5] + c[7])) / (1 + 3*k);
        }
        a->in[2*i] = l;
        a->in[2*i+1] = r;
    }
    return (int)frames;
}

static int aac_frame(live_audio_t *a, const uint8_t *data, size_t size) {
    INT_PCM out[1024*8];
    UCHAR *p = (UCHAR *)data;           /* only read */
    UINT n = (UINT)size, left = n;
    if (!a->aac || aacDecoder_Fill(a->aac, &p, &n, &left) != AAC_DEC_OK || left ||
        aacDecoder_DecodeFrame(a->aac, out, sizeof(out)/sizeof(*out), 0) != AAC_DEC_OK) return -1;
    const CStreamInfo *info = aacDecoder_GetStreamInfo(a->aac);
    if (!info || info->sampleRate != (int)a->format.rate || info->frameSize < 1 ||
        info->frameSize > 1024 || info->numChannels < 1 || info->numChannels > 2) return -1;
    for (int i = 0; i < info->frameSize; i++) {
        a->in[2*i] = out[i*info->numChannels] / 32768.0f;
        a->in[2*i+1] = out[i*info->numChannels + info->numChannels-1] / 32768.0f;
    }
    return info->frameSize;
}

static int aac(live_audio_t *a, const uint8_t *data, size_t size) {
    int frames = aac_frame(a, data, size);
    /* Eight channels can be laid out in three ways. */
    for (int tries = 1; frames < 0 && !a->decoded && tries < a->configs; tries++) {
        a->config = (a->config + 1) % a->configs;
        if (aac_open(a)) frames = aac_frame(a, data, size);
    }
    if (frames > 0) a->decoded = 1;
    else if (a->format.codec == LIVE_AAC) aac_open(a);  /* a damaged packet poisons the next */
    return frames;
}

static int decode(live_audio_t *a, const uint8_t *data, size_t size) {
    if (a->format.codec == LIVE_PCM) return pcm(a, data, size);
    if (a->format.codec == LIVE_AAC || a->format.codec == LIVE_ELD) return aac(a, data, size);
#ifdef RPIPLAY_WITH_ALAC
    if (a->dolby) return dolby(a, data, size);
    int n = buffered_alac_decode_s32(a->alac, data, size, a->wide, MAX_IN);
    for (int i = 0; i < 2*n; i++) a->in[i] = (float)a->wide[i] / 2147483648.0f;
    return n;
#else
    return -1;
#endif
}

static int64_t clip(float v, double full) {
    double x = v * full;
    return x >= full - 1 ? (int64_t)full - 1 : x <= -full ? -(int64_t)full : llrint(x);
}

static void store(const float *v, size_t at, int16_t *out, int32_t *wide) {
    for (int c = 0; c < 2; c++) {
        if (out) out[2*at+c] = (int16_t)clip(v[c], 32768.0);
        else wide[2*at+c] = (int32_t)clip(v[c], 2147483648.0);
    }
}

static int run(live_audio_t *a, const uint8_t *data, size_t size, int16_t *out, int32_t *wide, size_t capacity) {
    if (!a || !data || !size || size > UINT16_MAX || (!out && !wide)) return -1;
    int n = decode(a, data, size);
    if (n <= 0) return -1;
    if (a->up == a->down) {
        if ((size_t)n > capacity) return -1;
        for (int i = 0; i < n; i++) store(a->in + 2*i, (size_t)i, out, wide);
        return n;
    }
    if ((size_t)n * a->up / a->down + 2 > capacity) return -1;
    memcpy(a->history + 2*a->held, a->in, (size_t)n*2*sizeof(float));
    unsigned have = a->held + (unsigned)n, at = 0;
    size_t made = 0;
    while (at + TAPS <= have) {
        const float *c = a->coef + a->phase*TAPS, *s = a->history + 2*at;
        float v[2] = {0, 0};
        for (int i = 0; i < TAPS; i++) {
            v[0] += c[i]*s[2*i];
            v[1] += c[i]*s[2*i+1];
        }
        store(v, made++, out, wide);
        a->phase += a->down;
        at += a->phase / a->up;
        a->phase %= a->up;
    }
    /* A step may pass the end only by less than a filter's length. */
    a->held = have - at;
    memmove(a->history, a->history + 2*at, a->held*2*sizeof(float));
    return (int)made;
}

int live_audio_decode(live_audio_t *a, const uint8_t *packet, size_t size, int16_t *out, size_t capacity) {
    return run(a, packet, size, out, NULL, capacity);
}

int live_audio_decode_s32(live_audio_t *a, const uint8_t *packet, size_t size, int32_t *out, size_t capacity) {
    return run(a, packet, size, NULL, out, capacity);
}

unsigned live_audio_delay(const live_audio_t *a) {
    if (!a || !a->aac) return 0;
    const CStreamInfo *info = aacDecoder_GetStreamInfo(a->aac);
    return info ? info->outputDelay : 0;
}
