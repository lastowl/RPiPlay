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

#include "video_renderer_webos.h"
#include "music_status.h"
#include "webos_av.h"
#ifdef RPIPLAY_SMP_LIVE
#include "smp_live.h"
#endif
#include "photo_orientation.h"
#include "mirror_test.h"
#include "mirror_ts.h"
#include "mirror_ready.h"
#include "hevc_timing.h"
#include <assert.h>
#include <math.h>
#include <errno.h>
#define PHOTO_SLOTS 3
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
#include "mirror_pad.h"
#include <sys/wait.h>
#include <grp.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define APP_ID "com.rpiplay.airplay"
#define UDP_PORT 5000

/* Launch on the first mirrored buffer. iOS may send only one keyframe
 * during startup, so cache the codec config and every frame since the
 * last IDR. Replay this group ("prime") once the new TV pipeline
 * becomes ready. A replay is repeated only if the TV shows nothing: with an
 * audio track the TV plays every replayed frame in A/V sync mode, so repeated
 * replays queue up seconds of stale video. */
#define GOP_MAX_BUFFERS 600
#define GOP_MAX_BYTES (8 * 1024 * 1024)
#define TV_READY_POLL_MS 100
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

static void usr2_handler(int sig) {
    (void)sig;
    prime_requested = 2;    /* kill -USR2 <pid> restarts the player with no GOP: needs a new keyframe */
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

typedef struct video_renderer_webos_s {
    video_renderer_t base;
    GstElement *appsrc, *audio_appsrc, *rtp_sink, *pipeline;
    GstClock *clock;
    pthread_mutex_t lock;
    mirror_pad_t pad;
    int udp_fd;                /* RTP to the TV pipeline */
    long long send_due_us;     /* pacing: when the bytes sent so far are due */

    int connections;
    int app_launched;
#ifdef RPIPLAY_SMP_LIVE
    smp_live *live;
#endif
    int hevc;
    int mirror_probe_active;
    int mirror_failed;
    int fast_ts;              /* own AVC transport and exact video PES lengths; default */
    mirror_ts_t transport;
    int timed_replay;          /* preserve UHD30 startup frame timing */
    GstClockTime last_video_pts;
    int tv_ready;              /* TV pipeline bound to UDP_PORT and settled */
    long long launch_ms;       /* when the app was last (re)launched */
    mirror_ready_t ready;
    unsigned long stale_inode; /* socket of the pipeline being replaced, 0 once closed */
    int restart_pending;       /* size changed while a pipeline was starting */
    long long primed_ms;       /* when the GOP was replayed to the current pipeline, 0 if not */
    unsigned primed_drops;     /* the TV socket's drop count at that replay */
    int replays;               /* extra replays to the current pipeline */
    int tv_showing;            /* the app reported umediaserver "playing" */
    int need_idr;              /* nothing decodable cached; wait for the next IDR */
    long long key_wait_ms;     /* when the wait for a new IDR began, or 0 */
    int gop_valid;             /* gop[0] is an IDR */

    /* Debug: with RPIPLAY_DUMP_DIR set, each prime and the frames after it
     * are written to <dir>/prime-N.h264 */
    FILE *dump;
    int dump_frames_left, dump_count;
    long long last_ready_check;

    /* Stats, logged every STATS_SECONDS while streaming */
    long long last_stats, input_start;
    long long mirror_over;      /* us, when the picture ended, 0 while there is one */
    const void *mirror_source;  /* the timing source of the stream, one for each connection */
    int covered;                /* a video plays over a stream that was there before it */
    unsigned input_count;
    int audio_level_buffers;
    unsigned video_pushed, audio_pushed;
    unsigned audio_dropped;    /* audio frames dropped because the app-src was behind */

    int width, height;         /* size the TV player is launched with */
    int stream_width, stream_height; /* current H.264 picture size */
    int play_url_mode;         /* /play URL mode instead of miracast */
    char play_url[1024];
    video_owner_t owner;
    music_status_t music;
    webos_music_snapshot_t music_snapshot;
    GstBuffer *photo;
    unsigned orientation;
    struct {
        GstBuffer *bytes;
        unsigned orientation;
        video_owner_t owner;
        char key[128];
    } photos[PHOTO_SLOTS];
    unsigned photo_next;
    video_status_t status;
    char token[33];
    int fractional, rate;
    unsigned serial;
    char tracks[512];           /* JSON choice for the page, "" for none */
    unsigned tracks_serial;     /* the same choice may be made again */
    video_tracks_t playing_tracks;      /* what the page says it plays */
    double seek;
    long long last_update, seek_until;
    pid_t hls_pid;
    int hls_fd;
    double play_start;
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

#include "music_saver.h"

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

/* LG's screensaver is an app in a window above ours, and turnOnScreen only
 * works from "Screen Off", so it must be closed to show anything. */
static void close_screensaver(void) {
    if (webos_bus_helper()) return;   /* closeByAppId needs root */
    luna_send("luna://com.webos.applicationManager/closeByAppId", "{\"id\":\"com.webos.app.screensaver\"}");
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
    if (pin && ok) {
        wake_screen();
        close_screensaver();
    }
    luna_send("luna://com.webos.applicationManager/launch", payload);
}

static void json_escape(char *dst, size_t cap, const char *src) {
    size_t o = 0;
    for (; src && *src && o + 2 < cap; src++) {
        if (*src == '"' || *src == '\\')
            dst[o++] = '\\';
        dst[o++] = *src;
    }
    dst[o] = 0;
}

static void stop_hls(video_renderer_webos_t *r) {
    if (!r->hls_pid) return;
    close(r->hls_fd);
    pid_t pid = r->hls_pid;
    r->hls_pid = 0;
    for (int i = 0; i < 10; i++) {
        int rc = waitpid(pid, NULL, WNOHANG);
        if (rc == pid || (rc < 0 && errno == ECHILD)) return;
        usleep(10000);
    }
    kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
}

/* An administrator may opt in one additional LAN media origin, e.g. a
 * separate HTTP server used by iPhone Safari. Never follow a host supplied
 * solely by the phone. Pass the validated literal to the same-origin helper. */
static int configured_hls_origin(const char *dir, const char *url, char *ip) {
    char path[1100], origin[64], host[INET_ADDRSTRLEN], port[6], extra;
    snprintf(path, sizeof(path), "%s/hls-origin", dir);
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat st;
    ssize_t n = -1;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && !st.st_uid &&
        !(st.st_mode & 022) && st.st_size > 0 && st.st_size < sizeof(origin))
        n = read(fd, origin, st.st_size);
    close(fd);
    if (n <= 0 || n != st.st_size || memchr(origin, 0, n)) return 0;
    if (origin[n-1] == '\n') n--;
    origin[n] = 0;
    if (sscanf(origin, "http://%15[0-9.]:%5[0-9]%c", host, port, &extra) != 2 ||
        port[0] == '0' || atoi(port) < 1024 || atoi(port) > 65535 ||
        strncmp(url, origin, n) || url[n] != '/') return 0;
    struct in_addr addr;
    if (inet_pton(AF_INET, host, &addr) != 1) return 0;
    uint32_t a = ntohl(addr.s_addr);
    if ((a >> 24) != 10 && (a >> 20) != 0xac1 && (a >> 16) != 0xc0a8) return 0;
    strcpy(ip, host);
    return 1;
}

/* A video that only the sender can read comes through our own relay, fcup.js. */
static int relay_url(const char *url) {
    int port = 0, end = 0;
    char token[33];
    return sscanf(url, "http://127.0.0.1:%5d/%32[0-9a-f]/0.m3u8%n", &port, token, &end) == 2 &&
           port >= 1024 && port <= 65535 && strlen(token) == 32 && end && !url[end];
}

/* A link whose name says it is something else than a playlist. Others, like
 * /play?id=1 or stream.php, can be one, and the helper looks at the content. */
static int named_media(const char *url, size_t n) {
    static const char *const type[] = {"mp4", "m4v", "mov", "m4a", "mp3", "aac", "wav", "flac", "ts", "m2ts",
        "mkv", "webm", "avi", "mpg", "mpeg", "3gp", "ogg", "mpd", "jpg", "jpeg", "png"};
    size_t dot = n;
    while (dot && url[dot-1] != '.' && url[dot-1] != '/') dot--;
    if (!dot || url[dot-1] != '.') return 0;
    for (size_t i = 0; i < sizeof(type)/sizeof(*type); i++)
        if (strlen(type[i]) == n-dot && !strncasecmp(url+dot, type[i], n-dot)) return 1;
    return 0;
}

/* A video file may be fragmented, which LG's player cannot read. */
static int film(const char *url, size_t n) {
    return n >= 4 && (!strncasecmp(url+n-4, ".mp4", 4) || !strncasecmp(url+n-4, ".m4v", 4) || !strncasecmp(url+n-4, ".mov", 4));
}

/* The web player asks for the
 * result asynchronously so segment indexing never blocks AirPlay controls. */
static int start_hls(video_renderer_webos_t *r) {
    char ip[INET_ADDRSTRLEN], prefix[40], dir[1024], request[1100], reply[16];
    /* The helper reads from a sender over IPv4 only. For an IPv6 sender it
     * still takes https and the configured origin, which name no sender. */
    if (!r->token[0] || (r->owner.length != 4 && r->owner.length != 16)) return 0;
    prefix[0] = 0;
    if (r->owner.length == 4) {
        if (r->owner.peer[0] == 127 || !inet_ntop(AF_INET, r->owner.peer, ip, sizeof(ip))) return 0;
        snprintf(prefix, sizeof(prefix), "http://%s:", ip);
    }
    int relay = relay_url(r->play_url);
    int from_sender = prefix[0] && !strncmp(r->play_url, prefix, strlen(prefix));
    size_t n = strcspn(r->play_url, "?#");
    int tls = !strncmp(r->play_url, "https://", 8);
    /* Only inspect clear M4A served directly by the connected sender. */
    int m4a = !tls && n >= 4 && !strncasecmp(r->play_url+n-4, ".m4a", 4) && from_sender;
    if ((!tls && strncmp(r->play_url, "http://", 7)) || n < 5 ||
        (!m4a && !((tls || from_sender) && film(r->play_url, n)) && named_media(r->play_url, n)) || strpbrk(r->play_url, "\r\n")) return 0;
    ssize_t len = readlink("/proc/self/exe", dir, sizeof(dir)-10);
    if (len <= 0 || len >= sizeof(dir)-10) return 0;
    dir[len] = 0;
    char *slash = strrchr(dir, '/');
    if (!slash) return 0;
    strcpy(slash, "/perch");
    if (tls) strcpy(ip, "https");
    else if (relay) strcpy(ip, "127.0.0.1");
    else if (!from_sender && !configured_hls_origin(dir, r->play_url, ip)) return 0;
    int pair[2];
    long limit = sysconf(_SC_OPEN_MAX);
    if (limit < 0 || socketpair(AF_UNIX, SOCK_STREAM|SOCK_CLOEXEC, 0, pair)) return 0;
    /* "Digital Sound Out: Auto" hands Dolby to the sound system undecoded. */
    char sound[512] = {0};
    int dolby = webos_bus_call("luna://com.webos.settingsservice/getSystemSettings",
                               "{\"category\":\"sound\",\"keys\":[\"soundOutputDigital\"]}",
                               sound, sizeof(sound), 800) && strstr(sound, "\"auto\"");
    pid_t pid = fork();
    if (!pid) {
        if (dup2(pair[1], 0) < 0 || dup2(pair[1], 1) < 0) _exit(126);
        for (int fd = 3; fd < limit; fd++) close(fd);
        if (!getuid() && (setgroups(0,NULL) || setgid(65534) || setuid(65534))) _exit(126);
        if (chdir(dir)) _exit(126);
        execl("/usr/bin/node", "node", "hls-ts.js", ip, dolby ? "dolby" : (char *)NULL, (char *)NULL);
        _exit(127);
    }
    close(pair[1]);
    if (pid < 0) { close(pair[0]); return 0; }
    r->hls_pid = pid;
    r->hls_fd = pair[0];
    int size = snprintf(request, sizeof(request), "%s %s\n", r->token, r->play_url);
    struct pollfd p = {pair[0], POLLIN, 0};
    if (send(pair[0], request, size, MSG_NOSIGNAL) == size && poll(&p, 1, 1500) > 0) {
        len = recv(pair[0], reply, sizeof(reply)-1, 0);
        if (len > 1 && reply[len-1] == '\n') {
            reply[len-1] = 0;
            int port = atoi(reply);
            if (port >= 1024 && port <= 65535) return port;
        }
    }
    stop_hls(r);
    return 0;
}

static void send_mirror_packet(void *ctx, const unsigned char *packet, unsigned size) {
    video_renderer_webos_t *r = ctx;
    if (!pad_forward(&r->pad, packet, size)) send(r->udp_fd, packet, size, 0);
}

static void launch_app(video_renderer_webos_t *r) {
    char payload[2048];
    if (!r->width) {
        r->width = 1920;
        r->height = 1080;
    }
    if (r->music.owner) {
        snprintf(payload, sizeof(payload),
                 "{\"id\":\"" APP_ID "\",\"params\":{\"musicToken\":\"%s\"}}", r->music.token);
    } else if (r->photo) {
        snprintf(payload, sizeof(payload),
                 "{\"id\":\"" APP_ID "\",\"params\":{\"photoToken\":\"%s\"}}", r->token);
    } else if (r->play_url_mode && r->play_url[0]) {
        char esc[1200];
        json_escape(esc, sizeof(esc), r->play_url);
        snprintf(payload, sizeof(payload),
                 "{\"id\":\"" APP_ID "\",\"params\":{\"testFile\":\"%s\",\"urlMode\":true,"
                 "\"playbackToken\":\"%s\",\"hlsPort\":%d,\"fractional\":%d,\"startPosition\":%.6f,\"width\":%d,\"height\":%d}}",
                 esc, r->token, start_hls(r), r->fractional, r->play_start, r->width, r->height);
        printf("[webos-video] launching URL player: %s\n", r->play_url);
        fflush(stdout);
    } else {
        enum mirror_probe profile = mirror_profile();
        enum mirror_probe test = mirror_test_profile();
        r->mirror_probe_active = test != MIRROR_NORMAL;
        pad_open(&r->pad, r->hevc, r->stream_width, r->stream_height);
        if (r->hevc || r->fast_ts) {
            r->transport = (mirror_ts_t){ .send_packet = send_mirror_packet,
                .ctx = r, .audio = r->audio_appsrc != NULL,
                .avc = !r->hevc, .bounded_video = r->fast_ts };
        }
        int fps = (r->hevc || profile == MIRROR_HEVC60 || profile == MIRROR_QHD60 || profile == MIRROR_HD60 || profile == MIRROR_UHD60) ? 60 : 30;
        /* By the stream, not the setting: after a quality change a sender keeps
         * H.264 at the new size, whichever codec the new choice prefers. */
        int uhd = !r->hevc &&
                  (r->stream_width > 1920 || r->stream_height > 1920) &&
                  (long long)r->stream_width * r->stream_height > 1920 * 1080;
        r->timed_replay = r->hevc || r->fast_ts || (uhd && profile == MIRROR_UHD30);
        int width = (uhd || r->hevc) ? 3840 : r->width;
        int height = (uhd || r->hevc) ? 2160 : r->height;
        printf("[webos-video] mirror player %dx%d fps=%d probe=%d\n",width,height,fps,test);
        snprintf(payload, sizeof(payload),
                 "{\"id\":\"" APP_ID "\",\"params\":{\"udpPort\":%d,\"width\":%d,\"height\":%d,\"framerate\":%d,"
                 "\"mirrorCodec\":\"%s\",\"audioCodec\":\"%s\",\"audioRate\":%d,\"audioChannels\":%d,\"clock\":%s}}",
                 UDP_PORT, width, height, fps, r->hevc ? "H265" : "H264", r->audio_appsrc ? "AAC" : "none",
                 WEBOS_AUDIO_RATE, WEBOS_AUDIO_CHANNELS,
                 (test || getenv("RPIPLAY_LATENCY_TEST")) ? "true" : "false");
    }
    close_screensaver();
    luna_send("luna://com.webos.applicationManager/launch", payload);
    r->app_launched = 1;
    r->tv_ready = 0;
    r->restart_pending = 0;
    r->primed_ms = 0;
    r->replays = 0;
    r->need_idr = 0;
    r->launch_ms = now_ms();
    r->ready.inode = 0;  /* keep the retry budget across relaunch */
    r->stale_inode = 0;
    r->last_ready_check = 0;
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
    /* A photo, video or mirror replacing music revokes pending old polls. */
    music_status_end(&r->music, r->music.owner);
    music_saver_update(0);
    r->music_snapshot = NULL;
    pad_close(&r->pad);
    r->pad.state = PAD_LOCAL;
    if (r->mirror_failed && mirror_profile_fallback())
        printf("[mirror-profile] HEVC playing error in Auto, using 1080p60 AVC until receiver restart\n");
    r->mirror_failed = 0;
    stop_hls(r);
    /* closeByAppId is on the private bus only: without root (webos_bus_helper)
     * the app's service gets "Unknown method", so the player is relaunched
     * with "close" and closes itself. */
#ifdef RPIPLAY_SMP_LIVE
    if (r->live) {
        smp_live_close(r->live); /* EOF releases the native window. */
        r->live = NULL;
    } else
#endif
    if (webos_bus_helper())
        luna_send("luna://com.webos.applicationManager/launch", "{\"id\":\"" APP_ID "\",\"params\":{\"close\":true}}");
    else
        luna_send("luna://com.webos.applicationManager/closeByAppId", "{\"id\":\"" APP_ID "\"}");
    r->app_launched = 0;
    r->tv_ready = 0;
    r->ready = (mirror_ready_t){0};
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
    if (!f) return -1;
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

static void restart_tv_pipeline(video_renderer_webos_t *r);

/* Call with the lock held. */
static void check_ready(video_renderer_webos_t *r, long long now) {
    if (r->tv_ready) return;
    udp_socket_t s;
    int stale_bound = udp_port_scan(r->stale_inode, &s);
    if (stale_bound < 0) {
        /* An unreadable socket table cannot confirm the old one closed. */
        r->ready.inode = 0;
        return;
    }
    if (r->stale_inode && !stale_bound) {
        printf("[webos-video] old pipeline's socket closed (%lld ms after launch)\n", now - r->launch_ms);
        fflush(stdout);
        r->stale_inode = 0;
    }
    if (s.inode && s.inode != r->ready.inode) {
        printf("[webos-video] TV pipeline listening on %d (%lld ms after launch)\n",
               UDP_PORT, now - r->launch_ms);
        fflush(stdout);
    }
    enum mirror_readiness action = mirror_check_socket(&r->ready, s.inode,
        stale_bound, now, r->launch_ms, r->gop_count > 0);
    if (action == MIRROR_RELAUNCH) {
        printf("[webos-video] no new TV socket after %lld ms, retrying once\n", now - r->launch_ms);
        restart_tv_pipeline(r);
    } else if (action == MIRROR_READY) {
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
    r->gop_valid = 0;
}

/* The decoder retains its old geometry even after the replay cache fills.
 * A format change always invalidates that decoder. Serialize quick rotations
 * while the previous player is still releasing its UDP socket. */
static void mirror_format_changed(video_renderer_webos_t *r) {
    gop_clear(r);
    r->gop_valid = 0;
    if (!r->app_launched) return;
    if (r->tv_ready)
        restart_tv_pipeline(r);
    else
        r->restart_pending = 1;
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

static int hevc_key(const unsigned char *data, int len) {
    for (int i=0; i+4<len; i++) {
        if (data[i] || data[i+1] || data[i+2]!=1) continue;
        unsigned nal=(data[i+3]>>1)&63;
        if (nal>=16 && nal<=21) return 1;
    }
    return 0;
}

static int is_idr(unsigned char *data, int data_len);

static void push(video_renderer_webos_t *r, GstBuffer *buffer) {
    if (r->hevc || r->fast_ts) {
        GstMapInfo map;
        if (gst_buffer_map(buffer,&map,GST_MAP_READ)) {
            int key=r->hevc ? hevc_key(map.data,map.size) : is_idr(map.data,map.size);
            /* Keep VPS/SPS/PPS and the first slice in one PES, as in the
             * verified HEVC transport. Never collapse a cached GOP to one PTS. */
            uint64_t tick=GST_BUFFER_PTS_IS_VALID(buffer) ?
                gst_util_uint64_scale(GST_BUFFER_PTS(buffer),90000,GST_SECOND) : r->transport.clock;
            if (tick < r->transport.clock) tick=r->transport.clock;
            GstMapInfo cfg;
            if (key && r->sps_pps && gst_buffer_map(r->sps_pps,&cfg,GST_MAP_READ)) {
                unsigned char *au=malloc(cfg.size+map.size);
                if (au) {
                    memcpy(au,cfg.data,cfg.size);
                    memcpy(au+cfg.size,map.data,map.size);
                    mts_write(&r->transport,0,au,cfg.size+map.size,tick,1);
                    free(au);
                }
                gst_buffer_unmap(r->sps_pps,&cfg);
            } else {
                mts_write(&r->transport,0,map.data,map.size,tick,key);
            }
            gst_buffer_unmap(buffer,&map);
            r->video_pushed++;
        }
        gst_buffer_unref(buffer);
        return;
    }
    dump_buffer(r, buffer);
    if (!r->timed_replay || !GST_BUFFER_PTS_IS_VALID(buffer) ||
        GST_BUFFER_PTS(buffer) < r->last_video_pts)
        stamp(r, buffer);
    r->last_video_pts = GST_BUFFER_PTS(buffer);
    gst_app_src_push_buffer(GST_APP_SRC(r->appsrc), buffer);
    r->video_pushed++;
}

/* Call with the lock held. Shows whether data backs up on our side. */
static void log_stats(video_renderer_webos_t *r, long long now) {
    if (now - r->last_stats < STATS_SECONDS * 1000LL) return;
    guint64 vq = 0, aq = 0;
    g_object_get(r->appsrc, "current-level-bytes", &vq, NULL);
    if (r->audio_appsrc) g_object_get(r->audio_appsrc, "current-level-bytes", &aq, NULL);
    udp_socket_t s;
    udp_port_scan(r->stale_inode, &s);
    printf("[webos-stats] %lds: video %u frames, queued %llu B | audio %u frames (%u dropped), queued %llu B"
           " | TV socket %u B, %u drops\n",
           (long)((now - r->last_stats) / 1000), r->video_pushed, (unsigned long long)vq,
           r->audio_pushed, r->audio_dropped, (unsigned long long)aq, s.rx_queue, s.drops);
    fflush(stdout);
    r->video_pushed = r->audio_pushed = r->audio_dropped = 0;
    r->last_stats = now;
}

/* Replay codec config + GOP to the TV pipeline. It must be followed by more
 * frames: the TV's demuxer holds each frame until the next one starts, and
 * an IDR sent on its own was never shown. (libpf-miracastplugin also flushes
 * its UDP socket on play, but only when resuming from pause, not on a new
 * pipeline's first play.) The cache keeps its own buffers; pushes get
 * copies. Call with the lock held. */
static void prime(video_renderer_webos_t *r) {
    r->input_start=0;
    r->input_count=0;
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
    /* Give the config the first frame's timestamp. Retrying an already
     * submitted GOP must never move the running transport clock backwards. */
    if (r->timed_replay && r->clock) {
        GstClockTime first = GST_BUFFER_PTS(r->gop[0]);
        GstClockTime last = GST_BUFFER_PTS(r->gop[r->gop_count-1]);
        printf("[mirror-input] cached %d frames span=%llu ms previous=%llu first=%llu ms\n",
               r->gop_count, (unsigned long long)((last-first)/GST_MSECOND),
               (unsigned long long)(r->last_video_pts/GST_MSECOND),
               (unsigned long long)(first/GST_MSECOND));
    }
    if (!r->hevc && !r->fast_ts && r->sps_pps) {
        GstBuffer *config = gst_buffer_copy(r->sps_pps);
        if (r->timed_replay)
            GST_BUFFER_PTS(config) = GST_BUFFER_DTS(config) = GST_BUFFER_PTS(r->gop[0]);
        push(r, config);
    }
    for (int i = 0; i < r->gop_count; i++)
        push(r, gst_buffer_copy(r->gop[i]));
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
    while (zeros < 32 && bits_u(b, 1) == 0) zeros++;
    if (zeros == 32) return 0;
    return ((1u << zeros) - 1) + bits_u(b, zeros);
}

static int bits_se(bits_t *b) {
    unsigned v = bits_ue(b);
    return (v & 1) ? (int)((v + 1) / 2) : -(int)(v / 2);
}

/* Read HEVC SPS dimensions including the conformance window. */
static void hevc_dimensions(const unsigned char *data, int len, int *width, int *height) {
    int i=0;
    while (i+5<len && (data[i] || data[i+1] || data[i+2]!=1 || ((data[i+3]>>1)&63)!=33)) i++;
    bits_t b={0};
    for (i+=5;i<len && b.len<(int)sizeof(b.rbsp);i++) {
        if (i>=2 && !data[i-2] && !data[i-1]) {
            if (data[i]==1) break;
            if (data[i]==3) continue;
        }
        b.rbsp[b.len++]=data[i];
    }
    bits_u(&b,4);
    int layers=bits_u(&b,3);
    b.pos+=1+96; /* nesting and general profile_tier_level */
    unsigned flags=layers?bits_u(&b,16):0;
    for (int j=0;j<layers;j++,flags<<=2) {
        if (flags&0x8000) b.pos+=88;
        if (flags&0x4000) b.pos+=8;
    }
    bits_ue(&b);
    unsigned chroma=bits_ue(&b);
    if (chroma==3) bits_u(&b,1);
    unsigned w=bits_ue(&b);
    unsigned h=bits_ue(&b);
    if (bits_u(&b,1)) {
        unsigned left=bits_ue(&b);
        unsigned right=bits_ue(&b);
        unsigned top=bits_ue(&b);
        unsigned bottom=bits_ue(&b);
        w-=(left+right)*((chroma==1 || chroma==2)?2:1);
        h-=(top+bottom)*(chroma==1?2:1);
    }
    if (b.pos<=b.len*8 && w && h && w<=8192 && h<=8192) {
        *width=w;
        *height=h;
    }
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
            if (b.len+2 > (int)sizeof(b.rbsp)) return 0;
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

static void send_all(int c, const char *p, int len) {
    while (len > 0) {
        ssize_t n = send(c, p, len, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        p += n;
        len -= n;
    }
}

static void send_http(int c, const char *type, const char *body, int len) {
    char head[256];
    int n = snprintf(head, sizeof(head),
                     "HTTP/1.0 200 OK\r\nContent-Type: %s\r\nContent-Length: %d\r\n"
                     "Access-Control-Allow-Origin: *\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                     type, len);
    send_all(c, head, n);
    send_all(c, body, len);
}

/* Never hold the player lock across a potentially slow JPEG transfer. */
static void serve_photo(video_renderer_webos_t *r, int c, const char *path) {
    struct sockaddr_in peer;
    socklen_t size = sizeof(peer);
    char token[33], body[32];
    unsigned id = 0, current = 0, orientation = 1;
    GstBuffer *image = NULL;
    if (getpeername(c, (struct sockaddr *)&peer, &size) ||
        peer.sin_addr.s_addr != htonl(INADDR_LOOPBACK) ||
        sscanf(path, "photo/%32[0-9a-f]/%u", token, &id) != 2) return;
    pthread_mutex_lock(&r->lock);
    if (r->photo && !strcmp(token, r->token)) {
        current = r->serial;
        orientation = r->orientation;
        if (id && id == current) image = gst_buffer_ref(r->photo);
    }
    pthread_mutex_unlock(&r->lock);
    if (!id) {
        send_http(c, "text/plain", body, snprintf(body, sizeof(body), "%u %u", current, orientation));
    } else if (image) {
        GstMapInfo map;
        struct timeval timeout = {2,0};
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        if (gst_buffer_map(image, &map, GST_MAP_READ)) {
            send_http(c, "image/jpeg", (const char *)map.data, map.size);
            gst_buffer_unmap(image, &map);
        }
        gst_buffer_unref(image);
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
        struct sockaddr_in origin = {0};
        socklen_t origin_size = sizeof(origin);
        int c = accept(srv, (struct sockaddr *)&origin, &origin_size);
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
        if (!msg || (strncmp(req, "GET ", 4) && strncmp(req, "POST /music/", 12))) {
            close(c);
            continue;
        }
        msg++;
        if (!strncmp(msg, "music/", 6)) {
            char body[MUSIC_JSON_CAPACITY];
            int local = origin.sin_addr.s_addr == htonl(INADDR_LOOPBACK);
            pthread_mutex_lock(&r->lock);
            webos_art_t art = {.requested=music_art_request(&r->music,local,req)};
            enum music_key key = music_key_request(&r->music, local, req);
            /* Detach waits for this snapshot. Never keep a borrowed owner
             * across unlock, including while sending the HTTP response. */
            if (local && r->music.owner && !strncmp(msg + 6, r->music.token, 32)) {
                audio_metadata_t track = {0};
                int32_t position_ms = -1;
                int playing = r->music_snapshot(r->music.owner, &track, &position_ms, &art);
                r->music.artwork_version = art.version;
                r->music.estimated = art.estimated;
                r->music.controls = music_remote_ready(art.remote);
                music_status_update(&r->music, r->music.owner, &track, playing, position_ms);
            }
            int len = music_status_reply(&r->music, local, req, body);
            if (len) music_saver_update(r->music.playing);
            if (key != MUSIC_NONE) {
                /* An estimate counts from where this stream began, not
                 * from the start of the song: no use as a target. */
                int queued = key == MUSIC_SKIP_FORWARD || key == MUSIC_SKIP_BACK ?
                    music_remote_skip(art.remote, key, r->music.estimated ? -1 : r->music.position_ms,
                                      r->music.track.fields & AUDIO_METADATA_DURATION ?
                                          r->music.track.duration_ms : 0,
                                      r->music.playing, (uint64_t)now_ms()) :
                    music_remote_push(art.remote, key);
                len = snprintf(body, sizeof(body), "{\"queued\":%s}", queued ? "true" : "false");
            }
            pthread_mutex_unlock(&r->lock);
            if (art.copy) {
                struct timeval timeout = {2,0};
                setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
                send_http(c, art.mime, (const char *)art.copy, (int)art.size);
                free(art.copy);
            } else if (len) send_http(c, "application/json", body, len);
            close(c);
            continue;
        }
        if (!strncmp(msg, "photo/", 6)) {
            serve_photo(r,c,msg);
            close(c);
            continue;
        }
        if (!strncmp(msg, "tracks/", 7)) {
            video_tracks_t playing;
            struct sockaddr_in peer;
            socklen_t size = sizeof(peer);
            if (!getpeername(c, (struct sockaddr *)&peer, &size) &&
                peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && strlen(msg) > 40 &&
                video_tracks_read(msg + 40, &playing)) {
                pthread_mutex_lock(&r->lock);
                if (r->play_url_mode && !r->photo && r->token[0] && !strncmp(msg + 7, r->token, 32)) {
                    r->playing_tracks = playing;
                    printf("[webos-video] now playing audio \"%s\", subtitles \"%s\"\n",
                           playing.audio, playing.subtitle[0] ? playing.subtitle : "off");
                    fflush(stdout);
                }
                pthread_mutex_unlock(&r->lock);
            }
            static const char ok[] = "HTTP/1.0 204 No Content\r\nConnection: close\r\n\r\n";
            send(c, ok, sizeof(ok) - 1, 0);
            close(c);
            continue;
        }
        if (!strncmp(msg, "sync/", 5)) {
            char token[33], body[800] = "{}";
            video_status_t v = {0};
            unsigned applied = 0;
            int fields = 0;
            struct sockaddr_in peer;
            socklen_t size = sizeof(peer);
            if (!getpeername(c, (struct sockaddr *)&peer, &size) &&
                peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK) &&
                (fields = sscanf(msg, "sync/%32[0-9a-f]?t=%lf&end=%lf&ready=%d&play=%d&duration=%lf&applied=%u",
                       token, &v.position, &v.buffered, &v.ready, &v.playing, &v.duration, &applied)) >= 6 &&
                isfinite(v.position) && isfinite(v.duration) && isfinite(v.buffered) &&
                v.position >= 0 && v.duration >= 0 && v.buffered >= 0 &&
                v.position < 1e10 && v.duration < 1e10 && v.buffered < 1e10) {
                v.ended = strstr(msg, "&ended=1") != NULL;
                pthread_mutex_lock(&r->lock);
                if (r->play_url_mode && !r->photo && !strcmp(token, r->token)) {
                    if (fields == 7 && applied == r->serial) r->seek_until = 0;
                    r->status = v;
                    r->last_update = now_ms();
                    snprintf(body, sizeof(body), "{\"rate\":%d,\"serial\":%u,\"seek\":%.3f,\"choice\":%u%s%s}",
                             r->rate, r->serial, r->seek, r->tracks_serial,
                             r->tracks[0] ? ",\"tracks\":" : "", r->tracks);
                }
                pthread_mutex_unlock(&r->lock);
            }
            send_http(c, "application/json", body, strlen(body));
            close(c);
            continue;
        }
        msg[strcspn(msg, "? \r\n")] = 0;
        if (!strcmp(msg, "time") && (latency_test || mirror_test_profile())) {
            char body[32];
            send_http(c, "text/plain", body, snprintf(body, sizeof(body), "%lld", now_ms()));
            close(c);
            continue;
        }
        if (latency_test && !strcmp(msg, "clock")) {
            static char page[65536];
            FILE *f = fopen(latency_test, "r");
            int len = f ? (int)fread(page, 1, sizeof(page), f) : 0;
            if (f) fclose(f);
            send_http(c, "text/html", page, len);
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
        if (origin.sin_addr.s_addr == htonl(INADDR_LOOPBACK) &&
            r->app_launched && r->tv_ready && r->primed_ms && r->hevc &&
            !r->mirror_probe_active && !r->play_url_mode && !r->photo &&
            mirror_playback_error(msg))
            r->mirror_failed = 1;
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
    /* The main loop handles SIGTERM/SIGINT and retires Bonjour records. */
    signal(SIGPIPE, SIG_IGN);
    signal(SIGUSR1, usr1_handler);
    signal(SIGUSR2, usr2_handler);

    gst_init(NULL, NULL);

    renderer->base.logger = logger;
    renderer->base.funcs = &video_renderer_webos_funcs;
    renderer->base.type = VIDEO_RENDERER_GSTREAMER;
    pthread_mutex_init(&renderer->lock, NULL);

    /* Debug: RPIPLAY_NO_AUDIO leaves audio out of the stream and the player,
     * to measure what the TV's A/V sync costs in latency */
    const char *fast_ts = getenv("RPIPLAY_FAST_TS");
    renderer->fast_ts = video_fast_ts(fast_ts);
    printf("[webos-video] mirroring transport: %s\n", renderer->fast_ts ? "receiver" : "mpegtsmux");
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
        /* webOS 2.2 has current-level-bytes but lacks the newer queue
         * properties. Probe once, never on the per-packet audio path. */
        GObjectClass *klass = G_OBJECT_GET_CLASS(renderer->audio_appsrc);
        renderer->audio_level_buffers =
            g_object_class_find_property(klass, "current-level-buffers") != NULL;
        if (g_object_class_find_property(klass, "max-buffers") &&
            g_object_class_find_property(klass, "leaky-type")) {
            g_object_set(renderer->audio_appsrc,
                         "max-buffers", (guint64)12,
                         "leaky-type", GST_APP_LEAKY_TYPE_DOWNSTREAM, NULL);
        }
        g_object_set(renderer->audio_appsrc, "block", FALSE, NULL);
        printf("[webos-video] AAC queue measured in %s\n",
               renderer->audio_level_buffers ? "buffers" : "bytes");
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

static int same_owner(const video_owner_t *a, const video_owner_t *b) {
    return a->queue == b->queue && a->length == b->length &&
           !memcmp(a->peer, b->peer, a->length) && !strcmp(a->session, b->session);
}

static void clear_photos(video_renderer_webos_t *r) {
    if (r->photo) gst_buffer_unref(r->photo);
    r->photo = NULL;
    for (int i = 0; i < PHOTO_SLOTS; i++) {
        if (r->photos[i].bytes) gst_buffer_unref(r->photos[i].bytes);
        r->photos[i].bytes = NULL;
    }
    r->photo_next = 0;
}

static int random_token(unsigned char random[16]) {
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, random, 16);
    close(fd);
    return n == 16;
}

int webos_music_attach(video_renderer_t *renderer, void *owner, webos_music_snapshot_t snapshot) {
    unsigned char random[16];
    if (!renderer || renderer->funcs != &video_renderer_webos_funcs ||
        !owner || !snapshot || !random_token(random)) return 0;
    video_renderer_webos_t *r = (video_renderer_webos_t *)renderer;
    pthread_mutex_lock(&r->lock);
    int allowed = !r->app_launched || r->music.owner != NULL;
    if (allowed) {
        r->music_snapshot = snapshot;
        if (owner != r->music.owner) {
            music_saver_update(0);
            music_status_begin(&r->music, owner, random);
            launch_app(r);
        }
    }
    pthread_mutex_unlock(&r->lock);
    return allowed;
}

void webos_music_detach(video_renderer_t *renderer, void *owner) {
    if (!renderer || renderer->funcs != &video_renderer_webos_funcs || !owner) return;
    video_renderer_webos_t *r = (video_renderer_webos_t *)renderer;
    pthread_mutex_lock(&r->lock);
    if (music_status_end(&r->music, owner)) {
        music_saver_update(0);
        r->music_snapshot = NULL;
        if (r->app_launched) close_app(r);
    }
    pthread_mutex_unlock(&r->lock);
}

static int buffered_snapshot(void *owner, audio_metadata_t *track, int32_t *position_ms, webos_art_t *art) {
    int playing = buffered_session_view(owner,track,position_ms,art);
    if (art->copy) fprintf(stderr, "[buffered] serving artwork revision %u\n", art->version);
    return playing;
}

int webos_music_start(video_renderer_t *renderer, buffered_session_t *owner) {
    return webos_music_attach(renderer, owner, buffered_snapshot);
}

void webos_music_stop(video_renderer_t *renderer, buffered_session_t *owner) {
    webos_music_detach(renderer, owner);
}

static void set_token(video_renderer_webos_t *r, const unsigned char *random) {
    for (int i = 0; i < 16; i++)
        snprintf(r->token + i*2, 3, "%02x", random[i]);
}

static int photo_command(video_renderer_webos_t *r, video_control_t *cmd,
                         const unsigned char *random) {
    int slot = -1;
    if (cmd->command == PHOTO_NEXT && !(r->photo && same_owner(&r->owner, &cmd->owner))) return 0;
    if (cmd->command != PHOTO_SHOW && cmd->command != PHOTO_NEXT) {
        for (int i = 0; i < PHOTO_SLOTS; i++)
            if (r->photos[i].bytes && same_owner(&r->photos[i].owner, &cmd->owner) &&
                !strcmp(r->photos[i].key, cmd->asset)) slot = i;
    }
    GstBuffer *image;
    unsigned orientation;
    if (cmd->command == PHOTO_CACHED) {
        if (slot < 0) return 0;
        image = gst_buffer_ref(r->photos[slot].bytes);
        orientation = r->photos[slot].orientation;
    } else {
        image = gst_buffer_new_and_alloc(cmd->jpeg_size);
        if (!image) return 0;
        GstMapInfo map;
        if (!gst_buffer_map(image, &map, GST_MAP_WRITE)) {
            gst_buffer_unref(image);
            return 0;
        }
        memcpy(map.data, cmd->jpeg, cmd->jpeg_size);
        orientation = photo_orientation(map.data, map.size);
        gst_buffer_unmap(image, &map);
        if (cmd->command == PHOTO_CACHE) {
            if (slot < 0) slot = r->photo_next++ % PHOTO_SLOTS;
            if (r->photos[slot].bytes) gst_buffer_unref(r->photos[slot].bytes);
            r->photos[slot].bytes = image;
            r->photos[slot].orientation = orientation;
            r->photos[slot].owner = cmd->owner;
            strcpy(r->photos[slot].key, cmd->asset);
            return 1;
        }
    }
    int replace = r->photo && same_owner(&r->owner, &cmd->owner);
    if (r->photo) gst_buffer_unref(r->photo);
    r->photo = image;
    r->orientation = orientation;
    if (replace) {
        r->serial++;
    } else {
        if (r->app_launched) close_app(r);
        r->owner = cmd->owner;
        r->play_url_mode = 1;
        r->play_url[0] = 0;
        r->serial = 1;
        set_token(r, random);
        launch_app(r);
    }
    return 1;
}

/* Caller holds the renderer lock. A fresh token isolates delayed polls from
 * the old app instance. Perch has a separate state endpoint. */
static void open_url(video_renderer_webos_t *r, const char *url, double start) {
    clear_photos(r);
    snprintf(r->play_url, sizeof(r->play_url), "%s", url);
    r->play_start = start;
    /* A phone may go on mirroring below the video it hands over. */
    r->covered = r->sps_pps && !r->mirror_over;
    r->play_url_mode = 1;
    if (!r->covered) r->stream_width = r->stream_height = 0;
    if (r->app_launched) close_app(r);
    launch_app(r);
}

static void stop_url(video_renderer_webos_t *r) {
    if (r->play_url_mode && r->app_launched) close_app(r);
    clear_photos(r);
    r->play_url_mode = 0;
    r->token[0] = 0;
}

static void video_renderer_webos_play_url(video_renderer_t *renderer, const char *url,
                                          double start_position) {
    video_renderer_webos_t *r = (video_renderer_webos_t *)renderer;
    pthread_mutex_lock(&r->lock);
    r->token[0] = r->fractional = 0;
    if (url && *url) open_url(r, url, start_position);
    else stop_url(r);
    pthread_mutex_unlock(&r->lock);
}

static int webos_control(video_renderer_t *renderer, video_control_t *cmd) {
    video_renderer_webos_t *r = (video_renderer_webos_t *)renderer;
    unsigned char random[16];
    if (cmd->command == VIDEO_OPEN || cmd->command == PHOTO_SHOW || cmd->command == PHOTO_CACHED) {
        if (cmd->command == VIDEO_OPEN && strlen(cmd->url) >= sizeof(r->play_url)) return 0;
        if (!random_token(random)) return 0;
    }
    pthread_mutex_lock(&r->lock);
    if (cmd->command == PHOTO_SHOW || cmd->command == PHOTO_CACHE ||
        cmd->command == PHOTO_CACHED || cmd->command == PHOTO_NEXT) {
        int ok = photo_command(r, cmd, random);
        pthread_mutex_unlock(&r->lock);
        return ok;
    }
    if (cmd->command == VIDEO_OPEN) {
        set_token(r, random);
        r->owner = cmd->owner;
        r->status = (video_status_t){0};
        r->seek_until = 0;
        r->last_update = r->serial = r->seek = 0;
        r->tracks[0] = 0;
        r->tracks_serial = 0;
        memset(&r->playing_tracks, 0, sizeof(r->playing_tracks));
        r->rate = 1;
        r->fractional = cmd->fractional;
        open_url(r, cmd->url, cmd->value);
    } else if (!r->play_url_mode || !r->token[0] ||
               !same_owner(&r->owner, &cmd->owner) ||
               (r->photo && cmd->command != VIDEO_STOP)) {
        pthread_mutex_unlock(&r->lock);
        return 0;
    } else if (cmd->command == VIDEO_STOP) {
        stop_url(r);
    } else if (cmd->command == VIDEO_TRACKS) {
        snprintf(r->tracks, sizeof(r->tracks), "%s", cmd->asset);
        r->tracks_serial++;
    } else if (cmd->command == VIDEO_RATE) {
        r->rate = cmd->value;
    } else if (cmd->command == VIDEO_SEEK) {
        r->seek = cmd->value;
        // QuickTime may read playbackInfo only once after a paused seek.
        // Bridge the gap until the page acknowledges this seek number.
        r->seek_until = now_ms() + 2000;
        r->serial++;
    } else {
        cmd->status = r->status;
        cmd->status.tracks = r->playing_tracks;
        long long now = now_ms();
        if (!r->rate && r->seek_until > now && cmd->status.ready && cmd->status.duration > 0) {
            cmd->status.position = fmin(r->seek, cmd->status.duration);
            cmd->status.playing = 0;
        }
        if (now - r->last_update > 3000)
            cmd->status.ready = cmd->status.playing = 0;
    }
    pthread_mutex_unlock(&r->lock);
    return 1;
}

static void close_leftover(void);

static void video_renderer_webos_start(video_renderer_t *renderer) {
    video_renderer_webos_t *r = (video_renderer_webos_t *)renderer;
    GstStateChangeReturn ret = gst_element_set_state(r->pipeline, GST_STATE_PLAYING);
    gst_element_get_state(r->pipeline, NULL, NULL, GST_SECOND);
    r->clock = gst_element_get_clock(r->pipeline);
    printf("[webos-video] PLAYING returned %d, clock %p\n", ret, (void*)r->clock);
    fflush(stdout);
    close_leftover();
}

#ifdef RPIPLAY_SMP_LIVE
/* Called under the same lock as push_audio. Only the lab build contains this
 * path. Never forward photos, URL playback or music to the mirror app. */
static int native_mirror(video_renderer_webos_t *r, unsigned char *data, int len,
                         uint64_t pts, int type, int fps) {
    int hevc = type >= 2;
    if (type < 0 || type > 3 || len <= 0) return 0;
    if (type & 1) {
        int key = hevc ? hevc_key(data, len) : is_idr(data, len);
        return !r->live || smp_live_video(r->live, hevc, key, pts, data, len);
    }
    int w = 0, h = 0;
    if (hevc) hevc_dimensions(data, len, &w, &h);
    else if (!sps_size(data, len, &w, &h)) return 0;
    smp_format format = {SMP_LINK_VERSION, hevc, w, h, fps, WEBOS_AUDIO_RATE};
    if (!r->live) {
        const char *app = getenv("RPIPLAY_SMP_APP");
        if (!smp_valid_format(&format) || getenv("RPIPLAY_NO_AUDIO") ||
            !(r->live = smp_live_open(app, getenv("RPIPLAY_SMP_SHA256")))) {
            fprintf(stderr, "[smp-live] cannot start native mirror\n");
            return 0;
        }
        r->app_launched = 1;
        if (!smp_live_config(r->live, format, data, len)) return 0;
        char payload[96];
        snprintf(payload, sizeof(payload), "{\"id\":\"%s\",\"params\":{}}", app);
        luna_send("luna://com.webos.applicationManager/launch", payload);
        return 1;
    }
    return smp_live_config(r->live, format, data, len);
}
#endif

/* The player shows a video. Keep what the mirror needs to go on after it. */
static void keep_covered(video_renderer_webos_t *r, unsigned char *data, int len, int type) {
    int hevc = type >= 2;
    if (!(type & 1)) {
        int w = 0, h = 0;
        if (hevc) hevc_dimensions(data, len, &w, &h);
        else sps_size(data, len, &w, &h);
        if (w && h) {
            r->stream_width = w;
            r->stream_height = h;
        }
        r->hevc = hevc;
        gop_clear(r);
        r->gop_valid = 0;
    } else {
        int key = hevc ? hevc_key(data, len) : is_idr(data, len);
        if (key || r->gop_count == GOP_MAX_BUFFERS || r->gop_bytes + len > GOP_MAX_BYTES) {
            gop_clear(r);
            r->gop_valid = key;
        }
        if (!r->gop_valid) return;
    }
    GstBuffer *kept = gst_buffer_new_and_alloc(len);
    assert(kept != NULL);
    gst_buffer_fill(kept, 0, data, len);
    if (!(type & 1)) {
        if (r->sps_pps) gst_buffer_unref(r->sps_pps);
        r->sps_pps = kept;
        return;
    }
    if (hevc || r->fast_ts || r->timed_replay) stamp(r, kept);
    r->gop[r->gop_count++] = kept;
    r->gop_bytes += len;
}

static void video_renderer_webos_render_buffer(video_renderer_t *renderer, raop_ntp_t *ntp, unsigned char *data, int data_len, uint64_t pts, int type) {
    video_renderer_webos_t *r = (video_renderer_webos_t *)renderer;

    if (data_len == 0) return;

    pthread_mutex_lock(&r->lock);
    r->mirror_over = 0;

    /* A new mirroring stream replaces the music screen or a /play URL session.
     * One that was there before the video waits below it. */
    int covered = r->play_url_mode && r->covered && r->mirror_source == ntp;
    r->mirror_source = ntp;
    if (r->music.owner) close_app(r);
    if (covered) {
        keep_covered(r, data, data_len, type);
        pthread_mutex_unlock(&r->lock);
        return;
    }
    if (r->play_url_mode) {
        clear_photos(r);
        r->play_url_mode = 0;
        r->play_url[0] = 0;
        r->play_start = 0;
        if (r->app_launched)
            close_app(r);
    }

#ifdef RPIPLAY_SMP_LIVE
    if (getenv("RPIPLAY_SMP_APP")) {
        enum mirror_probe profile = mirror_profile();
        int fps = type >= 2 || profile == MIRROR_HD60 || profile == MIRROR_QHD60 ||
                  profile == MIRROR_UHD60 || profile == MIRROR_HEVC60 ? 60 : 30;
        native_mirror(r, data, data_len, pts, type, fps);
        pthread_mutex_unlock(&r->lock);
        return;
    }
#endif

    /* Alter only the selected HEVC config before comparing/caching it.
     * Never rewrite picture data, the clock or the launch frame rate. */
    unsigned char retimed[8192];
    int timing_rate = type == 2 ? mirror_profile_timing() : 0;
    if (timing_rate && mirror_profile() == MIRROR_HEVC60) {
        int adaptive = timing_rate == MIRROR_TIMING_ADAPTIVE;
        int size = adaptive
            ? ht_adaptive_config(data, data_len, retimed, sizeof retimed, &timing_rate)
            : ht_config(data, data_len, retimed, sizeof retimed, timing_rate);
        if (size) {
            data = retimed;
            data_len = size;
        }
        const char *probe = adaptive ? "adaptive" : timing_rate == 42 ? "full42" : timing_rate == 51 ? "hevc51" : "wide59";
        if (size) printf("[mirror-timing] %s HEVC timing set to %d\n", probe, timing_rate);
        else printf("[mirror-timing] %s original headers kept\n", probe);
    }
    int hevc = type >= 2;
    type &= 1;
    if (type == 0) {
        int changed = hevc != r->hevc;
        if (changed) {
            r->hevc = hevc;
            r->stream_width = r->stream_height = 0;
        }
        if (hevc) {
            int w = r->stream_width, h = r->stream_height;
            hevc_dimensions(data, data_len, &w, &h);
            if (w != r->stream_width || h != r->stream_height) {
                printf("[webos-video] HEVC stream size %dx%d -> %dx%d\n",
                       r->stream_width, r->stream_height, w, h);
                if (r->stream_width) changed = 1;
                r->stream_width = w;
                r->stream_height = h;
            }
            GstMapInfo old;
            if (!changed && r->sps_pps && gst_buffer_map(r->sps_pps, &old, GST_MAP_READ)) {
                changed = old.size != (unsigned)data_len || memcmp(old.data, data, data_len);
                gst_buffer_unmap(r->sps_pps, &old);
            }
        }
        if (changed) mirror_format_changed(r);
    }
    /* Read the first SPS before launching a diagnostic UHD player. */
    if (!hevc && !r->app_launched && type==0) {
        int w,h;
        if (sps_size(data,data_len,&w,&h) && (long long)w*h>1920*1080) {
            r->stream_width=w;
            r->stream_height=h;
            printf("[webos-video] stream size 0x0 -> %dx%d\n",w,h);
        }
    }
    if (!r->last_stats) r->last_stats=now_ms();
    /* Count compressed input frames once, excluding SPS and GOP replays. */
    if (type!=0 && r->tv_showing && r->tv_ready) {
        long long now=now_us();
        if (!r->input_start) r->input_start=now;
        else r->input_count++;
        long long elapsed=now-r->input_start;
        if (elapsed>=5000000) {
            printf("[mirror-input] %dx%d frames=%u us=%lld fps=%.2f\n",
                   r->stream_width,r->stream_height,r->input_count,elapsed,
                   r->input_count*1000000.0/elapsed);
            fflush(stdout);
            r->input_start=now;
            r->input_count=0;
        }
    }

    /* Covers a stream that starts without a conn_init (or after the app was closed) */
    if (!r->app_launched)
        launch_app(r);

    /* Keep codec config and the current GOP */
    GstBuffer *cached = gst_buffer_new_and_alloc(data_len);
    assert(cached != NULL);
    gst_buffer_fill(cached, 0, data, data_len);
    /* HEVC can arrive while the previous player is still closing.
     * Stamp the first keyframe even before launch_app selects timed replay. */
    if (type != 0 && (hevc || r->fast_ts || r->timed_replay)) stamp(r, cached);
    if (type == 0) {
        if (r->sps_pps) gst_buffer_unref(r->sps_pps);
        r->sps_pps = cached;
        if (!hevc && r->timed_replay && data_len >= 8 && (data[4] & 31) == 7)
            printf("[mirror-input] AVC profile=%u constraints=%02x level=%u\n",
                   data[5], data[6], data[7]);
        /* The TV player can't follow a picture size change (rotation), so
         * give it a fresh pipeline with a new decoder. */
        int w, h;
        if (!hevc && sps_size(data, data_len, &w, &h)) {
            if (w != r->stream_width || h != r->stream_height) {
                printf("[webos-video] stream size %dx%d -> %dx%d\n",
                       r->stream_width, r->stream_height, w, h);
                fflush(stdout);
                int was_streaming = r->stream_width != 0;
                r->stream_width = w;
                r->stream_height = h;
                if (was_streaming) mirror_format_changed(r);
            }
        }
    } else {
        if (hevc ? hevc_key(data, data_len) : is_idr(data, data_len)) {
            gop_clear(r);
            r->gop_valid = 1;
            if (r->key_wait_ms) {
                printf("[webos-video] full picture arrived after %lld ms\n", now_ms() - r->key_wait_ms);
                fflush(stdout);
                r->key_wait_ms = 0;
            }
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
    } else if (r->pad.state == PAD_RESTART) {
        r->pad.state = PAD_BYPASS; /* stay local until this session ends */
        restart_tv_pipeline(r);
    } else if (prime_requested == 2) {
        prime_requested = 0;
        gop_clear(r);
        restart_tv_pipeline(r);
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
    } else if ((!hevc && !r->fast_ts) || type != 0) {
        push(r, gst_buffer_copy(cached));
    }
    if (r->tv_ready)
        log_stats(r, now_ms());
    if (type != 0)
        gst_buffer_unref(cached);   /* the GOP holds its own reference */
    pthread_mutex_unlock(&r->lock);
}

/* Restarting or replaying with no cached keyframe leaves the TV without a
 * picture, and iOS may not send another for a long time. */
static int video_renderer_webos_wants_key(video_renderer_t *renderer) {
    video_renderer_webos_t *r = (video_renderer_webos_t *)renderer;
    pthread_mutex_lock(&r->lock);
    int want = r->app_launched && !r->gop_valid && (!r->tv_ready || r->need_idr);
#ifdef RPIPLAY_SMP_LIVE
    if (r->live) want = 0;
#endif
    if (want && !r->key_wait_ms) r->key_wait_ms = now_ms();
    pthread_mutex_unlock(&r->lock);
    return want;
}

/* Audio only flows while video is being sent: mpegtsmux waits for both
 * inputs, so audio queued outside a session would pile up in appsrc. */
void video_renderer_webos_push_audio(video_renderer_t *renderer, const unsigned char *adts, int len) {
    video_renderer_webos_t *r = (video_renderer_webos_t *)renderer;
    pthread_mutex_lock(&r->lock);
#ifdef RPIPLAY_SMP_LIVE
    if (r->live) {
        if (len > 0) smp_live_audio(r->live, adts, len);
        pthread_mutex_unlock(&r->lock);
        return;
    }
#endif
    int streaming = r->tv_ready && r->audio_appsrc;
    if (r->hevc || r->fast_ts) {
        if (streaming && r->transport.started && len>0) {
            uint64_t tick=r->transport.clock;
            if (r->clock) {
                GstClockTime now=gst_clock_get_time(r->clock)-gst_element_get_base_time(r->pipeline);
                tick=gst_util_uint64_scale(now,90000,GST_SECOND);
            }
            mts_write(&r->transport,1,adts,len,tick,0);
            r->audio_pushed++;
        }
        pthread_mutex_unlock(&r->lock);
        return;
    }
    pthread_mutex_unlock(&r->lock);
    if (!streaming) return;

    /* If the TV's audio pipeline is behind, drop this frame rather than pushing
     * it. mpegtsmux needs both pads advancing; a backed-up audio pad blocks the
     * mux and stalls video too. Dropping keeps video smooth and audio just skips. */
    guint64 level = 0;
    /* Approximate 16 AAC-LC frames of 1024 samples at the configured
     * bitrate when the runtime can only report bytes. */
    guint64 limit = r->audio_level_buffers ? 16 :
        (16ULL * 1024 * WEBOS_AAC_BITRATE) / (8 * WEBOS_AUDIO_RATE);
    g_object_get(r->audio_appsrc, r->audio_level_buffers ?
                 "current-level-buffers" : "current-level-bytes", &level, NULL);
    if (level > limit) {
        pthread_mutex_lock(&r->lock);
        r->audio_dropped++;
        pthread_mutex_unlock(&r->lock);
        return;
    }
    pthread_mutex_lock(&r->lock);
    r->audio_pushed++;
    pthread_mutex_unlock(&r->lock);

    GstBuffer *buffer = gst_buffer_new_and_alloc(len);
    gst_buffer_fill(buffer, 0, adts, len);
    stamp(r, buffer);
    gst_app_src_push_buffer(GST_APP_SRC(r->audio_appsrc), buffer);
}

void video_renderer_webos_flush(video_renderer_t *renderer) {
}

void video_renderer_webos_destroy(video_renderer_t *renderer) {
    video_renderer_webos_t *r = (video_renderer_webos_t *)renderer;
    gst_element_set_state(r->pipeline, GST_STATE_NULL);
    if (r->clock) gst_object_unref(r->clock);
    gst_object_unref(r->rtp_sink);
    gst_object_unref(r->pipeline);
    if (r->udp_fd >= 0) close(r->udp_fd);
    pthread_mutex_lock(&r->lock);
    if (r->app_launched) close_app(r);
    pthread_mutex_unlock(&r->lock);
    gop_clear(r);
    if (r->sps_pps) gst_buffer_unref(r->sps_pps);
    clear_photos(r);
    pthread_mutex_destroy(&r->lock);
    free(renderer);
}

/* Caller holds the lock. Forget what the last sender played. Pictures sent
 * ahead stay: each belongs to its owner, who may be the one taking over. */
static void end_session(video_renderer_webos_t *r) {
    if (r->app_launched) close_app(r);
    if (r->photo) gst_buffer_unref(r->photo);
    r->photo = NULL;
    r->play_url_mode = 0;
    r->play_url[0] = 0;
    r->play_start = 0;
    gop_clear(r);
    r->hevc = r->timed_replay = 0;
    r->last_stats=r->input_start=0;
    r->key_wait_ms = 0;
    r->video_pushed=r->audio_pushed=r->audio_dropped=r->input_count=0;
    audio_renderer_webos_session_end();
    r->stream_width = r->stream_height = 0;
    if (r->sps_pps) {
        gst_buffer_unref(r->sps_pps);
        r->sps_pps = NULL;
    }
}

/* The player would hold the last picture for as long as the sender stays.
 * A rotation or quality change also stops the picture, so allow it time. */
#define MIRROR_GAP_US 2000000
static void *mirror_end_thread(void *arg) {
    video_renderer_webos_t *r = arg;
    usleep(MIRROR_GAP_US);
    pthread_mutex_lock(&r->lock);
    if (r->mirror_over && now_us() - r->mirror_over >= MIRROR_GAP_US - 100000 &&
        r->sps_pps && !r->play_url_mode && !r->photo && !r->music.owner) {
        if (r->app_launched) close_app(r);
        gop_clear(r);
        gst_buffer_unref(r->sps_pps);
        r->sps_pps = NULL;
        r->hevc = r->timed_replay = 0;
        r->key_wait_ms = r->input_start = 0;
        r->stream_width = r->stream_height = 0;
        r->mirror_over = 0;
        printf("[webos-video] mirroring is over, screen closed\n");
        fflush(stdout);
    }
    pthread_mutex_unlock(&r->lock);
    return NULL;
}

static void video_renderer_webos_mirror_end(video_renderer_t *renderer) {
    video_renderer_webos_t *r = (video_renderer_webos_t *)renderer;
    pthread_t thread;
    pthread_mutex_lock(&r->lock);
    r->mirror_over = now_us();
    r->covered = 0;
    pthread_mutex_unlock(&r->lock);
    if (!pthread_create(&thread, NULL, mirror_end_thread, r)) pthread_detach(thread);
}

/* A receiver that crashed or was killed leaves its player on the screen. The
 * page closes itself unless it is showing the settings. */
static void close_leftover(void) {
    char reply[512] = {0};
    if (webos_bus_call("luna://com.webos.applicationManager/getForegroundAppInfo", "{}", reply, sizeof(reply), 2500) &&
        strstr(reply, "\"" APP_ID "\"")) {
        printf("[webos-video] closing what the last receiver was showing\n");
        fflush(stdout);
        luna_send("luna://com.webos.applicationManager/launch",
                  "{\"id\":\"" APP_ID "\",\"params\":{\"close\":true,\"stale\":true}}");
    }
}

/* Called with +1 on connection init, -1 on connection teardown and 0 when
 * another sender takes over while the last one is still connected.
 * Keeps the connection count for screen/idle handling; the player itself is
 * launched on the first mirrored frame, or to show a code. */
void video_renderer_webos_update_background(video_renderer_t *renderer, int type) {
    video_renderer_webos_t *r = (video_renderer_webos_t *)renderer;
    pthread_mutex_lock(&r->lock);
    if (type > 0) {
        /* Count the connection and wake the screen. Do not launch the player
         * here: AirPlay video/remote-control sessions also open connections,
         * and launching the mirror player for them shows a dead Miracast
         * screen ("Media Not Found"). The player is launched on the first
         * mirrored frame (render_buffer) or when a code has to be shown. */
        r->connections++;
        wake_screen();
    } else if (type < 0 && r->connections > 0) {
        r->connections--;
        if (r->connections == 0) {
            end_session(r);
            clear_photos(r);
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
        }
    } else if (!type) {
        end_session(r);
    }
    pthread_mutex_unlock(&r->lock);
}

static const video_renderer_funcs_t video_renderer_webos_funcs = {
    .start = video_renderer_webos_start,
    .render_buffer = video_renderer_webos_render_buffer,
    .flush = video_renderer_webos_flush,
    .destroy = video_renderer_webos_destroy,
    .update_background = video_renderer_webos_update_background,
    .play_url = video_renderer_webos_play_url,
    .control = webos_control,
    .wants_key = video_renderer_webos_wants_key,
    .mirror_end = video_renderer_webos_mirror_end,
};
