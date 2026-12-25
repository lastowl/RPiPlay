/* Standalone TCP loopback. No discovery, live pairing or audio devices. */
#include "buffered_session.h"
#ifdef TEST_PLAYER
#include "buffered_player.h"
#endif
#include <stdlib.h>
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static const uint8_t local[] = {127,0,0,1};
static uint64_t get(plist_t dict, const char *key) {
    uint64_t n = 0;
    plist_get_uint_val(plist_dict_get_item(dict, key), &n);
    return n;
}

static void command(buffered_session_t *s, const char *method, plist_t dict) {
    char *data = NULL;
    uint32_t len = 0;
    plist_to_bin(dict, &data, &len);
    assert(buffered_session_command(s, method, data, len) == BUFFERED_CONTROL_OK);
    plist_mem_free(data);
    plist_free(dict);
}

static void anchor_clock(buffered_session_t *s, uint32_t timestamp, unsigned id, unsigned seconds) {
    plist_t p = plist_new_dict();
    plist_dict_set_item(p, "rate", plist_new_real(1));
    plist_dict_set_item(p, "networkTimeSecs", plist_new_uint(seconds));
    plist_dict_set_item(p, "networkTimeFrac", plist_new_uint(0));
    plist_dict_set_item(p, "networkTimeTimelineID", plist_new_uint(id));
    plist_dict_set_item(p, "rtpTime", plist_new_uint(timestamp));
    command(s, "SETRATEANCHORTIME", p);
}

static void anchor_at(buffered_session_t *s, uint32_t timestamp) {
    anchor_clock(s,timestamp,12,42);
}

static void anchor(buffered_session_t *s) {
    anchor_at(s, 0xffffff00u);
}

static void flush_to(buffered_session_t *s, uint32_t sequence, uint32_t timestamp) {
    plist_t p = plist_new_dict();
    plist_dict_set_item(p, "flushUntilSeq", plist_new_uint(sequence));
    plist_dict_set_item(p, "flushUntilTS", plist_new_uint(timestamp));
    command(s, "FLUSHBUFFERED", p);
}

static void flush_two(buffered_session_t *s, unsigned spf) {
    flush_to(s, 0, 0xffffff00u + 2u*spf);
}

#ifdef TEST_PLAYER
static void play(buffered_session_t *s, unsigned bit, int flush, int levels) {
    buffered_player_t *player = buffered_player_new(s);
    unsigned rate = (bit == 22 || bit < 20) ? 44100 : 48000;
    assert(player && buffered_player_rate(player) == rate);
    assert(buffered_player_s32(player) == (bit == 19 || bit == 21));
    /* Force partial reads of every full access unit. */
    union { int16_t narrow[514]; int32_t wide[514]; } samples;
    void *pcm = &samples;
    size_t total = 0;
    assert(buffered_session_volume(s) == 0);
    if (levels) {
        buffered_session_set_volume(s,-20);
        buffered_session_set_volume(s,1);
        assert(buffered_session_volume(s) == -20);
    }
    uint64_t now = 41000000000ULL;
    buffered_anchor_t snapshot;
    uint64_t generation;
    const buffered_frame_t *head;
    assert(buffered_session_peek(s,&head,&snapshot,&generation) == 1);
    buffered_playout_t r = buffered_player_read(player,&snapshot,generation,now,pcm,257);
    assert(r.status == BUFFERED_OUTPUT_WAIT && r.wait_ns && !r.frames);
    plist_t pause = plist_new_dict();
    plist_dict_set_item(pause, "rate", plist_new_uint(0));
    command(s, "SETRATEANCHORTIME", pause);
    now += r.wait_ns;
    r = buffered_player_read(player,&snapshot,generation,now,pcm,257);
    assert(r.status == BUFFERED_OUTPUT_UNSYNCED && !r.frames && !r.dropped);
    assert(buffered_session_peek(s,&head,&snapshot,&generation) == 0);
    r = buffered_player_read(player,&snapshot,generation,now,pcm,257);
    assert(r.status == BUFFERED_OUTPUT_PAUSED && !r.frames);
    if (flush) flush_two(s, buffered_session_spf(s));
    anchor(s);
    for (unsigned i = 0; ; ++i) {
        assert(i < 4096);
        size_t capacity = 257;
        if (levels) {
            size_t boundary = total < 3072 ? 3072 : 4096;
            if (total == 3072) buffered_session_set_volume(s,-144);
            if (total == 4096) buffered_session_set_volume(s,0);
            if (total < boundary && boundary-total < capacity) capacity = boundary-total;
        }
        assert(buffered_session_peek(s,&head,&snapshot,&generation) >= 0);
        if (!i) {
            r = buffered_player_read(player,&snapshot,generation+1,now+1000000000,pcm,capacity);
            assert(r.status == BUFFERED_OUTPUT_UNSYNCED && !r.frames && !r.dropped);
            snapshot.rtp_time++;
            r = buffered_player_read(player,&snapshot,generation,now+1000000000,pcm,capacity);
            assert(r.status == BUFFERED_OUTPUT_UNSYNCED && !r.frames && !r.dropped);
            snapshot.rtp_time--;
        }
        r = buffered_player_read(player,&snapshot,generation,now,pcm,capacity);
        assert(!r.dropped);
        if (r.status == BUFFERED_OUTPUT_UNSYNCED && buffered_player_rate(player) != rate) {
            rate = buffered_player_rate(player);
            continue;
        }
        if (r.status == BUFFERED_OUTPUT_EMPTY) break;
        if (r.status == BUFFERED_OUTPUT_WAIT) {
            assert(r.wait_ns && !r.frames);
            now += r.wait_ns;
            continue;
        }
        assert(r.status == BUFFERED_OUTPUT_READY && r.frames && r.frames <= 257);
        total += r.frames;
        assert(fwrite(pcm, buffered_player_s32(player) ? 8 : 4, r.frames, stdout) == r.frames);
    }
    buffered_player_free(player);
}
#endif

static int connect_client(plist_t response) {
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons(get(response, "dataPort"));
    memcpy(&a.sin_addr, local, 4);
    int client = socket(AF_INET, SOCK_STREAM, 0);
    assert(client >= 0 && a.sin_port);
    /* Each short loopback write is followed by a synchronous pump. */
    int on = 1;
    assert(!setsockopt(client,IPPROTO_TCP,TCP_NODELAY,&on,sizeof(on)));
    assert(!connect(client, (struct sockaddr *)&a, sizeof(a)));
    return client;
}

#ifdef TEST_WORKER
#include "worker_probe.h"
#endif

/* Each seek has one queued stale frame, one or two authenticated empty records
 * and the first post-seek frame. Feed the stream while controls change. */
static void send_records(int client, int count) {
    uint8_t data[8192];
    size_t size = 0;
    for (int i = 0; i < count; i++) {
        assert(size + 2 <= sizeof(data) && fread(data+size,1,2,stdin) == 2);
        size_t n = data[size]*256u + data[size+1];
        assert(n >= 38 && size + n <= sizeof(data));
        assert(fread(data+size+2,1,n-2,stdin) == n-2);
        size += n;
    }
    assert(send(client,data,size,0) == (ssize_t)size);
}

static const buffered_frame_t *await_frame(buffered_session_t *s, uint32_t index) {
    const buffered_frame_t *frame;
    buffered_anchor_t a;
    for (int i = 0; i < 10; i++) {
        int ready = buffered_session_front(s,&frame,&a);
        assert(ready >= 0 && a.valid && a.rate);
        if (ready) {
            assert(frame->sequence == ((0xfffffeu+index)&0xffffff));
            assert(frame->timestamp == 0xffffff00u+index*1024u);
            return frame;
        }
        enum buffered_io status = buffered_session_pump(s,100);
        assert(status == BUFFERED_WAIT || status == BUFFERED_RECEIVED);
    }
    abort();
}

static void reliability(plist_t req) {
    int sessions = getchar(), seeks = getchar();
    assert(sessions > 1 && seeks > 1);
    uint32_t index = 0;
    for (int round = 0; round < sessions; round++) {
        plist_t reply = NULL;
        buffered_session_t *s = buffered_session_open(req, local, local, 4, &reply);
        assert(s && reply);
        int client = connect_client(reply);
        plist_free(reply);
        assert(buffered_session_pump(s,100) == BUFFERED_WAIT);
        audio_metadata_t track;
        music_art_t art = {0};
        int32_t pos;
        assert(!buffered_session_view(s,&track,&pos,&art));
        assert(!track.fields && !art.version && !pos);
        const char title[] = "minm\0\0\0\4Test";
        assert(buffered_session_metadata(s,title,sizeof(title)-1));
        buffered_session_coverart(s,"\xff\xd8\xff",3);
        anchor_at(s, 0xffffff00u + index*1024u);
        for (int i = 0; i < seeks; i++) {
            send_records(client,1);
            await_frame(s,index);
            plist_t pause = plist_new_dict();
            plist_dict_set_item(pause, "rate", plist_new_uint(0));
            command(s,"SETRATEANCHORTIME",pause);
            const buffered_frame_t *frame;
            buffered_anchor_t a;
            assert(!buffered_session_front(s,&frame,&a) && a.valid && !a.rate && !frame);
            /* The grouped iPhone session paused and sent two flushes,
             * each followed by a 38-byte boundary before a new anchor. */
            if (i % 2) {
                flush_to(s, index & 0xffffff, 0xffffff00u + (index+2)*1024u);
                send_records(client,1);
                assert(buffered_session_pump(s,100) == BUFFERED_RECEIVED);
                assert(!buffered_session_front(s,&frame,&a) && !a.valid && !frame);
                index++;
            }
            uint32_t target = 0xffffff00u + (index+2)*1024u;
            flush_to(s, index & 0xffffff, target);
            send_records(client,2);
            assert(buffered_session_pump(s,100) == BUFFERED_RECEIVED);
            assert(!buffered_session_front(s,&frame,&a) && !a.valid && !frame);
            assert(!buffered_session_track(s,&track,&pos) && pos == -1);
            unsigned seconds = i%2 ? 1 : 7;
            buffered_session_progress(s,(uint32_t[]){0,44100*seconds,441000});
            anchor_at(s,target);
            frame = await_frame(s,index+2);
            putchar(frame->size >> 8);
            putchar(frame->size & 255);
            assert(fwrite(frame->payload,1,frame->size,stdout) == frame->size);
            buffered_session_pop(s);
            index += 3;
            buffered_session_written(s,1024);
            assert(buffered_session_view(s,&track,&pos,&art));
            assert(pos == (int32_t)seconds*1000+23 && !art.estimated);
            assert(art.version && !strcmp(track.title,"Test"));
        }
        /* Alternate orderly teardown with a disconnect inside a record. */
        if (round%2) assert(send(client,"\0",1,0) == 1);
        shutdown(client,SHUT_WR);
        enum buffered_io status = BUFFERED_WAIT;
        for (int n=0; n<10 && status<=BUFFERED_RECEIVED; ++n)
            status = buffered_session_pump(s,100);
        assert(status == (round%2 ? BUFFERED_TRUNCATED : BUFFERED_EOF));
        close(client);
        buffered_session_close(s);
    }
    assert(getchar() == EOF);
}

static void check_view(buffered_session_t *s, unsigned rate) {
    const char full[] = "minm\0\0\0\4Testastm\0\0\0\4\0\0\x27\x10";
    const char partial[] = "minm\0\0\0\4Test";
    const char next[] = "minm\0\0\0\4Next";
    const uint8_t jpeg[] = {0xff,0xd8,0xff,0,0xff,0xd9};
    const uint8_t png[] = {0x89,'P','N','G',13,10,26,10};
    music_art_t art = {0};
    audio_metadata_t track;
    int32_t pos;
    assert(buffered_session_metadata(s,full,sizeof(full)-1));
    buffered_session_coverart(s,jpeg,sizeof(jpeg));
    anchor(s);
    buffered_session_written(s, rate/2);
    assert(buffered_session_metadata(s,partial,sizeof(partial)-1));
    assert(buffered_session_view(s,&track,&pos,&art));
    assert(pos == 500 && art.estimated && track.duration_ms == 10000);
    assert(!art.copy && art.version);
    uint32_t revision = art.version;
    buffered_session_coverart(s,NULL,0);
    art.requested = revision;
    buffered_session_view(s,&track,&pos,&art);
    assert(!art.copy && !art.version);
    buffered_session_coverart(s,jpeg,sizeof(jpeg));
    buffered_session_progress(s,(uint32_t[]){100,0,100+rate*10});
    buffered_session_view(s,&track,&pos,&art);
    assert(!pos && !art.estimated && art.version == revision);
    assert(art.copy && art.size == sizeof(jpeg) && !strcmp(art.mime,"image/jpeg"));
    assert(!memcmp(art.copy,jpeg,sizeof(jpeg)));
    free(art.copy);
    buffered_session_coverart(s,png,sizeof(png));
    buffered_session_progress(s,(uint32_t[]){0,rate*7,rate*10});
    buffered_session_written(s,rate/4);
    plist_t pause = plist_new_dict();
    plist_dict_set_item(pause, "rate", plist_new_uint(0));
    command(s,"SETRATEANCHORTIME",pause);
    assert(!buffered_session_view(s,&track,&pos,&art));
    assert(pos == 7250 && !art.estimated && art.version != revision && !art.copy);
    art.requested = art.version;
    assert(!buffered_session_view(s,&track,&pos,&art));
    assert(pos == 7250 && art.copy && !strcmp(art.mime,"image/png"));
    free(art.copy);
    anchor(s);
    buffered_session_written(s,rate*5);
    assert(buffered_session_view(s,&track,&pos,&art));
    assert(pos == 10000);
    free(art.copy);
    buffered_session_coverart(s,jpeg,4u*1024*1024+1);
    buffered_session_view(s,&track,&pos,&art);
    assert(!art.copy && !art.version);
    buffered_session_coverart(s,jpeg,sizeof(jpeg));
    /* An iPhone that skips sends the picture just before the name. */
    assert(buffered_session_metadata(s,next,sizeof(next)-1));
    art.requested = 0;
    buffered_session_view(s,&track,&pos,&art);
    assert(art.version && !pos && art.estimated && !track.duration_ms);
#ifndef TEST_PLAYER     /* that one runs many times */
    /* And one from before that is not of this song. */
    usleep(2100000);
    assert(buffered_session_metadata(s,partial,sizeof(partial)-1));
    buffered_session_view(s,&track,&pos,&art);
    assert(!art.version && !art.copy && !strcmp(track.title,"Test"));
#endif
}

static int run_session(int argc, char **argv) {
    unsigned bit = 22;
#ifdef TEST_WORKER
    assert(argc == 2);
    bit = (unsigned)atoi(argv[1]);
    assert(bit >= 18 && bit <= 23);
#endif
#ifdef TEST_PLAYER
    int player = argc == 4;
    if (player) {
        assert(!strcmp(argv[1],"play") || !strcmp(argv[1],"play-flush") || !strcmp(argv[1],"levels"));
        bit = (unsigned)atoi(argv[2]);
        assert(bit >= 18 && bit <= 23);
    } else
#endif
    assert(argc == 2);
    char key[32];
    memset(key, 7, sizeof(key));
    plist_t req = plist_new_dict(), reply = NULL;
    plist_dict_set_item(req, "type", plist_new_uint(103));
    plist_dict_set_item(req, "streamConnectionID", plist_new_uint(123));
    plist_dict_set_item(req, "audioFormat", plist_new_uint(1u << bit));
#ifdef TEST_PLAYER
    if (player) plist_dict_set_item(req, "spf", plist_new_uint(atoi(argv[3])));
#elif defined(TEST_WORKER)
    plist_dict_set_item(req, "spf", plist_new_uint(bit < 22 ? 4096 : 1024));
#endif
    assert(!buffered_session_open(req,local,local,4,&reply) && !reply);
    plist_dict_set_item(req, "shk", plist_new_data(key,31));
    assert(!buffered_session_open(req,local,local,4,&reply) && !reply);
    plist_dict_set_item(req, "shk", plist_new_data(key,32));
    if (!strcmp(argv[1],"reliability")) {
        reliability(req);
        plist_free(req);
        return 0;
    }
    const uint8_t other[] = {127,0,0,2};
    buffered_session_t *s = buffered_session_open(req, local, other, 4, &reply);
    assert(s && reply);
    int client = connect_client(reply);
    assert(buffered_session_pump(s,100) == BUFFERED_WAIT);
    char c;
    assert(recv(client,&c,1,0) == 0);
    check_view(s,bit == 22 || bit < 20 ? 44100 : 48000);
    close(client);
    buffered_session_close(s);
    plist_free(reply);

    s = buffered_session_open(req, local, local, 4, &reply);
    plist_free(req);
    assert(s && reply && get(reply, "type") == 103 && get(reply, "audioBufferSize") > 65535);
    assert(buffered_session_id(s) == 123 && buffered_session_format(s) == (1u<<bit));
    assert(buffered_session_pump(s,0) == BUFFERED_WAIT);
    client = connect_client(reply);
    plist_free(reply);
    assert(buffered_session_pump(s,100) == BUFFERED_WAIT);
    const char title[] = "minm\0\0\0\4Test";
    assert(buffered_session_metadata(s,title,sizeof(title)-1));
    assert(!buffered_session_metadata(s,title,sizeof(title)-2));
    audio_metadata_t track;
    assert(!buffered_session_track(s,&track,NULL));
    assert(!strcmp(track.title,"Test"));
    int32_t position;
    uint32_t ticks[3];
    const char params[] = "volume: -10.0\r\nprogress:\t4294967295/44099/88199 \r\n";
    assert(!audio_progress_parse(params, 14, ticks));
    assert(audio_progress_parse(params, sizeof(params)-1, ticks) == 1);
    assert(ticks[0] == UINT32_MAX && ticks[1] == 44099 && ticks[2] == 88199);
    unsigned rate = bit == 22 || bit == 18 || bit == 19 ? 44100 : 48000;
    ticks[1] = rate-1;
    ticks[2] = 2*rate-1;
    buffered_session_progress(s, ticks);
    assert(buffered_session_metadata(s,title,sizeof(title)-1));
    buffered_session_track(s,&track,&position);
    assert(position == 1000 && track.duration_ms == 2000);
    const char next[] = "minm\0\0\0\4Next";
    assert(buffered_session_metadata(s,next,sizeof(next)-1));
    buffered_session_track(s,&track,&position);
    assert(position == -1 && !(track.fields & AUDIO_METADATA_DURATION));
    assert(buffered_session_metadata(s,title,sizeof(title)-1));
    const char *bad[] = {"progress: 1/2", "progress: 1/2/3x", "progress: -1/2/3",
                         "progress: 1/2/4294967296", "progress: 1/2/3\nprogress: 0/1/2"};
    for (size_t j=0; j<sizeof(bad)/sizeof(*bad); ++j)
        assert(audio_progress_parse(bad[j],strlen(bad[j]),ticks) == -1);
    const char nul[] = "progress: 0/1/2\0x";
    assert(audio_progress_parse(nul,sizeof(nul)-1,ticks) == -1);
    const uint32_t invalid[][3] = {{0,0,0},{1,0,100},{0,101,100},{0,100,0x80000000u}};
    for (size_t j=0; j<sizeof(invalid)/sizeof(*invalid); ++j) {
        buffered_session_progress(s,(uint32_t[]){0,0,rate});
        buffered_session_track(s,&track,&position);
        assert(position == 0 && track.duration_ms == 1000);
        buffered_session_progress(s,invalid[j]);
        buffered_session_track(s,&track,&position);
        assert(position == -1 && !(track.fields & AUDIO_METADATA_DURATION));
    }
    buffered_session_progress(s,(uint32_t[]){0,rate,2*rate});
    int flush = !strcmp(argv[1],"flush");
    if (flush) {
        anchor(s);
        flush_two(s, 1024);
        buffered_session_track(s,&track,&position);
        assert(position == -1);
    }
#ifdef TEST_WORKER
    anchor(s);
    test_worker(s,client);
    close(client);
    buffered_session_close(s);
    return 0;
#endif
    /* The entire half-second test item fits in the session queue. */
    uint8_t data[997];
    size_t size;
    enum buffered_io status = BUFFERED_WAIT;
    while ((size=fread(data,1,sizeof(data),stdin))) {
        assert(send(client,data,size,0) == (ssize_t)size);
        status = buffered_session_pump(s,100);
        if (status == BUFFERED_INVALID) break;
        assert(status == BUFFERED_WAIT || status == BUFFERED_RECEIVED);
    }
    shutdown(client,SHUT_WR);
    for (int i=0; i<100 && status<=BUFFERED_RECEIVED; i++) status=buffered_session_pump(s,100);
    close(client);
    assert(buffered_session_pump(s,0) == status);
    if (!strcmp(argv[1],"bad")) assert(status == BUFFERED_INVALID);
    else if (!strcmp(argv[1],"short")) assert(status == BUFFERED_TRUNCATED);
    else {
        assert(status == BUFFERED_EOF);
        const buffered_frame_t *frame;
        buffered_anchor_t a;
        assert(!buffered_session_front(s,&frame,&a) && !frame && !a.valid);
        anchor(s);
        assert(buffered_session_track(s,&track,NULL) && !strcmp(track.title,"Test"));
#ifdef TEST_PLAYER
        if (player) {
            play(s, bit, !strcmp(argv[1],"play-flush"), !strcmp(argv[1],"levels"));
            buffered_session_close(s);
            return 0;
        }
#endif
        uint32_t i = flush ? 2 : 0;
        while (buffered_session_front(s,&frame,&a) == 1) {
            assert(a.valid && a.rate && a.seconds == 42);
            assert(frame->sequence == ((0xfffffeu+i)&0xffffff));
            assert(frame->timestamp == 0xffffff00u+i*1024u && frame->ssrc == 456);
            putchar(frame->size >> 8);
            putchar(frame->size & 255);
            assert(fwrite(frame->payload,1,frame->size,stdout) == frame->size);
            buffered_session_pop(s);
            i++;
        }
        assert(i>3);
    }
    buffered_session_close(s);
    return 0;
}

#ifdef TEST_WORKER
#include <dirent.h>
static unsigned count_entries(const char *path) {
    DIR *dir = opendir(path);
    assert(dir);
    unsigned count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)))
        if (entry->d_name[0] != '.') count++;
    closedir(dir);
    return count;
}

static unsigned rss_kb(void) {
    FILE *f = fopen("/proc/self/status","r");
    assert(f);
    char line[256];
    unsigned rss = 0;
    while (fgets(line,sizeof line,f))
        if (sscanf(line,"VmRSS: %u",&rss)==1) break;
    fclose(f);
    assert(rss);
    return rss;
}
#endif

int main(int argc, char **argv) {
#ifdef TEST_WORKER
    if (argc == 2 && !strcmp(argv[1],"cycles")) {
        /* The installed receiver already has GStreamer loaded. Initialize
         * it before the Auto resource baseline, so a late switch does not
         * count the process-wide plugin registry as a per-session leak. */
        if (getenv("PROBE_AUTO_NATURAL")) {
            buffered_sink_t *warm = __real_buffered_sink_open_omx(44100,0,16);
            assert(warm);
            __real_buffered_sink_close(warm);
        }
        unsigned baseline = 0, fds = 0, tasks = 0, total = 0;
        for (unsigned i=0; ;i++) {
            int bit = getchar();
            if (bit == EOF) {
                assert(feof(stdin) && i >= 12 && i%6 == 0);
                fprintf(stderr,"PASS %u sessions, %u frames, RSS change %+d KiB\n",
                        i,total,(int)rss_kb()-(int)baseline);
                return 0;
            }
            assert(bit == 18+(int)(i%6));
            uint32_t size;
            assert(fread(&size,1,4,stdin)==4);
            wire_remaining = ntohl(size);
            assert(wire_remaining && wire_remaining <= 8*1024*1024);
            char format[4];
            snprintf(format,sizeof format,"%d",bit);
            char *args[] = {argv[0],format,NULL};
            force_startup = i == 11 && getenv("PROBE_AUTO_RECONNECT");
            assert(!run_session(2,args));
            if (force_startup) assert(omx_tries == 1 && omx_frames == written);
            total += written;
            usleep(100000);
            unsigned rss = rss_kb(), open = count_entries("/proc/self/fd");
            unsigned threads = count_entries("/proc/self/task");
            fprintf(stderr,"session %u bit %d RSS %u KiB fds %u threads %u\n",i+1,bit,rss,open,threads);
            /* OpenMAX can leave idle GStreamer pool threads briefly alive.
             * Give those threads time to exit before comparing cycles. Keep
             * the immediate snapshot and require the original steady counts. */
            if (i%6 == 5 && getenv("PROBE_AUTO_NATURAL")) {
                unsigned wait = 0;
                while (threads > 2 && wait < 200) {
                    usleep(100000);
                    ++wait;
                    threads = count_entries("/proc/self/task");
                }
                rss = rss_kb();
                open = count_entries("/proc/self/fd");
                fprintf(stderr,"Auto idle after %u ms: RSS %u KiB fds %u threads %u\n",
                        100*(wait+1),rss,open,threads);
                assert(threads <= 2);
            }
            if (i==5) { baseline=rss; fds=open; tasks=threads; }
            if (i>5 && i%6==5) {
                assert(open==fds && threads==tasks);
                assert(rss<=baseline+2048);
            }
        }
    }
#endif
    return run_session(argc,argv);
}
