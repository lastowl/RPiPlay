/* Included only by the opt-in, silent LG worker test. Use private sockets
 * to exercise the PTP receive thread without claiming the system ports. */
#include "buffered_worker.h"
#include "buffered_sink.h"
#include "buffered_player.h"
#include "video_renderer_webos.h"
#include "../../lib/ptp.c"

static unsigned written, flushes, skipped, played, closes, before_stall;
static unsigned inject_stall, late_trim, inject_disconnect, inject_outage;
static uint64_t disconnected_at, hold_until;
static unsigned delayed_writes, probe_buffer;
static unsigned seek_outage, seek_frames, resumed_frames;
static unsigned primary, secondary, returned;
static int force_startup;
static const char *auto_stall;
static unsigned omx_tries, omx_frames, recovered_frames;
static buffered_sink_t *fallback;
buffered_sink_t *__real_buffered_sink_open_omx(unsigned,int,unsigned);
buffered_sink_t *__wrap_buffered_sink_open_omx(unsigned rate,int wide,unsigned bits) {
    if (getenv("PROBE_AUTO_NATURAL")) {
        assert(!auto_stall && !omx_tries);
        ++omx_tries;
        fallback = __real_buffered_sink_open_omx(rate,wide,bits);
        return fallback;
    }
    if (!auto_stall) return __real_buffered_sink_open_omx(rate,wide,bits);
    assert(closes == 1 && !omx_tries);
    if (!strcmp(auto_stall,"startup")) assert(!written);
    else assert(resumed_frames == 4978);
    ++omx_tries;
    if (!strcmp(auto_stall,"missing")) return NULL;
    fallback = __real_buffered_sink_open_omx(rate,wide,bits);
    return fallback;
}
void __real_buffered_sink_close(buffered_sink_t *);
void __wrap_buffered_sink_close(buffered_sink_t *sink) {
    if (sink == fallback) fallback = NULL;
    closes++;
    __real_buffered_sink_close(sink);
}
static uint64_t last_write_ns, max_gap_ns, latest_latency;
buffered_playout_t __real_buffered_player_read(buffered_player_t *,const buffered_anchor_t *,uint64_t,uint64_t,void *,size_t);
buffered_playout_t __wrap_buffered_player_read(buffered_player_t *p,const buffered_anchor_t *anchor,uint64_t generation,uint64_t now,void *pcm,size_t n) {
    uint64_t id = anchor->timeline_id;
    buffered_playout_t r = __real_buffered_player_read(p,anchor,generation,now,pcm,n);
    if (r.dropped && skipped < 10000)
        fprintf(stderr,"trim %u at %llu us, latency %llu us\n",(unsigned)r.dropped,
                (unsigned long long)(now/1000),(unsigned long long)(latest_latency/1000));
    if (getenv("PROBE_REQUIRE_OMX") && anchor->seconds == 45 && r.frames) {
        assert(anchor->rtp_time == 0xffffff00u + seek_frames);
        resumed_frames += r.frames;
    }
    if (getenv("PROBE_PAUSE_RESUME") && r.frames &&
        ((id == 12 && anchor->seconds == 50) || (id == 13 && anchor->seconds == 60))) {
        assert(anchor->rtp_time == 0xffffff00u + seek_frames);
        resumed_frames += r.frames;
    }
    if (seek_outage && disconnected_at && r.frames) {
        assert(anchor->seconds == 45 && anchor->rtp_time == 0xffffff00u + seek_frames);
        resumed_frames += r.frames;
    }
    if (written) late_trim += r.dropped;
    skipped += r.dropped;
    played += r.frames;
    if (id == 13) secondary += r.frames;
    else if (secondary) returned += r.frames;
    else primary += r.frames;
    return r;
}
static uint64_t peak_latency;
int __real_buffered_sink_write(buffered_sink_t *, const int16_t *, size_t);
int __real_buffered_sink_write_s32(buffered_sink_t *,const int32_t *,size_t);
static unsigned wide_written;
int __real_buffered_sink_flush(buffered_sink_t *);
int __real_buffered_sink_poll(buffered_sink_t *,size_t *,uint64_t *);
int __wrap_buffered_sink_poll(buffered_sink_t *sink,size_t *n,uint64_t *latency) {
    int rc = __real_buffered_sink_poll(sink,n,latency);
    if ((force_startup || (auto_stall && !strcmp(auto_stall,"startup"))) && !closes) {
        *n = *latency = 0;
        return 0;
    }
    if (rc == 1) {
        latest_latency = *latency;
        if (*latency > peak_latency) peak_latency = *latency;
    }
    /* Simulate the observed LG stall after exactly one target buffer
     * following Play. The Pulse mainloop and both clocks remain live. */
    if (auto_stall && !closes && rc == 1 && resumed_frames) {
        assert(resumed_frames <= 4978);
        if (*n > 4978 - resumed_frames) *n = 4978 - resumed_frames;
    }
    if (auto_stall && sink == fallback && omx_frames >= 24000 &&
        !strcmp(auto_stall,"failback")) return -1;
    /* Model the observed long gaps between writes. Continue servicing
     * Pulse and PTP while the worker sees no available capacity. */
    if (probe_buffer && rc == 1 && *n && written) {
        uint64_t now = monotonic_ns();
        if (!hold_until && delayed_writes < 3 && written >= (delayed_writes+1)*44100u) {
            hold_until = last_write_ns + 200000000ULL;
            delayed_writes++;
        }
        if (now < hold_until) *n = 0;
        else hold_until = 0;
    }
    /* Reproduce the LG's full stream followed by unready replacements.
     * Keep servicing the real server without interrupting other clients. */
    if (inject_outage && rc >= 0 && written >= 24000) {
        if (!disconnected_at) {
            disconnected_at = monotonic_ns();
            before_stall = written;
        }
        if (monotonic_ns()-disconnected_at < (seek_outage ? 11000000000ULL : 8000000000ULL)) {
            *n = *latency = 0;
            return closes ? 0 : rc;
        }
    }
    /* Lose just the test stream, then suppress readiness while the
     * real replacement services its PulseAudio mainloop. */
    if (inject_disconnect && rc >= 0 && written >= 24000) {
        if (!closes && rc == 1) {
            before_stall = written;
            disconnected_at = monotonic_ns();
            return -1;
        }
        if (disconnected_at && monotonic_ns()-disconnected_at < 1800000000ULL) {
            *n = *latency = 0;
            return 0;
        }
    }
    if (written >= 24000 && closes < inject_stall) {
        before_stall = written;
        *n = 0;
    }
    return rc;
}
static void record_write(size_t n) {
    uint64_t now = monotonic_ns();
    if (last_write_ns && now-last_write_ns > max_gap_ns) max_gap_ns = now-last_write_ns;
    last_write_ns = now;
    if (closes) recovered_frames += n;
    if (written < 24000 && written+n >= 24000 && getenv("PROBE_ROUTE")) {
        /* This LG's pcm_output is backed by hw:0,6. Sample once in playback. */
        FILE *status = fopen("/proc/asound/card0/pcm6p/sub0/status","r");
        char state[80];
        if (status && fgets(state,sizeof(state),status))
            fprintf(stderr,"hardware %s",state);
        else fprintf(stderr,"hardware state unavailable\n");
        if (status) fclose(status);
    }
    written += n;
}
int __wrap_buffered_sink_write(buffered_sink_t *sink,const int16_t *pcm,size_t n) {
    static const int16_t silence[2048] = {0};
    (void)pcm;
    if (n > 1024) return -1;
    int rc = __real_buffered_sink_write(sink,silence,n);
    if (!rc) {
        record_write(n);
        if (sink == fallback) omx_frames += n;
    }
    return rc;
}
int __wrap_buffered_sink_write_s32(buffered_sink_t *sink,const int32_t *pcm,size_t n) {
    static const int32_t silence[2048] = {0};
    (void)pcm;
    if (n > 1024) return -1;
    int rc = __real_buffered_sink_write_s32(sink,silence,n);
    if (!rc) {
        record_write(n);
        wide_written += n;
        if (sink == fallback) omx_frames += n;
    }
    return rc;
}
int __wrap_buffered_sink_flush(buffered_sink_t *sink) {
    int rc = __real_buffered_sink_flush(sink);
    if (!rc) flushes++;
    return rc;
}
int webos_music_start(video_renderer_t *v, buffered_session_t *s) { abort(); }
void webos_music_stop(video_renderer_t *v, buffered_session_t *s) { abort(); }

static int udp(struct sockaddr_in *a) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    a->sin_family = AF_INET;
    if (!a->sin_addr.s_addr) a->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(*a);
    assert(fd >= 0 && !bind(fd,(struct sockaddr *)a,len));
    assert(!getsockname(fd,(struct sockaddr *)a,&len));
    return fd;
}

/* The receiver owns the read socket. Feed concurrently so the sender
 * experiences TCP backpressure when the bounded compressed queue fills. */
static unsigned wire_remaining;
static void *send_stream(void *arg) {
    int client = *(int *)arg;
    uint8_t data[16384];
    size_t n;
    int framed = wire_remaining != 0;
    while (!framed || wire_remaining) {
        size_t want = framed && wire_remaining < sizeof(data) ? wire_remaining : sizeof(data);
        n = fread(data,1,want,stdin);
        if (!n) break;
        if (framed) wire_remaining -= n;
        size_t sent = 0;
        while (sent < n) {
            ssize_t rc = send(client,data+sent,n-sent,0);
            if (rc < 0 && errno == EINTR) continue;
            assert(rc > 0);
            sent += (size_t)rc;
        }
    }
    assert(!wire_remaining && !ferror(stdin) && !shutdown(client,SHUT_WR));
    return NULL;
}

static void test_worker(buffered_session_t *s, int client) {
    written = flushes = skipped = played = closes = before_stall = wide_written = 0;
    primary = secondary = returned = late_trim = 0;
    last_write_ns = max_gap_ns = latest_latency = peak_latency = 0;
    struct sockaddr_in event = {0}, general = {0}, src = {0};
    ptp_t *p = calloc(1,sizeof(*p));
    logger_t *logger = logger_init();
    p->logger = logger;
    p->fd_event = udp(&event);
    p->fdg = udp(&general);
    p->peer.length = 4;
    memcpy(p->peer.bytes,&event.sin_addr,4);
    p->running = 1;
    assert(!pthread_mutex_init(&p->lock,NULL));
    assert(!pthread_create(&p->thread,NULL,ptp_thread,p));
    int fd = udp(&src);
    int handover = getenv("PROBE_HANDOVER") != NULL;
    int pause_resume = getenv("PROBE_PAUSE_RESUME") != NULL;
    int relock = getenv("PROBE_RELOCK") != NULL;
    int stale = 0, losses = 0;
    struct sockaddr_in other = {0};
    other.sin_addr.s_addr = htonl(0x7f000002);
    int fd2 = handover ? udp(&other) : -1;
    assert(!buffered_worker_start(NULL,s,NULL));
    const char *faults = getenv("PROBE_STALL");
    inject_stall = faults ? (unsigned)atoi(faults) : 0;
    assert(inject_stall <= 2);
    inject_disconnect = getenv("PROBE_DISCONNECT") != NULL;
    inject_outage = getenv("PROBE_OUTAGE") != NULL;
    disconnected_at = 0;
    seek_outage = getenv("PROBE_SEEK_OUTAGE") != NULL;
    unsigned sample_rate = (buffered_session_format(s) & ((3u<<18) | (1u<<22))) ? 44100 : 48000;
    unsigned spf = buffered_session_spf(s);
    seek_frames = (5u*sample_rate / spf)*spf;
    resumed_frames = 0;
    auto_stall = getenv("PROBE_AUTO_STALL");
    omx_tries = omx_frames = recovered_frames = 0;
    probe_buffer = getenv("PROBE_FORCE_GAPS") != NULL;
    delayed_writes = hold_until = 0;
    void *worker = buffered_worker_start(NULL,s,p);
    assert(worker && !buffered_worker_start(NULL,s,p));
    pthread_t sender;
    assert(!pthread_create(&sender,NULL,send_stream,&client));
    uint64_t start = monotonic_ns(), now;
    assert(!ptp_now(p,12,&now));
    const char *duration = getenv("PROBE_SECONDS");
    unsigned extra = duration ? (unsigned)atoi(duration) : 0;
    assert(extra <= 90);
    for (unsigned i=1; i<=6 || monotonic_ns()-start < 1000000000ULL*extra; ++i) {
        if (pause_resume && i == 36) {
            plist_t pause = plist_new_dict();
            plist_dict_set_item(pause,"rate",plist_new_uint(0));
            command(s,"SETRATEANCHORTIME",pause);
        }
        if (pause_resume && i == 38)
            flush_to(s, seek_frames/spf - 2, 0xffffff00u + seek_frames);
        if (pause_resume && i == 86)
            anchor_clock(s,0xffffff00u + seek_frames,handover ? 13 : 12,handover ? 60 : 50);
        if (!pause_resume && (seek_outage || (getenv("PROBE_REQUIRE_OMX") && !handover)) && i == 36) {
            /* Packet zero starts at sequence 0xfffffe. Move the 3 s
             * clock position to a packet boundary near 5 s of media. */
            uint32_t target = 0xffffff00u + seek_frames;
            flush_to(s, seek_frames/spf - 2, target);
            anchor_clock(s,target,12,45);
            fprintf(stderr,"seek target_frames=%u\n",seek_frames);
        }
        if (handover && i == 10) {
            assert(!ptp_now(p,13,&now));
            { ptp_address_t a = {{0}, 4};
              memcpy(a.bytes,&other.sin_addr,4); ptp_set_peers(p,&a,1); }
        }
        if (handover && i == 22) {
            assert(ptp_now(p,13,&now));
            anchor_clock(s,0xffffff00u,13,52);
        }
        /* For a grouped pause, stay on clock 13 until three seconds
         * after Play. Preserve the new RTP position when leaving. */
        if (handover && i == (pause_resume ? 116 : 38)) {
            assert(ptp_now(p,12,&now));
            if (pause_resume) anchor_clock(s,0xffffff00u + seek_frames,12,50);
            else anchor(s);
            ptp_set_peers(p,NULL,0);
            assert(!ptp_now(p,13,&now));
        }
        if (relock && i > 20) {
            int missing = !ptp_now(p,12,&now);
            if (missing && !stale) losses++;
            stale = missing;
        }
        for (int j=0; j<=handover; ++j) {
            int source = j ? fd2 : fd;
            uint8_t msg[44] = {0,2,0,44,0,0,2};
            msg[27] = 12+j;
            msg[29] = 1;
            msg[30] = i >> 8;
            msg[31] = i;
            uint64_t t = 400000000ULL + monotonic_ns()-start;
            uint32_t ns = htonl(t % 1000000000ULL);
            assert(sendto(source,msg,44,0,(struct sockaddr *)&event,sizeof(event)) == 44);
            msg[0] = 8;
            msg[6] = 0;
            /* Same sender and anchor throughout two changes of master. */
            unsigned shift = relock && i >= 21 && i < 65 ? 90 : 0;
            msg[39] = 41 + 10*j + t/1000000000ULL + shift;
            memcpy(msg+40,&ns,4);
            assert(sendto(source,msg,44,0,(struct sockaddr *)&general,sizeof(general)) == 44);
        }
        usleep(i < 6 ? 10000 : 100000);
    }
    assert(ptp_now(p,12,&now) && !ptp_now(p,13,&now));
    close(fd);
    if (fd2 >= 0) close(fd2);
    usleep(1700000);
    plist_t pause = plist_new_dict();
    plist_dict_set_item(pause,"rate",plist_new_uint(0));
    command(s,"SETRATEANCHORTIME",pause);
    usleep(100000);
    assert(!pthread_join(sender,NULL));
    buffered_worker_stop(worker);
    ptp_stop(p);
    logger_destroy(logger);
    fprintf(stderr,"Silent sink: %u frames, peak reported latency %llu us, %u flushes\n",
            written,(unsigned long long)(peak_latency/1000),flushes);
    fprintf(stderr,"content frames %u dropped %u\n",played,skipped);
    int wide = (buffered_session_format(s) & ((1u<<19) | (1u<<21))) != 0;
    assert(written == played && wide_written == (wide ? written : 0));
    fprintf(stderr,"max write gap %llu us\n",(unsigned long long)(max_gap_ns/1000));
    unsigned rate = sample_rate;
    assert(peak_latency);
    if (relock) {
        fprintf(stderr,"PTP losses=%d late_trim=%u\n",losses,late_trim);
        assert(losses == 2 && flushes == 1 && !late_trim);
        assert(closes == 1 && played >= extra*rate && max_gap_ns < 200000000ULL);
    }
    if (getenv("PROBE_AUTO_NATURAL") && omx_tries) {
        fprintf(stderr,"Auto recovery after stall: omx=%u recovered=%u trims=%u closes=%u\n",
                omx_frames,recovered_frames,late_trim,closes);
        assert(omx_tries == 1 && closes >= 2 && recovered_frames >= rate);
        assert(primary && secondary && returned && flushes == 1);
        return;
    }
    if (auto_stall) {
        int manual = !strcmp(auto_stall,"manual");
        int missing = !strcmp(auto_stall,"missing");
        int failback = !strcmp(auto_stall,"failback");
        fprintf(stderr,"recovery %s omx_attempts=%u omx_frames=%u recovered=%u closes=%u\n",
                auto_stall,omx_tries,omx_frames,recovered_frames,closes);
        if (!strcmp(auto_stall,"startup")) {
            assert(omx_tries == 1 && closes == 2 && flushes == 2);
            assert(omx_frames == written && resumed_frames > 5*rate);
            assert(primary && secondary && returned > rate);
            return;
        }
        assert(omx_tries == !manual && flushes == 2 && closes == 2 + failback);
        assert(recovered_frames > 4*rate && resumed_frames == 4978 + recovered_frames);
        assert(primary && secondary && returned > rate && late_trim > rate);
        if (manual || missing) assert(!omx_frames);
        else if (failback) assert(omx_frames >= 24000 && recovered_frames > omx_frames + rate);
        else assert(omx_frames == recovered_frames);
        return;
    }
    if (handover) {
        fprintf(stderr,"Handover frames %u -> %u -> %u\n",primary,secondary,returned);
        assert(closes == 1 && primary > rate/2 && secondary > rate && returned > rate);
        if (pause_resume) {
            assert(resumed_frames > returned + 2*rate);
        } else {
            assert(played >= extra*rate);
            fprintf(stderr,"trimmed after startup %u frames\n",late_trim);
            assert(skipped < 1024);
            assert(!late_trim);
            assert(flushes == 1);
            return;
        }
    }
    if (pause_resume) {
        fprintf(stderr,"post-pause frames=%u closes=%u\n",resumed_frames,closes);
        assert(flushes == 2 && closes == 1 && resumed_frames > 5*rate);
        assert(played > resumed_frames + rate && max_gap_ns >= 4500000000ULL);
        return;
    }
    if (getenv("PROBE_REQUIRE_OMX")) {
        fprintf(stderr,"OpenMAX post-seek frames=%u\n",resumed_frames);
        assert(flushes == 2 && closes == 1 && resumed_frames > rate);
        assert(peak_latency <= 125000000 && played >= extra*rate);
        return;
    }
    assert(flushes == 1);
    if (probe_buffer) {
        assert(delayed_writes == 3 && closes == 1 && max_gap_ns >= 200000000ULL);
        assert(played + skipped >= extra*rate);
        fprintf(stderr,"buffer comparison holds=%u late_trim=%u\n",delayed_writes,late_trim);
    } else if (inject_outage) {
        assert(disconnected_at && before_stall && closes == 3);
        assert(written > before_stall + rate);
        if (seek_outage) {
            fprintf(stderr,"resumed frames=%u late_trim=%u\n",resumed_frames,late_trim);
            assert(max_gap_ns >= 11000000000ULL && max_gap_ns < 12000000000ULL);
            assert(resumed_frames == written-before_stall && resumed_frames > 2*rate);
            assert(late_trim > 8*rate && late_trim < 10*rate);
            assert(resumed_frames + late_trim >= (extra-3)*rate);
        } else {
            assert(max_gap_ns >= 8000000000ULL && max_gap_ns < 9000000000ULL);
            assert(played + skipped >= extra*rate);
            assert(late_trim > 7*rate && late_trim < 9*rate);
        }
    } else if (inject_disconnect) {
        assert(disconnected_at && closes == 2 && before_stall && written > before_stall + rate);
        assert(max_gap_ns >= 1800000000ULL && max_gap_ns < 3000000000ULL);
        assert(skipped > rate && skipped < 3*rate && played + skipped >= extra*rate);
    } else if (inject_stall) {
        assert(closes == 1 + inject_stall && before_stall && written > before_stall + rate);
        assert(skipped > inject_stall * rate && skipped < (inject_stall+2) * rate);
        assert(played + skipped >= extra * rate);
    } else {
        if (extra) assert(played >= extra * rate);
        assert(played > 40000 && skipped < 1024 && closes == 1);
    }
}
