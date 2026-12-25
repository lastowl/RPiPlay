#include "buffered_worker.h"
#include "buffered_sink.h"
#include "audio_delay.h"
#ifdef RPIPLAY_OMX_AUDIO
#include "audio_backend.h"
#include "audio_profile.h"
#ifdef RPIPLAY_WEBOS
#include "mirror_test.h"
#endif
#endif
#include "buffered_player.h"
#include "video_renderer_webos.h"
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    buffered_session_t *session;
    ptp_t *clock;
    video_renderer_t *video;
    buffered_sink_t *sink;
    buffered_player_t *player;
    pthread_t thread;
    int stop, omx, auto_recovery;
    const char *choice;         /* audio output setting */
} worker_t;

/* One TV audio route. Never mix concurrent type 103 connections. */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int busy;

/* Only the worker that acquired the route can relinquish it. A failed
 * worker may exit well before its control connection receives TEARDOWN.
 * Joining that old thread must never release a newer sender's route. */
static void release_route(void) {
    pthread_mutex_lock(&lock);
    busy = 0;
    pthread_mutex_unlock(&lock);
}

typedef struct {
    unsigned long long written, dropped, flushes, skipped, repeated;
    uint64_t last_write, next_flush_log;
    int stalled;
} playback_stats_t;

static uint64_t elapsed_ms(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return 0;
    return (uint64_t)t.tv_sec*1000 + t.tv_nsec/1000000;
}

static void report(const playback_stats_t *stats, const char *event) {
    fprintf(stderr, "[buffered] %s written=%llu dropped=%llu flushes=%llu\n",
            event, stats->written, stats->dropped, stats->flushes);
}

static int stopping(worker_t *w) {
    pthread_mutex_lock(&lock);
    int stop = w->stop;
    pthread_mutex_unlock(&lock);
    return stop;
}

/* Luna launch can wait several seconds. Keep it off the audio thread. */
static void *show_music(void *arg) {
    worker_t *w = arg;
    if (!stopping(w)) webos_music_start(w->video, w->session);
    return NULL;
}

static buffered_sink_t *open_output(buffered_player_t *player) {
    unsigned rate = buffered_player_rate(player);
    return buffered_player_s32(player) ? buffered_sink_open_s32(rate) : buffered_sink_open(rate);
}

#ifdef RPIPLAY_OMX_AUDIO
static buffered_sink_t *open_omx(buffered_player_t *player, unsigned bits) {
    buffered_sink_t *sink = buffered_sink_open_omx(buffered_player_rate(player),
                                                   buffered_player_s32(player), bits);
    size_t space;
    uint64_t latency;
    if (sink && buffered_sink_poll(sink, &space, &latency) != 1) {
        buffered_sink_close(sink);
        return NULL;
    }
    return sink;
}
#endif

static void *run(void *arg) {
    worker_t *w = arg;
    union { int16_t s16[2050]; int32_t s32[2050]; } pcm;  /* and one repeated frame */
    int wide = buffered_player_s32(w->player);
    unsigned rate = buffered_player_rate(w->player);
    int queued = 0, launching = 0, connecting = 0;
    uint64_t reconnect_at = 0;
#ifdef TEST_WORKER
    uint64_t reported_block = 0;
#endif
    pthread_t ui;
    uint64_t generation = 0, next = 0, blocked_since = 0, retry_after = 0;
    uint64_t confirm_ms = 0;
    buffered_slew_t slew = {0};
    uint64_t late_ms = 0;
    int late = 0;
    uint64_t drain_until = 0, last_reopen = 0, observed = 0, observed_ms = 0;
    buffered_anchor_t previous = {0};
    buffered_relock_t relock = {0};
    const char *test = getenv("RPIPLAY_RELOCK_TEST");
    int recover = test && test[0] == '1' && !test[1];
    uint64_t trim = audio_delay_trim_ns();
    playback_stats_t stats = {.last_write = elapsed_ms()};
    const char *end = "stopped";
    while (!stopping(w)) {
        enum buffered_io io = buffered_session_pump(w->session, 0);
        if (io > BUFFERED_EOF) {
            end = io == BUFFERED_TRUNCATED ? "truncated input" :
                  io == BUFFERED_INVALID ? "invalid input" : "input failure";
            break;
        }
        size_t capacity = 0;
        uint64_t latency = 0, now = 0, current;
        if (!w->sink && elapsed_ms() < reconnect_at) {
            /* Keep pumping and honor stop while the server restarts. */
            if (io != BUFFERED_RECEIVED) usleep(2000);
            continue;
        }
        int ready = w->sink ? buffered_sink_poll(w->sink, &capacity, &latency) : -1;
        if (ready > 0) {
            connecting = 0;
            latency += trim;    /* the whole audio output delay from here on */
        }
        const buffered_frame_t *head;
        buffered_anchor_t anchor;
        int frame = buffered_session_peek(w->session, &head, &anchor, &current);
        if (frame < 0) { end = "invalid flush sequence"; break; }
        /* At reacquisition the original anchor may be minutes old.
         * Compare the queued frame's presentation time to the clock. */
        uint64_t scheduled = 0;
        int synced = 0;
        if (anchor.valid && anchor.rate) {
            if (frame && buffered_pcm_time(&anchor, anchor.timeline_id, head->timestamp,
                                           buffered_player_rate(w->player), 0, &scheduled))
                synced = ptp_media_now(w->clock, anchor.timeline_id, scheduled / 1000000000, &now);
            else
                synced = ptp_now(w->clock, anchor.timeline_id, &now);
        }
        uint64_t ms = elapsed_ms();
        if (recover) {
            if (!anchor.valid || !anchor.rate || current != relock.generation)
                relock.valid = 0;
            if (!synced && relock.valid) {
                synced = queued && frame && scheduled &&
                    buffered_output_holdover(&relock,&anchor,current,ms,scheduled,&now);
                if (!relock.lost && synced) report(&stats,"clock holdover");
                relock.lost = 1;
            } else if (synced && frame && scheduled) {
                int lost = relock.lost;
                uint64_t last_ms = relock.last_ms, before = relock.media;
                unsigned steps = relock.steps;
                synced = buffered_output_relock(&relock,&anchor,current,ms,scheduled,&now);
                if (lost && synced) {
                    fprintf(stderr,"[buffered] clock reacquired translated=%d gap_ms=%llu written=%llu\n",
                            relock.from != relock.to, (unsigned long long)(ms-last_ms),stats.written);
                }
                if (synced && relock.valid && before && (lost || steps != relock.steps))
                    fprintf(stderr,"[buffered] clock step=%d off_ms=%lld ahead_ms=%lld\n",
                            steps != relock.steps,
                            (long long)(now-before)/1000000-(long long)(ms-last_ms),
                            (long long)(scheduled-now)/1000000);
            }
        }
        /* A clean media FIN can precede the last scheduled sample by
         * many seconds. Only start draining after the compressed queue
         * (including any partially decoded packet) has emptied. Allow
         * for coarse Pulse latency reports on older webOS versions. */
        if (io == BUFFERED_EOF && buffered_session_drained(w->session)) {
            if (!queued) { end = "drained"; break; }
            if (!drain_until) {
                uint64_t tail_ms = latency / 1000000;
                drain_until = ms + (tail_ms > 900 ? tail_ms + 100 : 1000);
            }
            if (ms >= drain_until) { end = "drained"; break; }
        }
        /* A pause or drained stream is not a stall. Report other waits
         * once per interruption, even if the blocking condition changes. */
        if (anchor.valid && (!anchor.rate || (!frame && io == BUFFERED_EOF))) {
            stats.last_write = ms;
            stats.stalled = 0;
        } else if (!stats.stalled && ms >= stats.last_write + 3000) {
            report(&stats, !anchor.valid ? "waiting for anchor" :
                   !synced ? "waiting for matching PTP clock" :
                   !frame ? "waiting for input" :
                   !ready || !capacity ? "waiting for sink" : "waiting for scheduled audio");
            stats.stalled = 1;
        }
        /* A synced, nonempty queue can outlive a stuck Pulse stream.
         * Require continuous backpressure well beyond a hardware buffer.
         * Preserve the decoder and session, but discard the old device
         * deadline so scheduled playback catches up to the current clock. */
        if (!synced || !frame || (ready > 0 && capacity)) blocked_since = 0;
        else if (!blocked_since) blocked_since = ms;

#ifdef TEST_WORKER
        if (blocked_since && ms - blocked_since >= 500 && reported_block != blocked_since) {
            reported_block = blocked_since;
            fprintf(stderr,"sink blocked ms=%llu ready=%d capacity=%zu latency_us=%llu\n",
                    (unsigned long long)ms,ready,capacity,(unsigned long long)(latency/1000));
        }
#endif
        /* Give an asynchronously connecting replacement the same three
         * seconds as initial setup. A ready but full sink gets 1.5 s.
         * A terminal poll error cannot recover on the existing handle. */
        if (ready < 0 && ms < retry_after) { end = "sink reconnect failed"; break; }
        if (ready < 0 || (blocked_since && ms >= retry_after &&
                          ms - blocked_since >= (connecting ? 3000 : 1500))) {
#ifdef TEST_WORKER
            fprintf(stderr,"blocked ready=%d latency_us=%llu\n",ready,(unsigned long long)(latency/1000));
#endif
            report(&stats, ready < 0 ? "reconnecting failed sink" : "reopening stalled sink");
            if (w->sink) buffered_sink_close(w->sink);
            w->sink = NULL;
#ifdef RPIPLAY_OMX_AUDIO
            /* Only sustained backpressure during established playback qualifies.
             * An explicit pause, absent sender or clock loss resets blocked_since.
             * Spend the attempt even if negotiation fails, so the two routes
             * cannot keep switching during a prolonged outage. */
            if (w->auto_recovery && stats.written && ready >= 0 && blocked_since) {
                w->auto_recovery = 0;
                w->sink = open_omx(w->player, wide ? 24 : 16);
                if (w->sink) {
                    w->omx = 1;
                    report(&stats, "Auto switched from PulseAudio to OpenMAX");
                    blocked_since = next = reconnect_at = 0;
                    queued = connecting = 0;
                    continue;
                }
                report(&stats, "Auto OpenMAX unavailable, retrying PulseAudio");
            }
#endif
            if (w->omx) fprintf(stderr,"[buffered] switching from OpenMAX to PulseAudio\n");
            w->omx = 0;
            w->sink = open_output(w->player);
            connecting = 1;
            /* Two attempts per burst. Never loop on a failed open. */
            reconnect_at = ms + 250;
            retry_after = last_reopen && ms-last_reopen < 10000 ? ms+10000 : 0;
            last_reopen = ms;
            if (!w->sink && retry_after) { end = "sink reopen failed"; break; }
            blocked_since = next = 0;
            queued = 0;
            continue;
        }
        /* A second PTP source can describe exactly the same playback
         * with a different epoch. Its predecessor may already be removed.
         * Use only a recent observation made while that clock was locked. */
        if (queued && synced && current == generation && previous.timeline_id != anchor.timeline_id &&
            ms >= observed_ms && ms-observed_ms <= 100) {
            uint64_t elapsed = (ms-observed_ms)*1000000;
            if (observed <= UINT64_MAX-elapsed &&
                buffered_output_rebase(&previous,&anchor,observed+elapsed,now,
                                       buffered_player_rate(w->player),&next))
                previous = anchor;
        }
        if (synced) { observed = now; observed_ms = ms; }
        if (queued && (!synced || current != generation || previous.timeline_id != anchor.timeline_id ||
                       previous.seconds != anchor.seconds || previous.fraction != anchor.fraction ||
                       previous.rtp_time != anchor.rtp_time)) {
            if (buffered_sink_flush(w->sink)) {
                /* A refused flush leaves old audio on this output. Drop
                 * the handle and use the same bounded reconnect path as
                 * a poll failure before reading the new position. */
                report(&stats, "sink flush failed");
                buffered_sink_close(w->sink);
                w->sink = NULL;
                reconnect_at = 0;
                queued = 0;
                next = 0;
                continue;
            }
            stats.flushes++;
            if (ms >= stats.next_flush_log) {
                report(&stats, current != generation ? "flush: stream discontinuity" :
                       !anchor.valid ? "flush: no anchor" : !anchor.rate ? "flush: pause" :
                       !synced ? "flush: clock unavailable" : "flush: new anchor");
                stats.next_flush_log = ms + 5000;
            }
            queued = 0;
            next = 0;
            continue;
        }
        if (!ready || !capacity || !frame || !synced) {
            if (io != BUFFERED_RECEIVED) usleep(2000);
            continue;
        }
        if (capacity > 1024) capacity = 1024;
        /* Pulse 2.1 reports latency in large jumps on webOS. Adjacent
         * writes share a sample clock. Trimming every time that estimate
         * rises causes audible gaps. Follow the exact end of the last
         * write within one observed hardware buffer, then resync. */
        if (latency > UINT64_MAX - now) { end = "invalid sink latency"; break; }
        uint64_t target = now + latency;
        int shift = 0;
        if (buffered_keep_deadline(next, target, ms, stats.last_write, !w->omx, &confirm_ms)) {
            if (w->omx) shift = buffered_slew(&slew, (int64_t)(target-next));
            target = next;
        } else {
            slew = (buffered_slew_t){0};
#ifdef TEST_WORKER
            if (next) fprintf(stderr,"clock reset offset_us=%lld latency_us=%llu gap_ms=%llu\n",
                (long long)(target/1000)-(long long)(next/1000),
                (unsigned long long)(latency/1000),(unsigned long long)(ms-stats.last_write));
#endif
            next = 0;
        }
        buffered_playout_t result = buffered_player_read(w->player, &anchor, current,
                                                         target, &pcm,
                                                         shift < 0 && capacity > 1 ? capacity-1 : capacity);
        if (result.status == BUFFERED_OUTPUT_ERROR) { end = "player failed"; break; }
        if (rate != buffered_player_rate(w->player) || wide != buffered_player_s32(w->player)) {
            /* The sender changed format. The end of the old sound, at most one
             * output buffer, goes with the old output. */
            rate = buffered_player_rate(w->player);
            wide = buffered_player_s32(w->player);
            buffered_sink_close(w->sink);
            w->sink = NULL;
#ifdef RPIPLAY_OMX_AUDIO
            if (w->omx) {
                unsigned bits = webos_backend_bits(w->choice, wide);
                w->sink = open_omx(w->player, bits ? bits : wide ? 24 : 16);
                if (!w->sink) {
                    w->omx = 0;
                    fprintf(stderr,"[buffered] OpenMAX unavailable, using PulseAudio\n");
                }
            }
#endif
            if (!w->sink) {
                w->sink = open_output(w->player);
                connecting = 1;
            }
            blocked_since = next = 0;
            queued = 0;
            continue;
        }
        if (result.status == BUFFERED_OUTPUT_UNSYNCED) continue;
        stats.dropped += result.dropped;
        if (result.dropped && stats.written) {
            /* One line for each burst: how late the sound was, and why. */
            if (!late || ms-late_ms > 500)
                fprintf(stderr,"[buffered] skipping late sound: behind_ms=%lld latency_ms=%llu since_write_ms=%llu\n",
                        (long long)(target-scheduled)/1000000,(unsigned long long)(latency/1000000),
                        (unsigned long long)(ms-stats.last_write));
            late = 1;
            late_ms = ms;
        }
        if (result.status == BUFFERED_OUTPUT_DROPPED) continue;
        if (result.status == BUFFERED_OUTPUT_READY) {
            if (stopping(w)) break;
            size_t count = result.frames;
            if (shift > 0 && count > 1) count--;
            else if (shift < 0 && count < capacity) {
                if (wide) memcpy(pcm.s32+2*count, pcm.s32+2*count-2, 2*sizeof(*pcm.s32));
                else memcpy(pcm.s16+2*count, pcm.s16+2*count-2, 2*sizeof(*pcm.s16));
                count++;
            }
            if (count > result.frames) stats.repeated++;
            if (count < result.frames) stats.skipped++;
            int rc = wide ? buffered_sink_write_s32(w->sink, pcm.s32, count)
                          : buffered_sink_write(w->sink, pcm.s16, count);
            if (rc && w->omx) {
                /* The player consumed this block. Account for it once and
                 * resume at the current media clock on the default route. */
                stats.dropped += result.frames;
                buffered_sink_close(w->sink);
                w->sink = NULL;
                queued = 0;
                next = 0;
                continue;
            }
            if (rc) { end = "sink write failed"; break; }
            int first = !stats.written;
            stats.written += result.frames;
            buffered_session_written(w->session, result.frames);
            stats.last_write = ms;
            if (first || stats.stalled) report(&stats, first ? "playing" : "resumed");
            stats.stalled = 0;
            generation = current;
            previous = anchor;
            next = result.next_ns;
            queued = 1;
            if (!launching && w->video) {
                if (!pthread_create(&ui, NULL, show_music, w)) launching = 1;
                else w->video = NULL;
            }
            continue;
        }
        /* A gap in RTP timestamps must wait on the real clock. */
        next = 0;
        if (io != BUFFERED_RECEIVED) {
            unsigned us = result.wait_ns && result.wait_ns < 2000000 ?
                          (unsigned)(result.wait_ns / 1000) + 1 : 2000;
            usleep(us);
        }
    }
    report(&stats, end);
    if (stats.skipped || stats.repeated)
        fprintf(stderr,"[buffered] clock speed: %llu frames left out, %llu repeated, now %lld us late\n",
                stats.skipped,stats.repeated,(long long)(slew.mean/1000));
    if (w->sink) buffered_sink_close(w->sink);
    if (launching) {
        pthread_join(ui, NULL);
        webos_music_stop(w->video, w->session);
    }
    release_route();
    buffered_session_worker_finished(w->session);
    return NULL;
}

static void destroy_worker(worker_t *w) {
    buffered_player_free(w->player);
    free(w);
}

static void *setup_failure(const char *reason) {
    fprintf(stderr, "[buffered] setup failed: %s\n", reason);
    return NULL;
}

void *buffered_worker_start(video_renderer_t *video, buffered_session_t *session, ptp_t *clock) {
    if (!session || !clock) return setup_failure(!session ? "no session" : "no PTP clock");
    worker_t *w = calloc(1,sizeof(*w));
    if (!w) return setup_failure("allocation");
    pthread_mutex_lock(&lock);
    int available = !busy;
    busy = 1;
    pthread_mutex_unlock(&lock);
    if (!available) { free(w); return setup_failure("audio route busy"); }
    w->session = session;
    w->clock = clock;
    w->video = video;
    w->player = buffered_player_new(session);
#ifdef RPIPLAY_OMX_AUDIO
    int wide = w->player && buffered_player_s32(w->player);
    const char *choice = webos_audio_backend();
    unsigned output_bits = webos_backend_bits(choice, wide);
    w->choice = choice;
#ifdef TEST_WORKER
    w->auto_recovery = webos_auto_recovery(choice,
        getenv("PROBE_AUTO_STALL") || getenv("PROBE_AUTO_NATURAL"), 1);
#elif defined(RPIPLAY_WEBOS)
    w->auto_recovery = webos_auto_recovery(choice, webos_audio_prefers_omx(), geteuid() == 0);
#endif
#ifdef TEST_WORKER
    int prefer_omx = getenv("PROBE_AUTO_FIRST") != NULL;
#else
    int prefer_omx = w->auto_recovery;
#endif
    if (prefer_omx && !output_bits) output_bits = wide ? 24 : 16;
    if (w->player && output_bits) {
        w->sink = open_omx(w->player, output_bits);
        w->omx = w->sink != NULL;
        w->auto_recovery = 0;   /* tried: from here on only PulseAudio is left */
#ifdef TEST_WORKER
        if (!w->omx && getenv("PROBE_OMX_FAILOVER")) {
            destroy_worker(w);
            release_route();
            return setup_failure("expected OpenMAX before failover");
        }
#endif
        fprintf(stderr,"[buffered] OpenMAX %s\n",w->omx ? "selected" : "unavailable, using PulseAudio");
    }
#endif
    if (w->player && !w->sink) w->sink = open_output(w->player);
    /* Bound startup and reject SETUP if the server cannot provide timing.
     * Transfer exclusive ownership to the worker only after startup. */
    int ready = 0;
    for (int i = 0; w->sink && i < 1500; i++) {
        size_t capacity;
        uint64_t latency;
        ready = buffered_sink_poll(w->sink, &capacity, &latency);
        if (ready) break;
        usleep(2000);
    }
#ifdef RPIPLAY_OMX_AUDIO
    /* A previous stream may have stalled the shared Pulse server. The
     * next SETUP can time out before the playback thread exists. Keep
     * the same single OpenMAX attempt budget across both paths. */
    if (w->player && ready != 1 && w->auto_recovery) {
        w->auto_recovery = 0;
        if (w->sink) buffered_sink_close(w->sink);
        w->sink = open_omx(w->player, wide ? 24 : 16);
        if (w->sink) {
            w->omx = ready = 1;
            fprintf(stderr,"[buffered] Auto selected OpenMAX after PulseAudio startup failure\n");
        }
    }
#endif
    if (ready != 1 || pthread_create(&w->thread, NULL, run, w)) {
        const char *reason = !w->player ? "decoder initialization" : !w->sink ? "sink open" :
                             ready < 0 ? "sink poll" : !ready ? "sink timeout" : "worker thread";
        if (w->sink) buffered_sink_close(w->sink);
        destroy_worker(w);
        release_route();
        return setup_failure(reason);
    }
    return w;
}

void buffered_worker_stop(void *worker) {
    worker_t *w = worker;
    if (!w) return;
    pthread_mutex_lock(&lock);
    w->stop = 1;
    pthread_mutex_unlock(&lock);
    pthread_join(w->thread, NULL);
    destroy_worker(w);
}
