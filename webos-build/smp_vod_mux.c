/* Experimental receiver-side producer. Read one fragmented video track
 * on stdin and AAC/fMP4 on fd 3. No URLs, decoder, or network listener.
 * stdout carries smp_vod.h records and is closed on cancellation. */
#include <stdio.h>
#include <stdlib.h>
#include <libavformat/avformat.h>
#include <libavutil/parseutils.h>
#include "smp_vod.h"

typedef struct {
    AVFormatContext *ctx;
    AVPacket *packet;
    int64_t pts;
} Track;

static int open_track(Track *t, const char *pipe, const char *format, enum AVCodecID codec) {
    const AVInputFormat *demux = av_find_input_format(format);
    AVDictionary *opts = NULL;
    if (!demux || !(t->packet = av_packet_alloc())) return 0;
    av_dict_set(&opts, "protocol_whitelist", "pipe", 0);
    int ret = avformat_open_input(&t->ctx, pipe, demux, &opts);
    av_dict_free(&opts);
    return ret >= 0 && t->ctx->nb_streams == 1 &&
           t->ctx->streams[0]->codecpar->codec_id == codec;
}

static int next(Track *t) {
    av_packet_unref(t->packet);
    int ret = av_read_frame(t->ctx, t->packet);
    if (ret == AVERROR_EOF && !t->ctx->pb->error) return 0;
    if (ret < 0 || t->packet->stream_index || t->packet->pts == AV_NOPTS_VALUE ||
        (t->packet->flags & AV_PKT_FLAG_CORRUPT) || t->packet->size <= 0) return -1;
    t->pts = av_rescale_q(t->packet->pts, t->ctx->streams[0]->time_base,
                          (AVRational){1,1000000000});
    return t->pts < -1000000000LL || t->pts > 86400000000000LL ? -1 : 1;
}

static int emit(smp_vod_state *s, unsigned kind, const void *data, unsigned size, int64_t pts) {
    smp_record r = {kind, size, pts};
    return smp_vod_accept(s,&r,data) && fwrite(&r,sizeof r,1,stdout)==1 &&
           (!size || fwrite(data,1,size,stdout)==size) && !fflush(stdout);
}

static int audio(smp_vod_state *s, const AVPacket *p, int64_t pts) {
    if (p->size > SMP_MAX_ADTS-7) return 0;
    unsigned n = p->size+7;
    unsigned char buf[SMP_MAX_ADTS] = {0xff,0xf1,0,0x80,0,0,0xfc};
    buf[2] = s->format.rate == 48000 ? 0x4c : 0x50;
    buf[3] |= n >> 11;
    buf[4] = n >> 3;
    buf[5] = (n << 5) | 31;
    memcpy(buf+7,p->data,p->size);
    return emit(s,SMP_VOD_AUDIO,buf,n,pts);
}

static int produce(Track *v, Track *a, smp_vod_format *f, int early) {
    smp_vod_state state = {0};
    AVCodecParameters *c = a->ctx->streams[0]->codecpar;
    AVCodecParameters *picture = v->ctx->streams[0]->codecpar;
    f->width = picture->width;
    f->height = picture->height;
    f->rate = c->sample_rate;
    // Require AAC-LC stereo with ordinary 1024-sample frames.
    if (c->ch_layout.nb_channels != 2 || c->extradata_size < 2 || !c->extradata ||
        c->extradata[0] != (f->rate == 48000 ? 0x11 : 0x12) ||
        c->extradata[1] != (f->rate == 48000 ? 0x90 : 0x10)) return 0;
    if (next(v)!=1 || next(a)!=1 || !emit(&state,SMP_VOD_FORMAT,f,sizeof *f,0)) return 0;
    int64_t origin = v->pts;
    // The audio fragment can begin before the selected video keyframe.
    while (a->pts < origin) if (next(a)!=1) return 0;
    if (a->pts-origin > 50000000) return 0;
    int video = 1, sound = 1;
    while (video || sound) {
        int ahead = early && sound && state.count[1]<48 &&
                    state.count[1]<3*state.count[0];
        if (video && !ahead && (!sound || v->pts <= a->pts)) {
            unsigned kind = v->packet->flags & AV_PKT_FLAG_KEY ? SMP_VOD_KEY : SMP_VOD_DELTA;
            if (!emit(&state,kind,v->packet->data,v->packet->size,v->pts-origin)) return 0;
            if ((video = next(v)) < 0) return 0;
        } else {
            if (!audio(&state,a->packet,a->pts-origin)) return 0;
            if ((sound = next(a)) < 0) return 0;
        }
        int filling = early && video && sound && state.count[1]<=48;
        if (state.count[0] && state.count[1] &&
            llabs((int64_t)state.last[0]-(int64_t)state.last[1]) >
                (filling ? 1000000000 : 250000000)) return 0;
    }
    return emit(&state,SMP_VOD_END,NULL,0,0);
}

int main(int argc, char **argv) {
    Track v = {0}, a = {0};
    smp_vod_format f = {SMP_VOD_VERSION,0,0,0,0,0};
    int early = argc==4 && !strcmp(argv[3],"--early-aac");
    if ((argc!=3 && !early) || (strcmp(argv[1],"matroska") && strcmp(argv[1],"mov"))) return 2;
    AVRational rate;
    if (av_parse_video_rate(&rate,argv[2])<0) return 2;
    f.fps_num = rate.num;
    f.fps_den = rate.den;
    int ok = open_track(&v,"pipe:0",argv[1],AV_CODEC_ID_VP9) &&
             open_track(&a,"pipe:3","mov",AV_CODEC_ID_AAC) && produce(&v,&a,&f,early);
    av_packet_free(&v.packet);
    av_packet_free(&a.packet);
    avformat_close_input(&v.ctx);
    avformat_close_input(&a.ctx);
    return ok ? 0 : 1;
}
