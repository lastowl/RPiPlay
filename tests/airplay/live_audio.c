/* Encode a tone per side in every live format, then decode it at both output
 * rates and check the tone, its level, its length and its cleanliness. */
#include "live_audio.h"
#include "live_format.h"
#include "aacenc_lib.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef RPIPLAY_WITH_ALAC
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
/* FFmpeg writes ALAC, and Dolby Digital Plus up to 5.1. */
static AVCodecContext *av_encoder(const live_format_t *f) {
    if (f->channels > 6) return NULL;
    const AVCodec *codec = avcodec_find_encoder(f->codec == LIVE_ALAC ? AV_CODEC_ID_ALAC : AV_CODEC_ID_EAC3);
    AVCodecContext *c = codec ? avcodec_alloc_context3(codec) : NULL;
    if (!c) return NULL;
    c->sample_rate = (int)f->rate;
    c->sample_fmt = f->codec == LIVE_DOLBY ? AV_SAMPLE_FMT_FLTP : f->bits == 16 ? AV_SAMPLE_FMT_S16P : AV_SAMPLE_FMT_S32P;
    c->bits_per_raw_sample = f->bits;
    c->bit_rate = f->codec == LIVE_DOLBY ? 384000 : 0;
    if (f->channels == 6) c->ch_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_5POINT1;
    else av_channel_layout_default(&c->ch_layout, f->channels);
    c->time_base = (AVRational){1, (int)f->rate};
    if (avcodec_open2(c, codec, NULL) < 0) avcodec_free_context(&c);
    return c;
}

static float tone(const live_format_t *f, int channel, long frame);
static size_t av_packet(AVCodecContext *c, const live_format_t *f, long frame, uint8_t *p) {
    AVFrame *in = av_frame_alloc();
    AVPacket *out = av_packet_alloc();
    in->nb_samples = (int)f->spf;
    in->format = c->sample_fmt;
    in->sample_rate = c->sample_rate;
    in->pts = frame;
    assert(!av_channel_layout_copy(&in->ch_layout, &c->ch_layout) && !av_frame_get_buffer(in, 0));
    for (int k = 0; k < f->channels; k++) for (unsigned i = 0; i < f->spf; i++) {
        /* FFmpeg's 5.1 is L R C LFE Ls Rs, the tones are placed for C L R. */
        float v = f->channels < 6 ? tone(f, k, frame + (long)i) : k < 2 ? tone(f, k + 1, frame + (long)i) : 0;
        if (f->codec == LIVE_DOLBY) ((float *)in->data[k])[i] = v;
        else if (f->bits == 16) ((int16_t *)in->data[k])[i] = (int16_t)lrint(32767*v);
        else ((int32_t *)in->data[k])[i] = (int32_t)lrint(8388607*v)*256;
    }
    assert(avcodec_send_frame(c, in) >= 0);
    size_t n = 0;
    if (avcodec_receive_packet(c, out) >= 0) {
        n = (size_t)out->size;
        memcpy(p, out->data, n);
    }
    av_frame_free(&in);
    av_packet_free(&out);
    return n;
}
#endif

enum { PACKETS = 260 };
static float out_f[2*2000000];

/* Left is 440 Hz, right 660. Side channels repeat them, the rest is quiet. */
static float tone(const live_format_t *f, int channel, long frame) {
    static const int side6[] = {-1, 0, 1, -1, -1, -1}, side8[] = {0, 1, -1, -1, -1, -1, -1, -1};
    static const int coded8[] = {-1, -1, -1, 0, 1, -1, -1, -1};     /* MPEG: C, near pair, L R, ... */
    int side = f->channels == 6 ? side6[channel] : f->channels == 8 ? (f->codec == LIVE_PCM ? side8 : coded8)[channel] : channel;
    return side < 0 ? 0 : (float)(0.5*sin(2*M_PI*(side ? 660 : 440)*frame/f->rate));
}

static size_t pcm_packet(const live_format_t *f, long frame, int spf, int big, uint8_t *p) {
    size_t n = 0;
    for (int i = 0; i < spf; i++) for (int c = 0; c < f->channels; c++) {
        float v = tone(f, c, frame + i);
        uint32_t u;
        if (f->bits == 32) memcpy(&u, &v, 4);
        else u = (uint32_t)(int32_t)lrint(v*(f->bits == 24 ? 8388607 : 32767));
        int w = f->bits/8;
        for (int b = 0; b < w; b++) p[n++] = (uint8_t)(u >> 8*(big ? w-1-b : b));
    }
    return n;
}

static HANDLE_AACENCODER encoder(const live_format_t *f) {
    HANDLE_AACENCODER e;
    static const int modes[] = {0, MODE_1, MODE_2, 0, 0, 0, MODE_1_2_2_1, 0, MODE_7_1_FRONT_CENTER};
    assert(aacEncOpen(&e, 0, f->channels) == AACENC_OK);
    if (aacEncoder_SetParam(e, AACENC_AOT, f->codec == LIVE_ELD ? AOT_ER_AAC_ELD : AOT_AAC_LC) ||
        aacEncoder_SetParam(e, AACENC_SAMPLERATE, f->rate) ||
        aacEncoder_SetParam(e, AACENC_CHANNELMODE, modes[f->channels]) ||
        aacEncoder_SetParam(e, AACENC_CHANNELORDER, 0) ||
        aacEncoder_SetParam(e, AACENC_BITRATE, 64000*f->channels) ||
        aacEncoder_SetParam(e, AACENC_TRANSMUX, TT_MP4_RAW) ||
        (f->codec == LIVE_ELD && (aacEncoder_SetParam(e, AACENC_GRANULE_LENGTH, 480) ||
                                  aacEncoder_SetParam(e, AACENC_SBR_MODE, 0))) ||
        aacEncEncode(e, NULL, NULL, NULL, NULL)) {
        aacEncClose(&e);
        return NULL;
    }
    return e;
}

static size_t aac_packet(HANDLE_AACENCODER e, const live_format_t *f, long frame, uint8_t *p) {
    INT_PCM in[1024*8];
    for (unsigned i = 0; i < f->spf; i++) for (int c = 0; c < f->channels; c++)
        in[i*f->channels + c] = (INT_PCM)lrint(32767*tone(f, c, frame + (long)i));
    void *ip = in, *op = p;
    INT ii = IN_AUDIO_DATA, oi = OUT_BITSTREAM_DATA, is = (INT)(f->spf*f->channels*sizeof(INT_PCM)), os = 8192, ie = sizeof(INT_PCM), oe = 1;
    AACENC_BufDesc ib = {1, &ip, &ii, &is, &ie}, ob = {1, &op, &oi, &os, &oe};
    AACENC_InArgs ia = {(INT)(f->spf*f->channels), 0};
    AACENC_OutArgs oa = {0};
    assert(aacEncEncode(e, &ib, &ob, &ia, &oa) == AACENC_OK);
    return (size_t)oa.numOutBytes;
}

/* Level of a frequency, and what is left without it. */
static double level(const float *v, long n, double hz, double rate, double *rest) {
    double s = 0, c = 0, all = 0;
    for (long i = 0; i < n; i++) {
        s += v[2*i]*sin(2*M_PI*hz*i/rate);
        c += v[2*i]*cos(2*M_PI*hz*i/rate);
        all += v[2*i]*v[2*i];
    }
    double amplitude = 2*sqrt(s*s + c*c)/n;
    *rest = sqrt(fmax(0, all/n - amplitude*amplitude/2));
    return amplitude;
}

static void check(const live_format_t *f, unsigned rate, int big, int wide) {
    live_format_t alac = *f;            /* FFmpeg only writes long ALAC packets */
    if (f->codec == LIVE_ALAC) {
        alac.spf = 4096;
        f = &alac;
    }
    int spf = f->codec == LIVE_PCM ? 352 : (int)f->spf;
    HANDLE_AACENCODER e = f->codec == LIVE_AAC || f->codec == LIVE_ELD ? encoder(f) : NULL;
#ifdef RPIPLAY_WITH_ALAC
    AVCodecContext *av = NULL;
    if (f->codec == LIVE_ALAC || f->codec == LIVE_DOLBY) av = av_encoder(f);
    if (f->codec != LIVE_PCM && !e && !av) {
#else
    if (f->codec != LIVE_PCM && !e) {
#endif
        printf("format %d: no encoder, skipped\n", f->number); return; }
    live_audio_t *a = live_audio_new(f->number, f->codec == LIVE_ALAC ? f->spf : 0, rate);
    assert(a);
    static uint8_t packet[65536];
    static int32_t block[2*LIVE_AUDIO_FRAMES];
    long made = 0, sent = 0;
    for (int i = 0; i < PACKETS; i++) {
        size_t n;
#ifdef RPIPLAY_WITH_ALAC
        if (av) n = av_packet(av, f, (long)i*spf, packet);
        else
#endif
        n = e ? aac_packet(e, f, (long)i*spf, packet) : pcm_packet(f, (long)i*spf, spf, big, packet);
        if (!n) continue;
        sent++;
        int got = wide ? live_audio_decode_s32(a, packet, n, block, LIVE_AUDIO_FRAMES) :
                         live_audio_decode(a, packet, n, (int16_t *)block, LIVE_AUDIO_FRAMES);
        if (got < 0) { printf("format %d packet %d refused\n", f->number, i); abort(); }
        for (int k = 0; k < 2*got; k++)
            out_f[2*made + k] = wide ? (float)(block[k]/2147483648.0) : ((int16_t *)block)[k]/32768.0f;
        made += got;
    }
    double want = (double)sent*spf*rate/f->rate;
    assert(fabs(made - want) < 200);
    long skip = rate/10, n = made - 2*skip;
    n -= n % (rate/20);                     /* whole periods of both tones */
    assert(n > 0);
    double mix = f->channels == 6 ? 1/(1 + 2*0.7071) : f->channels == 8 ? 1/(1 + 3*0.7071) : 1;
    for (int side = 0; side < 2; side++) {
        double rest, l = level(out_f + 2*skip + side, n, side && f->channels > 1 ? 660 : 440, rate, &rest);
        int coded_mix = f->codec >= LIVE_AAC && f->channels > 2;       /* FDK has its own mix-down levels */
        int good = (coded_mix ? l > 0.1 && l < 0.6 : fabs(l - 0.5*mix) < 0.02) && rest < l*(f->codec >= LIVE_AAC ? 0.05 : 0.004);
        if (!good) {
            printf("format %d to %u big=%d wide=%d side %d: level %.4f, rest %.5f\n", f->number, rate, big, wide, side, l, rest);
            abort();
        }
    }
    for (size_t n2 = 1; n2 < 40; n2 += 13) {        /* nonsense never crashes */
        memset(packet, 0xa5, sizeof(packet));
        live_audio_decode(a, packet, n2, (int16_t *)block, LIVE_AUDIO_FRAMES);
    }
    assert(live_audio_decode(a, packet, 0, (int16_t *)block, LIVE_AUDIO_FRAMES) == -1);
    live_audio_reset(a);
    live_audio_free(a);
    if (e) aacEncClose(&e);
#ifdef RPIPLAY_WITH_ALAC
    avcodec_free_context(&av);
#endif
}

int main(void) {
    int tested = 0;
    assert(!live_audio_new(28, 0, 48000) && !live_audio_new(11, 0, 32000));
    for (unsigned i = 0; i < LIVE_FORMAT_COUNT; i++) {
        const live_format_t *f = live_formats + i;
#ifndef RPIPLAY_WITH_ALAC
        if (f->codec == LIVE_ALAC || f->codec == LIVE_DOLBY) continue;
#endif
        for (unsigned rate = 44100; rate <= 48000; rate += 3900)
            for (int big = 0; big < (f->codec == LIVE_PCM ? 2 : 1); big++) check(f, rate, big, big ^ (f->bits > 16));
        tested++;
    }
    printf("%d formats decoded\n", tested);
    return 0;
}
