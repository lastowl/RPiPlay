/* Two encrypted type 103 TCP sessions, one real playback worker at a time.
 * Borrow the loopback sender and binary plist control helpers. */
#define main session_test_main
#include "live_audio.h"
#include "buffered_session.c"
#undef main
#include "buffered_worker.h"
#include "buffered_sink.h"
#include "buffered_decode.h"
#include "video_renderer_webos.h"
#include <stdatomic.h>

/* Capture the exact worker output instead of opening a speaker. */
struct buffered_sink { unsigned rate; };
static struct buffered_sink sink;
static atomic_int fail_flush;
static atomic_int writes, closes, flushes, fail_poll, refuse_open, recovered, allow_timing, reopened;
buffered_sink_t *buffered_sink_open(unsigned rate) {
    assert(!sink.rate);
    if (refuse_open) { --refuse_open; return NULL; }
    sink.rate = rate;
    return &sink;
}
int buffered_sink_poll(buffered_sink_t *s, size_t *capacity, uint64_t *latency) {
    if (atomic_exchange(&fail_poll,0)) return -1;
    if (closes == 1) reopened = 1;
    if (closes == 3 && !allow_timing) {
        recovered = 1;
        *capacity = 0;
        *latency = 0;
        return 0;
    }
    *capacity = 1024;
    *latency = 0;
    return 1;
}
int buffered_sink_write(buffered_sink_t *s, const int16_t *pcm, size_t n) {
    assert(n == 352 && s->rate == (writes ? 48000 : 44100));
    assert(fwrite(pcm, 4, n, stdout) == n);
    writes++;
    return 0;
}
int buffered_sink_flush(buffered_sink_t *s) {
    flushes++;
    return atomic_exchange(&fail_flush,0) ? -1 : 0;
}
void buffered_sink_close(buffered_sink_t *s) {
    assert(s->rate);
    s->rate = 0;
    closes++;
}

/* Fixed test clocks, no external time source. */
struct ptp_s { unsigned id; };
int ptp_now(ptp_t *p, uint64_t id, uint64_t *ns) {
    assert(p->id == id);
    *ns = UINT64_C(42000000000);
    return 1;
}
int ptp_media_now(ptp_t *p, uint64_t id, uint64_t anchor, uint64_t *ns) {
    assert(anchor == 42);
    return ptp_now(p,id,ns);
}

/* The fixture uses only 16-bit ALAC and does not start a webOS UI. */
buffered_sink_t *buffered_sink_open_s32(unsigned rate) { abort(); }
int buffered_sink_write_s32(buffered_sink_t *s, const int32_t *p, size_t n) { abort(); }
int webos_music_start(video_renderer_t *r, buffered_session_t *s) { abort(); }
void webos_music_stop(video_renderer_t *r, buffered_session_t *s) { abort(); }
buffered_decoder_t *buffered_decoder_new(enum buffered_codec c, unsigned rate, unsigned n) { abort(); }
void buffered_decoder_free(buffered_decoder_t *d) { assert(!d); }
int buffered_decoder_reset(buffered_decoder_t *d) { abort(); }
live_audio_t *live_audio_new(unsigned number, unsigned spf, unsigned rate) { abort(); }
void live_audio_free(live_audio_t *a) { assert(!a); }
void live_audio_reset(live_audio_t *a) { abort(); }
unsigned live_audio_delay(const live_audio_t *a) { abort(); }
int live_audio_decode(live_audio_t *a, const uint8_t *p, size_t n, int16_t *out, size_t cap) { abort(); }
int live_audio_decode_s32(live_audio_t *a, const uint8_t *p, size_t n, int32_t *out, size_t cap) { abort(); }
unsigned buffered_decoder_delay(const buffered_decoder_t *d) { abort(); }
int buffered_decoder_decode(buffered_decoder_t *d, const uint8_t *p, size_t n, int16_t *out, size_t cap) { abort(); }

static buffered_session_t *open_stream(unsigned id, unsigned bit, int *fd) {
    char key[32];
    memset(key,id,sizeof(key));
    plist_t req = plist_new_dict(), reply = NULL;
    plist_dict_set_item(req,"type",plist_new_uint(103));
    plist_dict_set_item(req,"streamConnectionID",plist_new_uint(id));
    plist_dict_set_item(req,"audioFormat",plist_new_uint(1u << bit));
    plist_dict_set_item(req,"spf",plist_new_uint(352));
    plist_dict_set_item(req,"shk",plist_new_data(key,32));
    buffered_session_t *s = buffered_session_open(req,local,local,4,&reply);
    assert(s && reply && buffered_session_id(s) == id);
    *fd = connect_client(reply);
    anchor_clock(s,0xffffff00u,id,42);
    plist_free(req);
    plist_free(reply);
    return s;
}

static void await_count(atomic_int *counter, int target) {
    for (int i=0; i<1000 && atomic_load(counter)<target; i++) usleep(2000);
    assert(atomic_load(counter) == target);
}

/* The clock stands still 100 ms before the frame is due. Only a measured
 * output delay of as much lets the worker hand it over now. */
static int check_output_delay(int expected) {
    ptp_t clock = {12};
    int fd;
    buffered_session_t *s = open_stream(clock.id,18,&fd);
    anchor_clock(s,0xffffff00u-4410,clock.id,42);
    void *worker = buffered_worker_start(NULL,s,&clock);
    assert(worker);
    send_records(fd,1);
    if (expected) await_count(&writes,1);
    else usleep(300000);
    buffered_worker_stop(worker);
    assert(writes == expected);
    close(fd);
    buffered_session_close(s);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2) return check_output_delay(atoi(argv[1]));
    ptp_t first = {12}, second = {13};
    int a, b;
    buffered_session_t *one = open_stream(first.id,18,&a);
    void *owner = buffered_worker_start(NULL,one,&first);
    assert(owner && !buffered_session_can_replace(one));
    buffered_session_t *two = open_stream(second.id,20,&b);
    assert(!buffered_worker_start(NULL,two,&second));
    close(b);
    buffered_session_close(two);
    /* The active stream should survive a transport error and a refused
     * first reconnect without a new session or a lost frame. */
    refuse_open = 1;
    fail_poll = 1;
    await_count(&reopened,1);
    assert(!refuse_open && closes == 1 && !buffered_session_can_replace(one));
    /* The rejected setup must leave the original stream playable. */
    send_records(a,1);
    await_count(&writes,1);
    /* The same clock with a new RTP position is a genuine change. */
    anchor_clock(one,0xffffff00u+44100,first.id,42);
    await_count(&flushes,1);
    assert(send(a,"\0",1,0) == 1);
    close(a);
    await_count(&closes,2);
    /* Media failed but the first RTSP connection has not closed yet.
     * The worker releases ownership just after closing the sink. */
    two = open_stream(second.id,20,&b);
    for (int i=0; i<50 && !buffered_session_can_replace(one); i++) usleep(2000);
    assert(buffered_session_can_replace(one));
    void *replacement = buffered_worker_start(NULL,two,&second);
    assert(replacement);
    buffered_worker_stop(owner);
    buffered_session_close(one);

    /* A separate replacement starts on its first attempt but takes
     * longer to report timing. No retry cooldown is active here. */
    fail_poll = 1;
    await_count(&recovered,1);
    assert(closes == 3 && !buffered_session_can_replace(two));

    /* The first connection's late teardown cannot release the new route. */
    one = open_stream(first.id,18,&a);
    assert(!buffered_worker_start(NULL,one,&first));
    close(a);
    buffered_session_close(one);
    /* A clean media FIN during pause must retain the unplayed frame.
     * Resume, drain the sink and release without waiting for TEARDOWN. */
    plist_t pause = plist_new_dict();
    plist_dict_set_item(pause,"rate",plist_new_uint(0));
    command(two,"SETRATEANCHORTIME",pause);
    send_records(b,1);
    close(b);
    usleep(1200000);
    assert(writes == 1 && closes == 3 && !buffered_session_can_replace(two));
    anchor_clock(two,0xffffff00u,second.id,42);
    /* A reconnect taking longer than the normal 1.5 s full-buffer
     * deadline must keep polling while the stream is still connecting. */
    usleep(1800000);
    assert(closes == 3 && writes == 1);
    allow_timing = 1;
    await_count(&writes,2);
    await_count(&closes,4);
    buffered_worker_stop(replacement);
    assert(closes == 4 && buffered_session_can_replace(two));
    buffered_session_close(two);

    /* If neither reconnect works, release the route for another sender
     * without waiting indefinitely or spinning on opens. */
    one = open_stream(first.id,18,&a);
    owner = buffered_worker_start(NULL,one,&first);
    assert(owner);
    refuse_open = 2;
    fail_poll = 1;
    for (int i=0; i<1000 && !buffered_session_can_replace(one); i++) usleep(2000);
    assert(buffered_session_can_replace(one) && !refuse_open && closes == 5);
    two = open_stream(second.id,20,&b);
    replacement = buffered_worker_start(NULL,two,&second);
    assert(replacement);
    buffered_worker_stop(owner);
    buffered_worker_stop(replacement);
    assert(closes == 6);
    close(a);
    close(b);
    buffered_session_close(one);
    buffered_session_close(two);

    /* A rejected seek flush invalidates the device handle. Keep the
     * session and play only the second packet on a fresh output. */
    ptp_t third = {14};
    buffered_session_t *three = open_stream(third.id,20,&a);
    owner = buffered_worker_start(NULL,three,&third);
    assert(owner);
    send_records(a,1);
    await_count(&writes,3);
    fail_flush = 1;
    flush_to(three,0xffffff,0xffffff00u+352);
    anchor_clock(three,0xffffff00u+352,third.id,42);
    await_count(&closes,7);
    assert(!fail_flush && !buffered_session_can_replace(three));
    send_records(a,1);
    await_count(&writes,4);
    buffered_worker_stop(owner);
    assert(closes == 8);
    close(a);
    buffered_session_close(three);
    return 0;
}
