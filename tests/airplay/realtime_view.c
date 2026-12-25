/* A mock screen and audio sink around the real threaded session adapter. */
#include "realtime_view.h"
#include "realtime_music.h"
#include "video_renderer_webos.h"
#include "volume_watch.h"
#include <assert.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static atomic_int attached;
static webos_music_snapshot_t read_view;
static int clocks;
static int playing, opened, detached, silent;
static uint64_t written;
uint64_t realtime_music_written(void *ctx) { return written; }
static video_renderer_t screen;
static int watching;
void *volume_watch_start(struct music_remote *r) { assert(r); watching++; return &watching; }
void volume_watch_stop(void *w) { if (w) { assert(opened); watching--; } }

void *realtime_music_open_codec(int codec, unsigned rate, unsigned spf, unsigned bits) {
    assert(!codec && rate==44100 && spf==352 && bits==24);
    opened++;
    return &playing;
}
void realtime_music_reserve(void *m, unsigned frames) { assert(m==&playing && frames); }
void realtime_music_packet(void *m,const uint8_t *data,size_t n) { playing=1; }
void realtime_music_packet_at(void *m,const uint8_t *data,size_t n,uint32_t rtp) { assert(m==&playing && rtp==9); playing=1; }
void realtime_music_clock(void *m,uint32_t rtp,int64_t due) { assert(m==&playing && rtp==9 && due==-7); clocks++; }
void realtime_music_tick(void *m) { assert(m==&playing); }
int realtime_music_playing(void *m) { return playing; }
int realtime_music_silent(void *m) { return silent; }
void realtime_music_flush(void *m) { playing=0; }
void realtime_music_close(void *m) { opened--; }

int webos_music_attach(video_renderer_t *v, void *owner, webos_music_snapshot_t snapshot) {
    assert(v==&screen && owner && !attached);
    read_view=snapshot;
    attached=1;
    return 1;
}
void webos_music_detach(video_renderer_t *v,void *owner) {
    assert(v==&screen && owner && attached);
    detached++;
}

int main(void) {
    void *m=realtime_view_open(&screen,0,44100,352,24);
    assert(m && opened==1);
    music_remote_t remote;
    music_remote_init(&remote);
    remote.legacy=1;
    realtime_view_bind_remote(m,&remote);
    assert(watching==1);
    realtime_view_reserve(m,110250);
    assert(watching==1);
    realtime_view_tick(m);
    assert(!attached);
    char title[]="minm\0\0\0\004Test";
    realtime_view_metadata(m,title,sizeof(title)-1);
    realtime_view_progress(m,(uint32_t[]){0,44100,88200});
    realtime_view_clock(m,9,-7);
    assert(clocks==1);
    realtime_view_packet_at(m,(uint8_t *)"x",1,9);
    realtime_view_tick(m);
    for(int i=0; !attached && i<1000; ++i) usleep(1000);
    assert(attached);
    audio_metadata_t t;
    int32_t pos;
    webos_art_t art = {0};
    const unsigned char jpeg[] = {0xff,0xd8,0xff,0,0xff,0xd9};
    realtime_view_coverart(m,jpeg,sizeof(jpeg));
    assert(read_view(m,&t,&pos,&art) && !strcmp(t.title,"Test") && pos==1000 && t.duration_ms==2000);
    assert(art.version && !art.copy && !art.estimated);
    uint32_t initial=art.version;
    realtime_view_coverart(m, NULL, 0);
    assert(read_view(m,&t,&pos,&art) && !art.version);
    realtime_view_coverart(m,jpeg,sizeof(jpeg));
    assert(read_view(m,&t,&pos,&art) && art.version==initial);
    realtime_view_coverart(m,jpeg,sizeof(jpeg));
    assert(read_view(m,&t,&pos,&art) && art.version==initial);
    unsigned char changed[sizeof(jpeg)];
    memcpy(changed,jpeg,sizeof(jpeg));
    changed[3]=1;
    realtime_view_coverart(m,changed,sizeof(changed));
    assert(read_view(m,&t,&pos,&art) && art.version!=initial);
    realtime_view_coverart(m,jpeg,sizeof(jpeg));
    assert(read_view(m,&t,&pos,&art));
    art.requested=art.version;
    written += 22050;
    realtime_view_tick(m);
    assert(read_view(m,&t,&pos,&art) && pos==1500);
    assert(art.copy && art.size==sizeof(jpeg) && !memcmp(art.copy,jpeg,art.size));
    assert(!strcmp(art.mime,"image/jpeg"));
    free(art.copy);
    art=(webos_art_t){0};
    realtime_view_flush(m);
    assert(!read_view(m,&t,&pos,&art) && pos==1500);
    usleep(2100000);    /* its picture is not of the next one */
    memcpy(title+8,"Next",4);
    realtime_view_metadata(m,title,sizeof(title)-1);
    realtime_view_packet(m,(uint8_t *)"x",1);
    realtime_view_tick(m);
    assert(read_view(m,&t,&pos,&art) && !strcmp(t.title,"Next") && pos==0 && art.estimated && !art.version);
    written+=44100;
    realtime_view_tick(m);
    art=(webos_art_t){0};
    assert(read_view(m,&t,&pos,&art) && pos==1000 && art.estimated);
    realtime_view_progress(m,(uint32_t[]){100,0,88300});
    art=(webos_art_t){0};
    assert(read_view(m,&t,&pos,&art) && pos==0 && !art.estimated);
    realtime_view_coverart(m,"bad",3);
    assert(read_view(m,&t,&pos,&art) && !art.version);
    /* System audio can keep writing silent frames while Spotify is paused.
     * State-only updates must preserve the song and any explicit paused seek. */
    const char paused[]="mlit\0\0\0\011caps\0\0\0\001\003";
    const char resumed[]="caps\0\0\0\001\004";
    const char stopped[]="caps\0\0\0\001\002";
    realtime_view_metadata(m,paused,sizeof(paused)-1);
    written+=44100;
    realtime_view_tick(m);
    assert(!read_view(m,&t,&pos,&art) && pos==0 && !strcmp(t.title,"Next"));
    realtime_view_metadata(m,title,sizeof(title)-1);
    realtime_view_progress(m,(uint32_t[]){0,44100,88200});
    written+=44100;
    realtime_view_tick(m);
    assert(!read_view(m,&t,&pos,&art) && pos==1000);
    realtime_view_metadata(m,resumed,sizeof(resumed)-1);
    written+=22050;
    realtime_view_tick(m);
    assert(read_view(m,&t,&pos,&art) && pos==1500);
    realtime_view_metadata(m,stopped,sizeof(stopped)-1);
    assert(read_view(m,&t,&pos,&art) && pos==1500);
    silent=1;
    written+=44100;
    realtime_view_tick(m);
    assert(!read_view(m,&t,&pos,&art) && pos==1500);
    silent=0;
    written+=4410;
    realtime_view_tick(m);
    assert(read_view(m,&t,&pos,&art) && pos==1600);
    silent=1;
    realtime_view_tick(m);
    assert(!read_view(m,&t,&pos,&art));
    realtime_view_metadata(m,resumed,sizeof(resumed)-1);
    assert(read_view(m,&t,&pos,&art) && pos==1600);
    realtime_view_metadata(m,stopped,sizeof(stopped)-1);
    memcpy(title+8,"Last",4);
    realtime_view_metadata(m,title,sizeof(title)-1);
    assert(read_view(m,&t,&pos,&art) && pos==0 && art.estimated);
    realtime_view_close(m);
    assert(!opened && detached==1);
    attached=0;
    written=0;
    m=realtime_view_open(&screen,0,44100,352,24);
    realtime_view_bind_remote(m,&remote);
    realtime_view_packet(m,(uint8_t *)"x",1);
    silent=0;
    written=44100;
    realtime_view_tick(m);
    for(int i=0; !attached && i<1000; ++i) usleep(1000);
    assert(attached);
    art=(webos_art_t){0};
    assert(read_view(m,&t,&pos,&art) && pos==1000 && art.estimated);
    silent=1;
    written+=88200;
    realtime_view_tick(m);
    assert(!read_view(m,&t,&pos,&art) && pos==1000 && art.remote==&remote);
    silent=0;
    written+=22050;
    realtime_view_tick(m);
    assert(read_view(m,&t,&pos,&art) && pos==1500);
    realtime_view_close(m);
    MUTEX_DESTROY(remote.lock);
    assert(!opened && detached==2);
}
