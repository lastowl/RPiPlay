/*
 * Video renderer for LG webOS TVs
 * Based on RPiPlay's video_renderer_gstreamer.c
 *
 * The H.264 stream is remuxed to MPEG-TS over RTP and sent to a local UDP
 * port. The com.rpiplay.airplay web app plays that port through the TV's
 * built-in Miracast media pipeline (a <video> with a "miracast://" source),
 * so umediaserver and the compositor own decoding and the video plane,
 * exactly as for the stock Screen Share app.
 *
 * Must run in the real rootfs (not the dev-mode jail) for luna-send to work.
 */

#include "video_renderer.h"
#include "webos_av.h"
#include "music_webos.h"
#include <assert.h>
#include <stdlib.h>
#include <gst/gst.h>
#include <gst/app/gstappsrc.h>
#include <gst/app/gstappsink.h>
#include <stdio.h>
#include <signal.h>
#include <unistd.h>
#include <ucontext.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <linux/input.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define APP_ID "com.rpiplay.airplay"
#define UDP_PORT 5000

/* iOS sends an IDR only when mirroring starts (or the picture changes a
 * lot), so the TV decoder must be running before the stream begins. On a
 * mirroring SETUP we launch the app and hold the RTSP response until the
 * TV pipeline has bound its port and had TV_SETTLE_MS to start up.
 *
 * As a fallback for streams that start anyway, the codec config and every
 * frame since the last IDR are kept and replayed ("primed") when the TV
 * becomes ready. A replay is repeated only if the TV shows nothing: with an
 * audio track the TV plays every replayed frame in A/V sync mode, so repeated
 * replays queue up seconds of stale video. */
#define GOP_MAX_BUFFERS 600
#define GOP_MAX_BYTES (8 * 1024 * 1024)
#define VIDEO_QUEUE_MAX_BYTES (12 * 1024 * 1024)
#define AUDIO_QUEUE_MAX_BYTES (64 * 1024)
#define TV_SETTLE_MS 1000
#define REPLAY_SETTLE_MS 300       /* the same for a restarted pipeline */
#define TV_READY_POLL_MS 100
#define TV_READY_TIMEOUT_SECONDS 10
#define STALE_SOCKET_WAIT_MS 3000
#define STATS_SECONDS 5
#define APP_EVENT_PORT 7737        /* must match EVENT_PORT in app/index.html */
/* After a replay the TV reports videoInfo/"playing" within ~0.3 s when it
 * shows the picture. The first replay to a new pipeline often shows nothing
 * (always for landscape): it is what makes the pipeline add its demuxer pads
 * and start the hardware decoder (seen in LG's logs), and the burst sent
 * meanwhile is lost. A second replay then works, so retry after
 * REPLAY_RETRY_MS, and restart the pipeline if that fails too. */
#define REPLAY_RETRY_MS 1000
#define PICTURE_TIMEOUT_MS 2000
#define REPLAYS_BEFORE_RESTART 1
#define PIPELINE_EXIT_TIMEOUT_MS 5000
/* The TV pipeline reads UDP_PORT with the kernel's default receive buffer
 * (net.core.rmem_default = rmem_max = 160 KB, roughly 70 RTP packets), and
 * replays are 1-2 MB. RTP packets go out at up to SEND_RATE bytes/s, in
 * bursts of at most SEND_BURST, so a reader stall can't overflow it (no drops
 * have been seen either way). */
#define SEND_RATE (6 * 1024 * 1024)
#define SEND_BURST (48 * 1024)

static volatile sig_atomic_t prime_requested = 0;

static void usr1_handler(int sig) {
    (void)sig;
    prime_requested = 1;    /* kill -USR1 <pid> replays the GOP, for debugging */
}

static void crash_handler(int sig, siginfo_t *info, void *ctx) {
    ucontext_t *uc = (ucontext_t *)ctx;
    fprintf(stderr, "\n=== CRASH sig=%d addr=%p ===\n", sig, info->si_addr);
    fprintf(stderr, "  PC = %p\n", (void*)(unsigned long)uc->uc_mcontext.arm_pc);
    fprintf(stderr, "  LR = %p\n", (void*)(unsigned long)uc->uc_mcontext.arm_lr);
    fflush(stderr);

    /* Show which libraries PC and LR fall in */
    FILE *f = fopen("/proc/self/maps", "r");
    if (f) {
        char line[256];
        unsigned long pc = uc->uc_mcontext.arm_pc, lr = uc->uc_mcontext.arm_lr;
        /* Executable mappings, for a heuristic backtrace (no frame pointers) */
        struct { unsigned long start, end, off; char name[96]; } maps[128];
        int nmaps = 0;
        while (fgets(line, sizeof(line), f)) {
            unsigned long start, end, off;
            char perms[8], name[96] = "";
            if (sscanf(line, "%lx-%lx %7s %lx %*s %*s %95s", &start, &end, perms, &off, name) < 4)
                continue;
            if ((pc >= start && pc < end) || (lr >= start && lr < end))
                fprintf(stderr, ">>> %s", line);
            if (perms[2] == 'x' && nmaps < 128) {
                maps[nmaps].start = start;
                maps[nmaps].end = end;
                maps[nmaps].off = off;
                strcpy(maps[nmaps].name, name);
                nmaps++;
            }
        }
        fclose(f);
        /* Words on the stack that point into code are likely return addresses */
        unsigned long *sp = (unsigned long *)uc->uc_mcontext.arm_sp;
        fprintf(stderr, "  stack code pointers (file offsets):\n");
        for (int i = 0, shown = 0; i < 2048 && shown < 40; i++) {
            for (int m = 0; m < nmaps; m++) {
                if (sp[i] >= maps[m].start && sp[i] < maps[m].end) {
                    fprintf(stderr, "    sp+%d: %s+0x%lx\n", i * 4, maps[m].name,
                            sp[i] - maps[m].start + maps[m].off);
                    shown++;
                    break;
                }
            }
        }
        fflush(stderr);
    }
    _exit(128 + sig);
}

static void term_handler(int sig) {
    _exit(0);
}

typedef struct video_renderer_webos_s {
    video_renderer_t base;
    GstElement *appsrc, *audio_appsrc, *rtp_sink, *pipeline;
    GstClock *clock;
    pthread_mutex_t lock;
    int udp_fd;                /* RTP to the TV pipeline */
    long long send_due_us;     /* pacing: when the bytes sent so far are due */

    int connections;
    int pipeline_running;
    int submitted_video;
    int app_launched;
    int tv_ready;              /* TV pipeline bound to UDP_PORT and settled */
    long long launch_ms;       /* when the app was last (re)launched */
    long long bound_ms;        /* when the port was first seen bound, 0 if not yet */
    unsigned long stale_inode; /* socket of the pipeline being replaced, 0 once closed */
    int restart_pending;       /* size changed while a pipeline was starting */
    long long primed_ms;       /* when the GOP was replayed to the current pipeline, 0 if not */
    unsigned primed_drops;     /* the TV socket's drop count at that replay */
    int replays;               /* extra replays to the current pipeline */
    int tv_showing;            /* the app reported umediaserver "playing" */
    int need_idr;              /* nothing decodable cached; wait for the next IDR */
    int gop_valid;             /* gop[0] is an IDR */

    /* Debug: with RPIPLAY_DUMP_DIR set, each prime and the frames after it
     * are written to <dir>/prime-N.h264 */
    FILE *dump;
    int dump_frames_left, dump_count;
    long long last_ready_check;

    /* Stats, logged every STATS_SECONDS while streaming */
    time_t last_stats;
    unsigned video_pushed, audio_pushed;

    int width, height;         /* size the TV player is launched with */
    int stream_width, stream_height; /* current H.264 picture size */
    GstBuffer *sps_pps;        /* last codec config (frame_type 0) */
    GstBuffer *gop[GOP_MAX_BUFFERS];
    int gop_count;
    size_t gop_bytes;
} video_renderer_webos_t;

static const video_renderer_funcs_t video_renderer_webos_funcs;

static long long now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

static long long now_ms(void) {
    return now_us() / 1000;
}

static void luna_send(const char *uri, const char *payload) {
    char result[256];
    if (webos_bus_call(uri, payload, result, sizeof(result), 5000))
        printf("[webos-video] %s -> %s%s", uri, result, strchr(result, '\n') ? "" : "\n");
    else
        printf("[webos-video] %s -> (no reply; running inside the dev-mode jail?)\n", uri);
    fflush(stdout);
}

/*
 * Screen-off standby: the TV runs with the panel off (tvpower's "Screen Off",
 * from the app's OK button or LG's own setting) and AirPlay stays on. A phone
 * connecting turns the screen on; when the last connection closes, a screen
 * that was off before goes off again.
 */
static int screen_woken;    /* this session turned the screen on */

static int screen_is_off(void) {
    char out[256];
    if (!webos_bus_call("luna://com.webos.service.tvpower/power/getPowerState", "{}", out, sizeof(out), 3000))
        return 0;
    /* "Screen Off" on webOS 2; "ScreenOff"-style spellings elsewhere */
    return strstr(out, "\"Screen Off\"") || strstr(out, "\"ScreenOff\"") || strstr(out, "\"Screen_Off\"");
}

static void wake_screen(void) {
    if (screen_woken || !screen_is_off()) return;
    luna_send("luna://com.webos.service.tvpower/power/turnOnScreen", "{}");
    screen_woken = 1;
}

static void restore_screen(void) {
    if (!screen_woken) return;
    screen_woken = 0;
    luna_send("luna://com.webos.service.tvpower/power/turnOffScreen", "{}");
}

/*
 * Screen thread (root only: the tvpower calls are on the private bus).
 *  - The app's "Turn the screen off now" leaves SCREEN_REQUEST in /tmp (its
 *    service cannot make the call itself); we make it.
 *  - RPIPLAY_IDLE_OFF=<minutes>: with no remote key (IR, Magic Remote, LG's
 *    phone app: read from /dev/input, never grabbed) and no AirPlay
 *    connection for that long, the screen goes off, with a toast a minute
 *    before. A key turns it back on (tvpowerd), and so does a phone.
 */
#define SCREEN_REQUEST "/tmp/rpiplay-screen-off"
#define REBOOT_REQUEST "/tmp/rpiplay-reboot"
#define NOTICE_MS 120000
static volatile long long notice_ms;   /* when the "restart the TV" message was shown */
#define MAX_INPUTS 32
static volatile int activity_s;

static int mono_s(void) {
    return (int)(now_ms() / 1000);
}

static int screen_is_on(void) {
    char out[256];
    if (!webos_bus_call("luna://com.webos.service.tvpower/power/getPowerState", "{}", out, sizeof(out), 3000))
        return 0;
    return strstr(out, "\"Active\"") != NULL;
}

static void screen_off_now(const char *why) {
    printf("[webos-video] screen off (%s)\n", why);
    luna_send("luna://com.webos.service.tvpower/power/turnOffScreen", "{}");
}

static int open_inputs(struct pollfd *fds) {
    int n = 0;
    for (int i = 0; i < MAX_INPUTS; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;
        fds[n].fd = fd;
        fds[n].events = POLLIN;
        n++;
    }
    return n;
}

static void *screen_thread(void *arg) {
    video_renderer_webos_t *r = arg;
    const char *e = getenv("RPIPLAY_IDLE_OFF");
    int idle_s = e ? atoi(e) * 60 : 0;
    struct pollfd fds[MAX_INPUTS];
    int n = 0, warned = 0, done = 0;
    if (idle_s < 0 || idle_s > 24 * 3600) idle_s = 0;
    if (idle_s) {
        n = open_inputs(fds);
        printf("[webos-video] screen off after %d min idle (%d input devices)\n", idle_s / 60, n);
        fflush(stdout);
    }
    unlink(SCREEN_REQUEST);
    unlink(REBOOT_REQUEST);
    activity_s = mono_s();
    for (;;) {
        if (n > 0 && poll(fds, n, 1000) > 0) {
            for (int i = 0; i < n; i++) {
                if (fds[i].fd < 0 || !fds[i].revents) continue;
                struct input_event ev[16];
                ssize_t got = read(fds[i].fd, ev, sizeof(ev));
                if (got <= 0 && (fds[i].revents & (POLLERR | POLLHUP))) {
                    close(fds[i].fd);
                    fds[i].fd = -1;     /* ignored by poll */
                    continue;
                }
                for (int k = 0; k < (int)(got / (ssize_t)sizeof(ev[0])); k++)
                    if (ev[k].type == EV_KEY || ev[k].type == EV_REL) activity_s = mono_s();
            }
        } else if (n <= 0) {
            sleep(1);
        }
        if (access(REBOOT_REQUEST, F_OK) == 0) {
            unlink(REBOOT_REQUEST);
            long long shown = notice_ms;
            if (shown && now_ms() - shown < NOTICE_MS) {
                printf("[webos-video] restarting the TV (asked from the stuck-player message)\n");
                fflush(stdout);
                sync();
                if (system("reboot") != 0) printf("[webos-video] reboot failed\n");
            } else {
                printf("[webos-video] restart request ignored (no stuck-player message showing)\n");
            }
            fflush(stdout);
        }
        if (access(SCREEN_REQUEST, F_OK) == 0) {
            unlink(SCREEN_REQUEST);
            screen_off_now("asked by the app");
            done = 1;
        }
        if (!idle_s) continue;
        pthread_mutex_lock(&r->lock);
        if (r->connections > 0) activity_s = mono_s();
        pthread_mutex_unlock(&r->lock);
        int idle = mono_s() - activity_s;
        if (idle < idle_s - 60) {
            warned = done = 0;
        } else if (!warned && idle < idle_s) {
            warned = 1;
            if (screen_is_on())
                luna_send("luna://com.webos.notification/createToast",
                          "{\"sourceId\":\"" APP_ID "\",\"message\":\"The screen turns off in a minute. "
                          "Press any key to keep it on. AirPlay stays on.\"}");
        } else if (!done && idle >= idle_s) {
            done = 1;
            if (screen_is_on()) screen_off_now("idle");
        }
        fflush(stdout);
    }
    return NULL;
}

/* AirPlay password in "random" mode (rpiplay.cpp display_pin): the player
 * page shows the code over whatever is on screen; NULL hides it. A launch
 * also turns the screen on, so the code is seen even from screen-off. */
static char pending_pin[8];          /* code on screen, not yet accepted */
static long long pending_pin_ms;
#define PIN_SHOWN_MS 120000          /* the page drops the code after this too */

void webos_show_pin(const char *pin) {
    char payload[128];
    int ok = pin && *pin && strlen(pin) < sizeof(pending_pin);
    if (pin) {
        for (const char *c = pin; *c; c++)
            if (*c < '0' || *c > '9') ok = 0;
    }
    if (ok) {
        strcpy(pending_pin, pin);
        pending_pin_ms = now_ms();
    } else {
        pending_pin[0] = 0;
    }
    snprintf(payload, sizeof(payload), "{\"id\":\"" APP_ID "\",\"params\":{\"pin\":\"%s\"}}",
             pin && ok ? pin : "");
    if (pin && ok) wake_screen();
    luna_send("luna://com.webos.applicationManager/launch", payload);
}

static void launch_app(video_renderer_webos_t *r) {
    char payload[256];
    if (!r->width) {
        r->width = 1920;
        r->height = 1080;
    }
    snprintf(payload, sizeof(payload),
             "{\"id\":\"" APP_ID "\",\"params\":{\"udpPort\":%d,\"width\":%d,\"height\":%d,\"framerate\":30,"
             "\"audioCodec\":\"%s\",\"audioRate\":%d,\"audioChannels\":%d,\"clock\":%s}}",
             UDP_PORT, r->width, r->height, r->audio_appsrc ? "AAC" : "none",
             WEBOS_AUDIO_RATE, WEBOS_AUDIO_CHANNELS, getenv("RPIPLAY_LATENCY_TEST") ? "true" : "false");
    luna_send("luna://com.webos.applicationManager/launch", payload);
    r->app_launched = 1;
    r->tv_ready = 0;
    r->submitted_video = 0;
    r->restart_pending = 0;
    r->primed_ms = 0;
    r->replays = 0;
    r->need_idr = 0;
    r->launch_ms = now_ms();
    r->bound_ms = 0;
    r->stale_inode = 0;
    r->last_ready_check = 0;
}

int webos_launch_music(const char *token) {
    char payload[160], reply[256];
    snprintf(payload, sizeof(payload),
             "{\"id\":\"" APP_ID "\",\"params\":{\"musicToken\":\"%s\"}}", token);
    if (!webos_bus_call("luna://com.webos.applicationManager/launch", payload,
                        reply, sizeof(reply), 5000))
        return 0;
    const char *result = strstr(reply, "\"returnValue\"");
    if (!result) return 0;
    result += sizeof("\"returnValue\"") - 1;
    result += strspn(result, ": \t");
    return strncmp(result, "true", 4) == 0;
}

static int udp_port_bound(void);
static unsigned long udp_port_inode(void);

/* umediaserver runs each media pipeline as its own process */
static int media_pipeline_running(void) {
    DIR *proc = opendir("/proc");
    struct dirent *e;
    int found = 0;
    if (!proc) return 0;
    while (!found && (e = readdir(proc)) != NULL) {
        char path[64], cmd[64];
        if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
        snprintf(path, sizeof(path), "/proc/%s/cmdline", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        size_t n = fread(cmd, 1, sizeof(cmd) - 1, f);
        fclose(f);
        cmd[n] = 0;
        if (strstr(cmd, "starfish-media-pipeline")) found = 1;
    }
    closedir(proc);
    return found;
}

static void close_app(video_renderer_webos_t *r) {
    /* closeByAppId is on the private bus only: without root (webos_bus_helper)
     * the app's service gets "Unknown method", so the player is relaunched
     * with "close" and closes itself. */
    if (webos_bus_helper())
        luna_send("luna://com.webos.applicationManager/launch", "{\"id\":\"" APP_ID "\",\"params\":{\"close\":true}}");
    else
        luna_send("luna://com.webos.applicationManager/closeByAppId", "{\"id\":\"" APP_ID "\"}");
    r->app_launched = 0;
    r->tv_ready = 0;
    r->bound_ms = 0;
    /* Wait for the old pipeline process to exit, releasing the port and the
     * TV's video decoder. A new pipeline started while the old one still
     * held the decoder stayed black. */
    long long start = now_ms();
    while ((udp_port_bound() || media_pipeline_running()) &&
           now_ms() - start < PIPELINE_EXIT_TIMEOUT_MS)
        usleep(50000);
    printf("[webos-video] old pipeline gone after %lld ms%s\n", now_ms() - start,
           media_pipeline_running() ? " (timed out, still running)" : "");
    fflush(stdout);
}

/* The Miracast pipeline binds 0.0.0.0:UDP_PORT once the app's <video> loads;
 * the socket's inode identifies the pipeline instance. */
typedef struct {
    unsigned long inode;       /* 0 if none */
    unsigned rx_queue;         /* receive buffer in use, bytes */
    unsigned drops;            /* datagrams dropped because it was full */
} udp_socket_t;

/* Fills in a socket on UDP_PORT other than 'stale' and returns whether
 * 'stale' is still bound too. */
static int udp_port_scan(unsigned long stale, udp_socket_t *s) {
    char line[256];
    int stale_bound = 0;
    memset(s, 0, sizeof(*s));
    FILE *f = fopen("/proc/net/udp", "r");
    if (!f) return 0;
    fgets(line, sizeof(line), f);   /* header */
    while (fgets(line, sizeof(line), f)) {
        /* sl local:port rem:port st tx_queue:rx_queue tr:when retrnsmt uid timeout inode ref pointer drops */
        unsigned int port, rx_queue, drops = 0;
        unsigned long inode;
        if (sscanf(line, " %*d: %*x:%x %*x:%*x %*x %*x:%x %*x:%*x %*x %*u %*d %lu %*d %*s %u",
                   &port, &rx_queue, &inode, &drops) < 3 || port != UDP_PORT)
            continue;
        if (inode == stale) {
            stale_bound = 1;
        } else {
            s->inode = inode;
            s->rx_queue = rx_queue;
            s->drops = drops;
        }
    }
    fclose(f);
    return stale_bound;
}

static unsigned long udp_port_inode(void) {
    udp_socket_t s;
    udp_port_scan(0, &s);
    return s.inode;
}

static int udp_port_bound(void) {
    return udp_port_inode() != 0;
}

/* Call with the lock held. */
static void check_ready(video_renderer_webos_t *r, long long now) {
    if (r->tv_ready) return;
    udp_socket_t s;
    int stale_bound = udp_port_scan(r->stale_inode, &s);
    if (r->stale_inode && !stale_bound) {
        printf("[webos-video] old pipeline's socket closed (%lld ms after launch)\n", now - r->launch_ms);
        fflush(stdout);
        r->stale_inode = 0;
    }
    if (!r->bound_ms && s.inode) {
        printf("[webos-video] TV pipeline listening on %d (%lld ms after launch)\n",
               UDP_PORT, now - r->launch_ms);
        fflush(stdout);
        r->bound_ms = now;
    }
    /* Mid-stream there's a GOP to replay; at connection setup iOS waits */
    long long settle = r->gop_count ? REPLAY_SETTLE_MS : TV_SETTLE_MS;
    if (r->bound_ms && now - r->bound_ms >= settle) {
        /* While both are bound the kernel may deliver to either, and a
         * replay sent to the dying pipeline is lost */
        if (stale_bound && now - r->bound_ms < settle + STALE_SOCKET_WAIT_MS)
            return;
        printf("[webos-video] TV pipeline ready (%lld ms after launch)%s\n", now - r->launch_ms,
               stale_bound ? ", but the old pipeline's socket is still open" : "");
        fflush(stdout);
        r->tv_ready = 1;
    }
}

/* The TV's Miracast decoder can't follow a resolution change (rotation), so
 * relaunch the app: its webOSRelaunch handler replaces the <video>, giving a
 * fresh pipeline. Frames are cached until that one is ready, then primed.
 * Closing the app instead was no more reliable, slower, and brought Live TV
 * to the front (restarting its tuner pipeline) on every rotation.
 * Call with the lock held. */
static void restart_tv_pipeline(video_renderer_webos_t *r) {
    printf("[webos-video] restarting TV pipeline\n");
    fflush(stdout);
    /* The old pipeline keeps the port for ~0.4 s after the relaunch; don't
     * mistake it for the new one. */
    unsigned long old_inode = udp_port_inode();
    launch_app(r);
    r->stale_inode = old_inode;
}

static void gop_clear(video_renderer_webos_t *r) {
    for (int i = 0; i < r->gop_count; i++)
        gst_buffer_unref(r->gop[i]);
    r->gop_count = 0;
    r->gop_bytes = 0;
}

/* Buffers are stamped with the pipeline running time when they arrive, not
 * when appsrc's thread dequeues them (do-timestamp). mpegtsmux interleaves by
 * timestamp and needs a buffer on both pads; with dequeue-time stamps every
 * queued video frame looked newer than the waiting audio frame, so only a
 * frame or two got through per audio frame and video fell seconds behind at
 * 60 fps. Arrival stamps also give the TV the real capture timing. */
static void stamp(video_renderer_webos_t *r, GstBuffer *buffer) {
    if (!r->clock) return;
    GstClockTime now = gst_clock_get_time(r->clock) - gst_element_get_base_time(r->pipeline);
    GST_BUFFER_PTS(buffer) = now;
    GST_BUFFER_DTS(buffer) = now;
}

static void dump_buffer(video_renderer_webos_t *r, GstBuffer *buffer) {
    GstMapInfo map;
    if (!r->dump) return;
    if (gst_buffer_map(buffer, &map, GST_MAP_READ)) {
        fwrite(map.data, 1, map.size, r->dump);
        gst_buffer_unmap(buffer, &map);
    }
    if (--r->dump_frames_left <= 0) {
        fclose(r->dump);
        r->dump = NULL;
    }
}

/* Older webOS GStreamer signals when appsrc is full but still accepts more
 * buffers with block=false. Check the byte budget before each push. The
 * renderer lock serializes producers, and GStreamer only removes buffers. */
static int source_has_room(GstElement *source, gsize size, guint64 limit) {
    guint64 queued = 0;
    g_object_get(source, "current-level-bytes", &queued, NULL);
    return queued <= limit && size <= limit - queued;
}

static int push(video_renderer_webos_t *r, GstBuffer *buffer) {
    if (!source_has_room(r->appsrc, gst_buffer_get_size(buffer), VIDEO_QUEUE_MAX_BYTES)) {
        if (!r->need_idr) printf("[webos-video] video queue full, waiting for the next keyframe\n");
        r->need_idr = 1;
        r->primed_ms = 0;
        gst_buffer_unref(buffer);
        return 0;
    }
    dump_buffer(r, buffer);
    stamp(r, buffer);
    if (gst_app_src_push_buffer(GST_APP_SRC(r->appsrc), buffer) != GST_FLOW_OK)
        return 0;
    r->submitted_video = 1;
    r->video_pushed++;
    return 1;
}

/* Call with the lock held. Shows whether data backs up on our side. */
static void log_stats(video_renderer_webos_t *r, time_t now) {
    if (now - r->last_stats < STATS_SECONDS) return;
    guint64 vq = 0, aq = 0;
    g_object_get(r->appsrc, "current-level-bytes", &vq, NULL);
    if (r->audio_appsrc) g_object_get(r->audio_appsrc, "current-level-bytes", &aq, NULL);
    udp_socket_t s;
    udp_port_scan(r->stale_inode, &s);
    printf("[webos-stats] %lds: video %u frames, queued %llu B | audio %u frames, queued %llu B"
           " | TV socket %u B, %u drops\n",
           (long)(now - r->last_stats), r->video_pushed, (unsigned long long)vq,
           r->audio_pushed, (unsigned long long)aq, s.rx_queue, s.drops);
    fflush(stdout);
    r->video_pushed = r->audio_pushed = 0;
    r->last_stats = now;
}

/* Replay codec config + GOP to the TV pipeline. It must be followed by more
 * frames: the TV's demuxer holds each frame until the next one starts, and
 * an IDR sent on its own was never shown. (libpf-miracastplugin also flushes
 * its UDP socket on play, but only when resuming from pause, not on a new
 * pipeline's first play.) The cache keeps its own buffers; pushes get
 * copies. Call with the lock held. */
static void prime(video_renderer_webos_t *r) {
    r->tv_showing = 0;
    if (!r->gop_valid || r->gop_count == 0) {
        printf("[webos-video] no keyframe cached, waiting for the next one\n");
        fflush(stdout);
        r->need_idr = 1;
        r->primed_ms = 0;
        return;
    }
    udp_socket_t s;
    udp_port_scan(r->stale_inode, &s);
    r->primed_ms = now_ms();
    r->primed_drops = s.drops;
    printf("[webos-video] priming TV decoder: sps/pps=%s, %d frames (%u bytes); "
           "TV socket %u bytes queued, %u drops so far\n",
           r->sps_pps ? "yes" : "no", r->gop_count, (unsigned)r->gop_bytes, s.rx_queue, s.drops);
    fflush(stdout);
    const char *dir = getenv("RPIPLAY_DUMP_DIR");
    if (dir) {
        char path[256];
        if (r->dump) fclose(r->dump);
        mkdir(dir, 0755);
        snprintf(path, sizeof(path), "%s/prime-%d.h264", dir, ++r->dump_count);
        r->dump = fopen(path, "wb");
        r->dump_frames_left = 1 + r->gop_count + 180;
    }
    if (r->sps_pps && !push(r, gst_buffer_copy(r->sps_pps))) return;
    for (int i = 0; i < r->gop_count; i++)
        if (!push(r, gst_buffer_copy(r->gop[i]))) return;
}

/* appsink callback: sends one RTP packet to the TV pipeline, paced to
 * SEND_RATE (see there). Runs on our streaming thread, so waiting here only
 * lets our appsrc queues absorb the backlog. */
static GstFlowReturn send_rtp(GstAppSink *sink, gpointer user_data) {
    video_renderer_webos_t *r = user_data;
    GstSample *sample = gst_app_sink_pull_sample(sink);
    if (!sample) return GST_FLOW_EOS;
    GstBuffer *buffer = gst_sample_get_buffer(sample);
    GstMapInfo map;
    if (buffer && gst_buffer_map(buffer, &map, GST_MAP_READ)) {
        long long now = now_us();
        if (r->send_due_us < now) r->send_due_us = now;
        long long ahead = r->send_due_us - now - SEND_BURST * 1000000LL / SEND_RATE;
        if (ahead > 0) usleep(ahead);
        r->send_due_us += map.size * 1000000LL / SEND_RATE;
        send(r->udp_fd, map.data, map.size, 0);   /* fails while no pipeline listens */
        gst_buffer_unmap(buffer, &map);
    }
    gst_sample_unref(sample);
    return GST_FLOW_OK;
}

/* Minimal H.264 SPS reader: just enough to get the coded picture size. */
typedef struct {
    unsigned char rbsp[256];
    int len, pos;   /* pos in bits */
} bits_t;

static unsigned bits_u(bits_t *b, int n) {
    unsigned v = 0;
    while (n--) {
        int byte = b->pos >> 3;
        v = (v << 1) | (byte < b->len ? (b->rbsp[byte] >> (7 - (b->pos & 7))) & 1 : 0);
        b->pos++;
    }
    return v;
}

static unsigned bits_ue(bits_t *b) {
    int zeros = 0;
    while (bits_u(b, 1) == 0 && zeros < 32) zeros++;
    return ((1u << zeros) - 1) + bits_u(b, zeros);
}

static int bits_se(bits_t *b) {
    unsigned v = bits_ue(b);
    return (v & 1) ? (int)((v + 1) / 2) : -(int)(v / 2);
}

static int sps_size(const unsigned char *data, int data_len, int *width, int *height) {
    bits_t b = { .len = 0, .pos = 0 };
    int i;
    /* Find the SPS NAL (type 7) after a start code */
    for (i = 0; i + 3 < data_len; i++)
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1 && (data[i + 3] & 0x1f) == 7)
            break;
    if (i + 3 >= data_len) return 0;
    /* Unescape emulation prevention bytes up to the next start code */
    for (i += 4; i < data_len && b.len < (int)sizeof(b.rbsp); i++) {
        if (i + 2 < data_len && data[i] == 0 && data[i + 1] == 0 && data[i + 2] <= 1) break;
        if (i + 2 < data_len && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 3) {
            b.rbsp[b.len++] = 0;
            b.rbsp[b.len++] = 0;
            i += 2;
            continue;
        }
        b.rbsp[b.len++] = data[i];
    }

    unsigned profile = bits_u(&b, 8);
    bits_u(&b, 16);                         /* constraint flags, level */
    bits_ue(&b);                            /* sps id */
    unsigned chroma = 1;
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 ||
        profile == 83 || profile == 86 || profile == 118 || profile == 128) {
        chroma = bits_ue(&b);
        if (chroma == 3) bits_u(&b, 1);
        bits_ue(&b);                        /* bit depth luma */
        bits_ue(&b);                        /* bit depth chroma */
        bits_u(&b, 1);
        if (bits_u(&b, 1)) {                /* scaling matrices */
            for (int n = 0; n < (chroma == 3 ? 12 : 8); n++) {
                if (!bits_u(&b, 1)) continue;
                int size = n < 6 ? 16 : 64, last = 8, next = 8;
                for (int j = 0; j < size && next; j++) {
                    next = (last + bits_se(&b) + 256) % 256;
                    if (next) last = next;
                }
            }
        }
    }
    bits_ue(&b);                            /* log2 max frame num */
    unsigned poc_type = bits_ue(&b);
    if (poc_type == 0) {
        bits_ue(&b);
    } else if (poc_type == 1) {
        bits_u(&b, 1);
        bits_se(&b);
        bits_se(&b);
        unsigned n = bits_ue(&b);
        for (unsigned j = 0; j < n && j < 256; j++) bits_se(&b);
    }
    bits_ue(&b);                            /* max ref frames */
    bits_u(&b, 1);
    unsigned w_mbs = bits_ue(&b) + 1;
    unsigned h_units = bits_ue(&b) + 1;
    unsigned frame_mbs_only = bits_u(&b, 1);
    if (!frame_mbs_only) bits_u(&b, 1);
    bits_u(&b, 1);
    unsigned cl = 0, cr = 0, ct = 0, cb = 0;
    if (bits_u(&b, 1)) {
        cl = bits_ue(&b); cr = bits_ue(&b); ct = bits_ue(&b); cb = bits_ue(&b);
    }
    unsigned sub_w = chroma == 1 || chroma == 2 ? 2 : 1;
    unsigned sub_h = (chroma == 1 ? 2 : 1) * (2 - frame_mbs_only);
    *width = w_mbs * 16 - (cl + cr) * sub_w;
    *height = (2 - frame_mbs_only) * h_units * 16 - (ct + cb) * sub_h;
    return *width > 0 && *height > 0;
}

static int is_idr(unsigned char *data, int data_len) {
    /* Annex B access unit: look for a NAL of type 5 */
    for (int i = 0; i + 4 < data_len; i++) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1 && (data[i + 3] & 0x1f) == 5)
            return 1;
    }
    return 0;
}

/* Startup logs "gst_structure_get_boolean: assertion `structure != NULL'
 * failed" twice: LG's appsrc reads a "directv-rvu" flag from basesrc's
 * LG-added "smart-properties" structure, which is unset. Harmless. Setting an
 * empty structure silences it, but made the TV show black after every
 * rotation, so it is left unset. */

/* The app reports <video> and umediaserver events as HTTP GETs of
 * http://127.0.0.1:APP_EVENT_PORT/<url-encoded message>. Log them with the
 * time since the last (re)launch. */
static void url_decode(char *s) {
    char *out = s;
    for (; *s; s++) {
        unsigned int c;
        if (*s == '%' && sscanf(s + 1, "%2x", &c) == 1) {
            *out++ = (char)c;
            s += 2;
        } else {
            *out++ = *s;
        }
    }
    *out = 0;
}

static void send_http(int c, const char *status, const char *type, const void *body, int len) {
    char head[256];
    int n = snprintf(head, sizeof(head),
                     "HTTP/1.0 %s\r\nContent-Type: %s\r\nContent-Length: %d\r\n"
                     "Access-Control-Allow-Origin: *\r\nCache-Control: no-store\r\n"
                     "X-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n",
                     status, type, len);
    send(c, head, n, 0);
    const char *bytes = body;
    while (len > 0) {
        ssize_t sent = send(c, bytes, len, 0);
        if (sent <= 0) break;
        bytes += sent;
        len -= sent;
    }
}

/* Debug: with RPIPLAY_LATENCY_TEST=<path of clock.html> the server also
 * listens on the network, serving that page at /clock and this process's
 * clock (ms) at /time. The phone mirrors the page, which shows our clock;
 * the app overlays the same clock (launch param "clock"), so a display
 * capture shows the latency as the difference of the two readings. */
static void *app_event_thread(void *arg) {
    video_renderer_webos_t *r = arg;
    const char *latency_test = getenv("RPIPLAY_LATENCY_TEST");
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(APP_EVENT_PORT) };
    addr.sin_addr.s_addr = htonl(latency_test ? INADDR_ANY : INADDR_LOOPBACK);
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (srv < 0 || bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(srv, 8) < 0) {
        printf("[webos-app] can't listen on %d for app events\n", APP_EVENT_PORT);
        fflush(stdout);
        return NULL;
    }
    for (;;) {
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        int c = accept(srv, (struct sockaddr *)&peer, &peer_len);
        if (c < 0) continue;
        char req[2048];
        int n = recv(c, req, sizeof(req) - 1, 0);
        if (n <= 0) {
            close(c);
            continue;
        }
        req[n] = 0;
        /* "GET /<message>?<seq> HTTP/1.1" */
        char *msg = strchr(req, '/');
        if (!msg || strncmp(req, "GET ", 4) != 0) {
            close(c);
            continue;
        }
        msg++;
        msg[strcspn(msg, "? \r\n")] = 0;
        if (!strncmp(msg, "music/", 6)) {
            unsigned char pcm[WEBOS_MUSIC_RESPONSE_SIZE];
            int size = peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK) ?
                webos_music_read(msg + 6, pcm) : -1;
            send_http(c, size < 0 ? "410 Gone" : "200 OK",
                      "application/octet-stream", pcm, size < 0 ? 0 : size);
            close(c);
            continue;
        }
        if (!strncmp(msg, "music-meta/", 11)) {
            char metadata[WEBOS_MUSIC_METADATA_SIZE];
            int size = peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK) ?
                webos_music_read_metadata(msg + 11, metadata) : -1;
            send_http(c, size < 0 ? "410 Gone" : "200 OK",
                      "application/json; charset=utf-8", metadata, size < 0 ? 0 : size);
            close(c);
            continue;
        }
        if (!strncmp(msg, "music-art/", 10)) {
            size_t size = 0;
            const char *type = "application/octet-stream";
            unsigned char *artwork = peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK) ?
                webos_music_copy_artwork(msg + 10, &size, &type) : NULL;
            struct timeval timeout = { .tv_sec = 0, .tv_usec = 200000 };
            setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
            send_http(c, artwork ? "200 OK" : "404 Not Found", type, artwork, (int)size);
            free(artwork);
            close(c);
            continue;
        }
        if (latency_test && !strcmp(msg, "time")) {
            char body[32];
            send_http(c, "200 OK", "text/plain", body, snprintf(body, sizeof(body), "%lld", now_ms()));
            close(c);
            continue;
        }
        if (latency_test && !strcmp(msg, "clock")) {
            static char page[65536];
            FILE *f = fopen(latency_test, "r");
            int len = f ? (int)fread(page, 1, sizeof(page), f) : 0;
            if (f) fclose(f);
            send_http(c, "200 OK", "text/html", page, len);
            close(c);
            continue;
        }
        static const char reply[] = "HTTP/1.0 204 No Content\r\nConnection: close\r\n\r\n";
        send(c, reply, sizeof(reply) - 1, 0);
        close(c);
        url_decode(msg);
        pthread_mutex_lock(&r->lock);
        long long now = now_ms(), since = now - r->launch_ms, after_prime = -1;
        unsigned long stale = r->stale_inode;
        unsigned primed_drops = r->primed_drops;
        if (strstr(msg, "playbackNotificationInfo") && strstr(msg, "\"playing\"")) {
            if (r->primed_ms && !r->tv_showing) after_prime = now - r->primed_ms;
            r->tv_showing = 1;
        }
        pthread_mutex_unlock(&r->lock);
        printf("[webos-app] +%lld ms: %s\n", since, msg);
        if (after_prime >= 0) {
            udp_socket_t s;
            udp_port_scan(stale, &s);
            printf("[webos-video] picture %lld ms after replay, %u drops since\n",
                   after_prime, s.drops - primed_drops);
        }
        fflush(stdout);
    }
    return NULL;
}

video_renderer_t *video_renderer_gstreamer_init(logger_t *logger, video_renderer_config_t const *config) {
    video_renderer_webos_t *renderer;
    GError *error = NULL;

    renderer = calloc(1, sizeof(video_renderer_webos_t));
    assert(renderer);

    {
        struct sigaction sa;
        sa.sa_sigaction = crash_handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_SIGINFO;
        sigaction(SIGSEGV, &sa, NULL);
        sigaction(SIGABRT, &sa, NULL);
        sigaction(SIGTRAP, &sa, NULL);  /* G_DEBUG=fatal-criticals */
    }
    signal(SIGTERM, term_handler);
    signal(SIGINT, term_handler);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGUSR1, usr1_handler);

    gst_init(NULL, NULL);

    renderer->base.logger = logger;
    renderer->base.funcs = &video_renderer_webos_funcs;
    renderer->base.type = VIDEO_RENDERER_GSTREAMER;
    pthread_mutex_init(&renderer->lock, NULL);

    /* Debug: RPIPLAY_NO_AUDIO leaves audio out of the stream and the player,
     * to measure what the TV's A/V sync costs in latency */
    int no_audio = getenv("RPIPLAY_NO_AUDIO") != NULL;
    char launch[768];
    snprintf(launch, sizeof(launch),
             "appsrc name=video_source is-live=true format=time stream-type=0 ! "
             "h264parse config-interval=1 ! "
             "video/x-h264,stream-format=byte-stream,alignment=au ! mux. %s"
             "mpegtsmux name=mux ! rtpmp2tpay ! "
             "appsink name=rtp_sink sync=false async=false",
             no_audio ? "" :
             "appsrc name=audio_source is-live=true format=time stream-type=0 ! "
             "aacparse ! mux. ");
    printf("[webos-video] pipeline: %s\n", launch);
    renderer->pipeline = gst_parse_launch(launch, &error);
    if (error) {
        printf("[webos-video] pipeline failed: %s\n", error->message);
        g_error_free(error);
        if (renderer->pipeline) gst_object_unref(renderer->pipeline);
        free(renderer);
        return NULL;
    }

    renderer->appsrc = gst_bin_get_by_name(GST_BIN(renderer->pipeline), "video_source");
    GstCaps *caps = gst_caps_new_simple("video/x-h264",
        "stream-format", G_TYPE_STRING, "byte-stream",
        "alignment", G_TYPE_STRING, "au",
        NULL);
    g_object_set(renderer->appsrc, "caps", caps, NULL);
    gst_caps_unref(caps);

    renderer->audio_appsrc = gst_bin_get_by_name(GST_BIN(renderer->pipeline), "audio_source");
    if (renderer->audio_appsrc) {
        caps = gst_caps_new_simple("audio/mpeg",
            "mpegversion", G_TYPE_INT, 4,
            "stream-format", G_TYPE_STRING, "adts",
            "rate", G_TYPE_INT, WEBOS_AUDIO_RATE,
            "channels", G_TYPE_INT, WEBOS_AUDIO_CHANNELS,
            NULL);
        g_object_set(renderer->audio_appsrc, "caps", caps, NULL);
        gst_caps_unref(caps);
    }

    renderer->udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in tv = { .sin_family = AF_INET, .sin_port = htons(UDP_PORT) };
    tv.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (renderer->udp_fd < 0 || connect(renderer->udp_fd, (struct sockaddr *)&tv, sizeof(tv)) < 0)
        printf("[webos-video] can't create the RTP socket\n");
    renderer->rtp_sink = gst_bin_get_by_name(GST_BIN(renderer->pipeline), "rtp_sink");
    GstAppSinkCallbacks callbacks = { .new_sample = send_rtp };
    gst_app_sink_set_callbacks(GST_APP_SINK(renderer->rtp_sink), &callbacks, renderer, NULL);

    pthread_t events;
    if (pthread_create(&events, NULL, app_event_thread, renderer) == 0)
        pthread_detach(events);
    pthread_t screen;
    if (getuid() == 0 && pthread_create(&screen, NULL, screen_thread, renderer) == 0)
        pthread_detach(screen);

    printf("[webos-video] init complete\n");
    fflush(stdout);
    return &renderer->base;
}

/* The app's HTTP endpoint remains available in idle and ALAC mode. Only
 * mirroring needs the GStreamer elements and their streaming threads. */
static int start_mirror_pipeline(video_renderer_webos_t *r) {
    r->send_due_us = 0;
    GstStateChangeReturn ret = gst_element_set_state(r->pipeline, GST_STATE_PLAYING);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        gst_element_set_state(r->pipeline, GST_STATE_NULL);
        return 0;
    }
    gst_element_get_state(r->pipeline, NULL, NULL, GST_SECOND);
    r->clock = gst_element_get_clock(r->pipeline);
    r->pipeline_running = 1;
    printf("[webos-video] PLAYING returned %d, clock %p\n", ret, (void*)r->clock);
    fflush(stdout);
    return 1;
}

static void stop_mirror_pipeline(video_renderer_webos_t *r) {
    if (!r->pipeline_running) return;
    r->pipeline_running = 0;
    r->submitted_video = 0;
    gst_element_set_state(r->pipeline, GST_STATE_NULL);
    if (r->clock) {
        gst_object_unref(r->clock);
        r->clock = NULL;
    }
    printf("[webos-video] stopped mirror pipeline and released media queues\n");
    fflush(stdout);
}

static void video_renderer_webos_render_buffer(video_renderer_t *renderer, raop_ntp_t *ntp, unsigned char *data, int data_len, uint64_t pts, int type) {
    video_renderer_webos_t *r = (video_renderer_webos_t *)renderer;

    if (data_len == 0) return;

    pthread_mutex_lock(&r->lock);

    if (!r->pipeline_running) {
        pthread_mutex_unlock(&r->lock);
        return;
    }
    /* Covers a stream whose TV player was closed. */
    if (!r->app_launched)
        launch_app(r);

    /* Keep codec config and the current GOP */
    GstBuffer *cached = gst_buffer_new_and_alloc(data_len);
    assert(cached != NULL);
    gst_buffer_fill(cached, 0, data, data_len);
    if (type == 0) {
        if (r->sps_pps) gst_buffer_unref(r->sps_pps);
        r->sps_pps = cached;
        /* The TV player can't follow a picture size change (rotation), so
         * give it a fresh pipeline. It is always launched as 1920x1080. */
        int w, h;
        if (sps_size(data, data_len, &w, &h)) {
            if (w != r->stream_width || h != r->stream_height) {
                printf("[webos-video] stream size %dx%d -> %dx%d\n",
                       r->stream_width, r->stream_height, w, h);
                fflush(stdout);
                int was_streaming = r->stream_width != 0;
                r->stream_width = w;
                r->stream_height = h;
                /* One restart at a time: overlapping ones left the TV's
                 * decoder stuck on black */
                if (was_streaming && r->app_launched) {
                    if (r->tv_ready)
                        restart_tv_pipeline(r);
                    else
                        r->restart_pending = 1;
                }
            }
        }
    } else {
        if (is_idr(data, data_len)) {
            gop_clear(r);
            r->gop_valid = 1;
        } else if (r->gop_count == GOP_MAX_BUFFERS || r->gop_bytes + data_len > GOP_MAX_BYTES) {
            /* Frames after this are useless without the IDR being dropped,
             * so cache nothing until the next one */
            printf("[webos-video] GOP cache full, dropping it until the next keyframe\n");
            fflush(stdout);
            gop_clear(r);
            r->gop_valid = 0;
        }
        if (r->gop_valid) {
            r->gop[r->gop_count++] = gst_buffer_ref(cached);
            r->gop_bytes += data_len;
        }
    }

    if (!r->tv_ready) {
        long long now = now_ms();
        if (now - r->last_ready_check >= TV_READY_POLL_MS) {
            r->last_ready_check = now;
            check_ready(r, now);
        }
        /* Became ready mid-stream: the current frame is already in the GOP.
         * If the picture size changed while it started, restart again. */
        if (r->tv_ready && r->restart_pending)
            restart_tv_pipeline(r);
        else if (r->tv_ready)
            prime(r);
    } else if (prime_requested) {
        prime_requested = 0;
        prime(r);
    } else if (r->primed_ms && !r->tv_showing &&
               now_ms() - r->primed_ms > (r->replays ? PICTURE_TIMEOUT_MS : REPLAY_RETRY_MS)) {
        udp_socket_t s;
        udp_port_scan(r->stale_inode, &s);
        int replay = r->replays < REPLAYS_BEFORE_RESTART;
        printf("[webos-video] no picture %lld ms after replay (TV socket %u bytes queued, %u drops since), %s\n",
               now_ms() - r->primed_ms, s.rx_queue, s.drops - r->primed_drops,
               replay ? "replaying again" : "restarting TV pipeline");
        fflush(stdout);
        if (replay) {
            r->replays++;
            prime(r);
        } else {
            restart_tv_pipeline(r);
        }
    } else if (r->need_idr) {
        /* The current frame is cached only if it was an IDR */
        if (r->gop_valid && r->gop_count == 1) {
            r->need_idr = 0;
            prime(r);
        }
    } else {
        push(r, gst_buffer_copy(cached));
    }
    if (r->tv_ready)
        log_stats(r, time(NULL));
    if (type != 0)
        gst_buffer_unref(cached);   /* the GOP holds its own reference */
    pthread_mutex_unlock(&r->lock);
}

/* Audio only flows while video is being sent: mpegtsmux waits for both
 * inputs, so audio queued outside a session would pile up in appsrc. */
static int mirror_audio_active(const video_renderer_webos_t *r) {
    return r->pipeline_running && r->tv_ready && r->submitted_video && r->audio_appsrc;
}

int video_renderer_webos_audio_active(video_renderer_t *renderer) {
    video_renderer_webos_t *r = (video_renderer_webos_t *)renderer;
    pthread_mutex_lock(&r->lock);
    int active = mirror_audio_active(r);
    pthread_mutex_unlock(&r->lock);
    return active;
}

void video_renderer_webos_push_audio(video_renderer_t *renderer, const unsigned char *adts, int len) {
    video_renderer_webos_t *r = (video_renderer_webos_t *)renderer;
    pthread_mutex_lock(&r->lock);
    if (!mirror_audio_active(r) || !source_has_room(r->audio_appsrc, len, AUDIO_QUEUE_MAX_BYTES)) {
        pthread_mutex_unlock(&r->lock);
        return;
    }

    GstBuffer *buffer = gst_buffer_new_and_alloc(len);
    gst_buffer_fill(buffer, 0, adts, len);
    stamp(r, buffer);
    if (gst_app_src_push_buffer(GST_APP_SRC(r->audio_appsrc), buffer) == GST_FLOW_OK)
        r->audio_pushed++;
    pthread_mutex_unlock(&r->lock);
}

void video_renderer_webos_flush(video_renderer_t *renderer) {
}

void video_renderer_webos_destroy(video_renderer_t *renderer) {
    video_renderer_webos_t *r = (video_renderer_webos_t *)renderer;
    stop_mirror_pipeline(r);
    gst_object_unref(r->appsrc);
    if (r->audio_appsrc) gst_object_unref(r->audio_appsrc);
    gst_object_unref(r->rtp_sink);
    gst_object_unref(r->pipeline);
    if (r->udp_fd >= 0) close(r->udp_fd);
    if (r->app_launched) close_app(r);
    gop_clear(r);
    if (r->sps_pps) gst_buffer_unref(r->sps_pps);
    pthread_mutex_destroy(&r->lock);
    free(renderer);
}

/* Called with +1 on a mirroring SETUP and -1 on its teardown. */
void video_renderer_webos_update_background(video_renderer_t *renderer, int type) {
    video_renderer_webos_t *r = (video_renderer_webos_t *)renderer;
    pthread_mutex_lock(&r->lock);
    if (type > 0) {
        r->connections++;
        if (!r->pipeline_running && !start_mirror_pipeline(r)) {
            printf("[webos-video] could not start mirror pipeline\n");
            pthread_mutex_unlock(&r->lock);
            return;
        }
        if (!r->app_launched) {
            wake_screen();
            launch_app(r);
            pthread_mutex_unlock(&r->lock);

            /* Hold this connection until the TV can decode the first IDR */
            int ready = 0;
            for (int i = 0; i < TV_READY_TIMEOUT_SECONDS * 10 && !ready; i++) {
                usleep(100000);
                pthread_mutex_lock(&r->lock);
                check_ready(r, now_ms());
                ready = r->tv_ready;
                pthread_mutex_unlock(&r->lock);
            }
            if (!ready) {
                printf("[webos-video] TV pipeline not ready after %ds, continuing\n",
                       TV_READY_TIMEOUT_SECONDS);
                pthread_mutex_lock(&r->lock);
                int never_bound = !r->bound_ms;
                pthread_mutex_unlock(&r->lock);
                if (never_bound) {
                    /* LG's pipeline is stuck (webOS 2: after a bus permission
                     * reload), so say so instead of a black screen */
                    char payload[160];
                    snprintf(payload, sizeof(payload),
                             "{\"id\":\"" APP_ID "\",\"params\":{\"notice\":\"restart\",\"rooted\":%s}}",
                             getuid() == 0 ? "true" : "false");
                    notice_ms = now_ms();
                    luna_send("luna://com.webos.applicationManager/launch", payload);
                }
                fflush(stdout);
            }
            return;
        }
    } else if (type < 0 && r->connections > 0) {
        r->connections--;
        if (r->connections == 0) {
            stop_mirror_pipeline(r);
            if (r->app_launched) close_app(r);
            /* iOS may drop the connection while the user types the code:
             * keep the code on screen for its reconnect */
            if (pending_pin[0] && now_ms() - pending_pin_ms < PIN_SHOWN_MS) {
                char pin[sizeof(pending_pin)];
                long long since = pending_pin_ms;
                strcpy(pin, pending_pin);
                webos_show_pin(pin);
                pending_pin_ms = since;
            } else {
                pending_pin[0] = 0;
                restore_screen();
            }
            gop_clear(r);
            r->gop_valid = 0;
            audio_renderer_webos_session_end();
            r->stream_width = r->stream_height = 0;
            if (r->sps_pps) {
                gst_buffer_unref(r->sps_pps);
                r->sps_pps = NULL;
            }
        }
    }
    pthread_mutex_unlock(&r->lock);
}

static const video_renderer_funcs_t video_renderer_webos_funcs = {
    .render_buffer = video_renderer_webos_render_buffer,
    .flush = video_renderer_webos_flush,
    .destroy = video_renderer_webos_destroy,
    .update_background = video_renderer_webos_update_background,
};
