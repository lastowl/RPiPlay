/**
 *  Copyright (C) 2011-2012  Juho Vähä-Herttua
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation; either
 *  version 2.1 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Lesser General Public License for more details.
 */

#include <stdlib.h>
#include <openssl/crypto.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>

#include "raop.h"
#include "raop_rtp.h"
#include "raop_classic.h"
#include "live_format.h"
#include "slideshow.h"
#include "buffered_session.h"
#include "music_command.h"
#include "play_queue.h"
#include "rcs_channel.h"
#ifdef RPIPLAY_DACP
#include "music_dacp.h"
#endif
#include "pairing.h"
#include "hap_pairing.h"
#include "ptp.h"
#include "httpd.h"

#include "global.h"
#include "fairplay.h"
#include "netutils.h"
#include "netaddr.h"
#include "logger.h"
#include "compat.h"
#include "raop_rtp_mirror.h"
#include "raop_ntp.h"
#include "raop_auth.h"
#include "guess_limit.h"
#include "mfi_sap.h"
#include "threads.h"
#include "utils.h"
#include <time.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <errno.h>
#include <unistd.h>

/* Mac Music tries this port first for classic audio, whatever is advertised,
 * and waits five seconds after a refusal. */
#ifndef RAOP_CLASSIC_PORT
#define RAOP_CLASSIC_PORT 5000
#endif

/* The device behind a connection. The peer address is always known; the
 * others only once the sender gives them. */
typedef struct {
    video_owner_t owner;        /* address, and X-Apple-Session-ID or sessionUUID */
    char device[40];            /* deviceID in SETUP */
    char dacp[24];              /* DACP-ID header */
} sender_t;

struct raop_s {
    /* Callbacks for audio and video */
    raop_callbacks_t callbacks;

    /* Logger instance */
    logger_t *logger;

    /* Pairing, HTTP daemon and RSA key */
    pairing_t *pairing;
    httpd_t *httpd;
    httpd_t *httpd_airplay;     /* second listener: _airplay on port+1 */
    httpd_t *httpd_classic;     /* only with classic_audio */

    dnssd_t *dnssd;

    unsigned short port;
    char buffered_txt[40];
    unsigned short airplay_port;

    /* Access control (raop_set_access). Shared by all connections: iOS
     * may come back on a new connection after the user has typed. */
    mutex_handle_t auth_mutex;
    int access;                 /* RAOP_ACCESS_* */
    char tv_model[40];          /* empty: not known */
    int mode;                   /* RAOP_MODE_* (AirPlay 1 / 2 / hybrid) */
    slideshow_t *slideshow;
    int classic_audio;          /* accept ANNOUNCE and FairPlay version 2 */
    char password[64];          /* password mode: the password; code modes:
                                   the code on screen, "" when none */
    char nonce[33];             /* last nonce sent in a digest 401 */
    int auth_fails;             /* wrong answers to the current code */
    guess_limit_t guesses;      /* back-off after wrong codes or passwords */
    char registry[256];         /* file listing paired devices, "" for none */

    /* One sender plays at a time. Requests and connection clean-up of all
     * listeners hold this lock, so a takeover can stop another connection.
     * Media, event and slideshow threads must never take it: they are joined
     * while it is held. */
    mutex_handle_t session_mutex;
    struct raop_conn_s *conns;
    sender_t screen;            /* last /play, photo or slideshow */
    const char *screen_category; /* event category, NULL for none */
};

/* A code on screen is replaced after this many wrong answers */
#define PIN_MAX_FAILS 3

struct raop_conn_s {
    raop_t *raop;
    struct raop_conn_s *next;
    sender_t sender;
    int control_fd;             /* owned by httpd, -1 if unknown */
    int evicted;                /* another sender took over: answer nothing more */
    raop_ntp_t *raop_ntp;
    raop_rtp_t *raop_rtp;
    buffered_session_t *buffered_session;
    void *buffered_handle;
    int group_peers, group_volume;
    int realtime_audio, realtime_video;
    unsigned display_sent;      /* display_key() of the last /info, 0 for none */
    const char *video_state;    /* last event sent to an AirPlay 1 sender */
    int reverse_link;           /* enum slideshow_link + 1 after POST /reverse */
    video_owner_t reverse_owner;
    int classic_announced;      /* SDP accepted, classic_audio is valid */
    raop_classic_audio_t classic_audio;
    unsigned char classic_key[16];
    float group_db;
    raop_rtp_mirror_t *raop_rtp_mirror;
    fairplay_t *fairplay;
    pairing_session_t *pairing;
    void *hap;                  /* hap_pairing_t * for AirPlay 2 HAP pairing */
    unsigned min_rtt_us, rtt_observations;
    int hap_active;             /* control keys installed by httpd after pairing */
    int hap_pending;            /* activate control-channel encryption after this response */
    void *ptp;                  /* ptp_t * AirPlay 2 PTP timing probe/follower */
    unsigned short timing_lport; /* our NTP timing local port (AP2) */

    unsigned char *local;
    int locallen;

    unsigned char *remote;
    int remotelen;

    int http_verify_step;       /* legacy AP1 verification on this HTTP connection */
    int authenticated;          /* passed access control (or none is set) */
    int pin_paired;             /* paired with the code or password on this connection */

    /* AirPlay 2 type-130 MediaRemote/remote-control data stream */
    int rcs_fd;                 /* listening socket, -1 when not set up */
    unsigned short rcs_port;
    int rcs_running;
    rcs_channel_t rcs;
    thread_handle_t rcs_thread;

    /* HAP event/reverse channel (type-130 media stream) */
    int event_fd;               /* listening socket */
    int event_conn;             /* accepted sender connection */
    unsigned short event_port;
    int event_running;
    thread_handle_t event_thread;
    mutex_handle_t event_mutex;
    music_remote_t music_remote;
#ifdef RPIPLAY_DACP
    music_dacp_t dacp;
#endif
    unsigned char event_out_key[32], event_in_key[32];
    uint64_t event_out_ctr, event_in_ctr;
    int event_inlen;
    unsigned char event_inbuf[8192];
    char session_id[80];
    char fcup_session[80];
    char play_url[928];
    char item_uuid[80];
    int event_fcup_id;
    int fcup_tries;
    int fcup_done;
#ifdef RPIPLAY_WEBOS
    pid_t relay_pid;
    int relay_fd;
    unsigned relay_request;
    char relay_expected[928], relay_session[80];
    uint64_t relay_stream;
    double relay_start;
    pid_t perch_pid;
    int perch_fd;
    char perch_line[80];
    unsigned perch_used;
    double rate, position, duration, buffered;
    unsigned event_seq, control_id, item_replies;
    uint64_t perch_stream;
    int perch_item, perch_ready, direct_item;
    int item_over;              /* the current item reached its end */
    play_queue_t queue;
    video_tracks_t tracks;      /* what plays, from the last VIDEO_STATUS */
    video_tracks_t told;            /* tracks the sender was last told about */
    char told_item[80];
#endif
    time_t fcup_last;
};
typedef struct raop_conn_s raop_conn_t;

/* type-130 remote-control/MediaRemote stream (defined below) */
static int rcs_start(raop_conn_t *conn, uint64_t seed);
static void rcs_stop(raop_conn_t *conn);
static void classic_stop(raop_conn_t *conn);
static int conn_takeover(raop_conn_t *conn);

/* HAP event/reverse channel for the media stream (defined below) */
static int event_start(raop_conn_t *conn, const unsigned char *shared, int len);
static int event_send_fcup(raop_conn_t *conn);
static int event_send_all(int fd, const unsigned char *buf, int len);
static int event_send_frame(raop_conn_t *conn, const char *data, int len);
static int event_send_fcup_retry(raop_conn_t *conn);
static void event_stop(raop_conn_t *conn);

/* access control, used by the pairing handlers */
static int registry_has(raop_t *raop, const char *pk64);
static void registry_add(raop_t *raop, const char *pk64, const char *device_id);
static void show_new_code(raop_t *raop);
static void hide_code(raop_t *raop);
static unsigned code_guess(raop_conn_t *conn);
static void code_right(raop_conn_t *conn);
static void code_wrong(raop_t *raop);
static void refuse_guess(raop_conn_t *conn, http_response_t *response, unsigned wait);

/* TV video profile: the real LG advertisement (MFi bit included) that made
 * iOS offer the receiver as a video target. Selected by RPIPLAY_PROFILE=tv;
 * the default (mirror) keeps the AppleTV profile that mirrors reliably. */
static int
tv_video_profile(void) {
#ifdef RPIPLAY_AUDIO_ONLY
    return 0;
#endif
    const char *p = getenv("RPIPLAY_PROFILE");
    return p && (!strcmp(p, "tv") || !strcmp(p, "video"));
}

static void buffered_stop(raop_conn_t *conn) {
    if (!conn->buffered_session) return;
    logger_log(conn->raop->logger, LOGGER_INFO, "[buffered] stopping worker");
    conn->raop->callbacks.buffered_stop(conn->buffered_handle);
    music_remote_clear(&conn->music_remote);
    logger_log(conn->raop->logger, LOGGER_INFO, "[buffered] worker joined");
    buffered_session_close(conn->buffered_session);
    conn->buffered_session = NULL;
    conn->buffered_handle = NULL;
    if (!conn->group_peers) {
        conn->group_volume = 0;
        conn->group_db = 0;
    }
}

/* Sample the control connection during setup only. The kernel reports
 * smoothed RTT, so consecutive observations need not be independent.
 * Ignore slow or missing samples and freeze the estimate at PTP startup. */
static void conn_rtt(void *ptr, unsigned us) {
    raop_conn_t *c = ptr;
#ifdef RPIPLAY_MUSIC_TEST
    if (!c->ptp && c->hap_active && !c->rtt_observations && us > 10000)
        fprintf(stderr,"ptp: excluded smoothed RTT=%u us\n",us);
#endif
    if (c->ptp || !us || us > 10000 || c->rtt_observations >= 32) return;
    if (!c->min_rtt_us || us < c->min_rtt_us) c->min_rtt_us = us;
    c->rtt_observations++;
}

#include "raop_handlers.h"

/* HTTP video uses its own two-message legacy verification sequence. */
static int
ap1_http_verify_message(int step, const unsigned char *data, int length, const char *type) {
    if (!data || length != 4 + PAIRING_SIG_SIZE || (type && strstr(type, "tlv8")))
        return 0;
    return (step == 0 && data[0] == 1) || (step == 1 && data[0] == 0);
}

/* Requests that start or steer a stream need access, when it is controlled.
 * Discovery and pairing (/info, OPTIONS, pair-*, fp-setup) come first. */
static int
needs_password(const char *method) {
    return !strcmp(method, "ANNOUNCE") ||
           !strcmp(method, "SETUP") || !strcmp(method, "RECORD") ||
           !strcmp(method, "SET_PARAMETER") || !strcmp(method, "GET_PARAMETER") ||
           !strcmp(method, "FLUSH") || !strcmp(method, "FLUSHBUFFERED") ||
           !strcmp(method, "SETRATEANCHORTIME");
}

/* --- paired devices: one line per device, "<public key base64>,<date>,<device id>\n" --- */

static int
registry_has(raop_t *raop, const char *pk64) {
    char line[256];
    size_t n = strlen(pk64);
    int found = 0;
    FILE *f;
    if (!raop->registry[0] || !n) return 0;
    if (!(f = fopen(raop->registry, "r"))) return 0;
    while (!found && fgets(line, sizeof(line), f)) {
        if (!strncmp(line, pk64, n) && line[n] == ',') found = 1;
    }
    fclose(f);
    return found;
}

static void
registry_add(raop_t *raop, const char *pk64, const char *device_id) {
    char date[32] = "";
    time_t now = time(NULL);
    FILE *f;
    if (!raop->registry[0] || !pk64 || registry_has(raop, pk64)) return;
    strftime(date, sizeof(date), "%Y-%m-%d %H:%M", localtime(&now));
    if (!(f = fopen(raop->registry, "a"))) {
        logger_log(raop->logger, LOGGER_ERR, "AirPlay access: cannot write %s", raop->registry);
        return;
    }
    /* the device id comes from the client: keep it to safe characters */
    fprintf(f, "%s,%s,", pk64, date);
    for (const char *c = device_id ? device_id : ""; *c && c - device_id < 64; c++) {
        if ((*c >= '0' && *c <= '9') || (*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') ||
            *c == ':' || *c == '-') fputc(*c, f);
    }
    fputc('\n', f);
    fclose(f);
    chmod(raop->registry, 0600);
}

/* Code modes: a new code for /pair-pin-start, shown on screen */
static void
show_new_code(raop_t *raop) {
    char show[5] = { 0 };
    MUTEX_LOCK(raop->auth_mutex);
    if (raop_auth_random_pin(raop->password)) {
        memcpy(show, raop->password, sizeof(show) - 1);
    } else {
        raop->password[0] = '\0';
    }
    raop->auth_fails = 0;
    MUTEX_UNLOCK(raop->auth_mutex);
    if (show[0]) {
        logger_log(raop->logger, LOGGER_INFO, "AirPlay access: showing a code on the TV");
        if (raop->callbacks.display_pin) {
            raop->callbacks.display_pin(raop->callbacks.cls, show);
        }
    }
}

static void
hide_code(raop_t *raop) {
    int was_shown;
    if (raop->access != RAOP_ACCESS_PIN && raop->access != RAOP_ACCESS_PIN_ALWAYS) return;
    MUTEX_LOCK(raop->auth_mutex);
    was_shown = raop->password[0] != '\0';
    raop->password[0] = '\0';
    MUTEX_UNLOCK(raop->auth_mutex);
    if (was_shown && raop->callbacks.display_pin) {
        raop->callbacks.display_pin(raop->callbacks.cls, NULL);
    }
}

static uint64_t
guess_now(void) {
    struct timespec ts = { 0 };
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec;
}

/* Before checking a code: 0 to go on, or the seconds a back-off still lasts */
static unsigned
code_guess(raop_conn_t *conn) {
    raop_t *raop = conn->raop;
    MUTEX_LOCK(raop->auth_mutex);
    unsigned wait = guess_begin(&raop->guesses, conn->remote, conn->remotelen, guess_now());
    MUTEX_UNLOCK(raop->auth_mutex);
    return wait;
}

static void
code_right(raop_conn_t *conn) {
    MUTEX_LOCK(conn->raop->auth_mutex);
    guess_right(&conn->raop->guesses, conn->remote, conn->remotelen);
    MUTEX_UNLOCK(conn->raop->auth_mutex);
}

static void
code_wrong(raop_t *raop) {
    int renew;
    MUTEX_LOCK(raop->auth_mutex);
    renew = ++raop->auth_fails >= PIN_MAX_FAILS && raop->access != RAOP_ACCESS_PASSWORD;
    MUTEX_UNLOCK(raop->auth_mutex);
    logger_log(raop->logger, LOGGER_INFO, "AirPlay access: wrong code or password");
    if (renew) show_new_code(raop);
}

static void
refuse_guess(raop_conn_t *conn, http_response_t *response, unsigned wait) {
    char seconds[12];
    logger_log(conn->raop->logger, LOGGER_INFO, "AirPlay access: too many wrong tries, %u s to wait", wait);
    snprintf(seconds, sizeof(seconds), "%u", wait);
    http_response_set_status(response, "RTSP/1.0", 503, "Service Unavailable");
    http_response_add_header(response, "Retry-After", seconds);
}

/* Returns 1 to go on with the request; 0 after writing a refusal into *response. */
static int
conn_authorize(raop_conn_t *conn, http_request_t *request, const char *method,
               const char *cseq, http_response_t **response) {
    raop_t *raop = conn->raop;
    if (raop->access == RAOP_ACCESS_OPEN || conn->authenticated || !needs_password(method)) {
        return 1;
    }
    if (raop->access != RAOP_ACCESS_PASSWORD) {
        /* code modes: only a paired, verified device gets here */
        logger_log(raop->logger, LOGGER_INFO, "AirPlay access: %s refused, device not paired", method);
        *response = http_response_init("RTSP/1.0", 470, "Connection Authorization Required");
        http_response_add_header(*response, "CSeq", cseq);
        http_response_add_header(*response, "Server", "AirTunes/220.68");
        http_response_finish(*response, NULL, 0);
        return 0;
    }

    /* password mode, for clients that did not pair with it: RFC 2617 digest */
    const char *authorization = http_request_get_header(request, "Authorization");
    char challenge[80];
    unsigned wait = 0;
    MUTEX_LOCK(raop->auth_mutex);
    /* an answer to an older nonce is never checked, so it is not a guess */
    int guess = authorization && raop->nonce[0] && raop->password[0] && strstr(authorization, raop->nonce);
    if (guess) wait = guess_begin(&raop->guesses, conn->remote, conn->remotelen, guess_now());
    if (wait) {
        /* keep the nonce: the same answer is good after the wait */
    } else if (guess && raop_auth_digest_ok(method, authorization, raop->password, raop->nonce)) {
        conn->authenticated = 1;
        raop->nonce[0] = '\0';
        guess_right(&raop->guesses, conn->remote, conn->remotelen);
    } else {
        if (authorization) {
            logger_log(raop->logger, LOGGER_INFO, "AirPlay access: wrong password");
        }
        if (!raop_auth_make_nonce(raop->nonce)) {
            raop->nonce[0] = '\0';
        }
        snprintf(challenge, sizeof(challenge), "Digest realm=\"raop\", nonce=\"%s\"", raop->nonce);
    }
    MUTEX_UNLOCK(raop->auth_mutex);
    if (conn->authenticated) {
        logger_log(raop->logger, LOGGER_INFO, "AirPlay access: password accepted");
        return 1;
    }
    *response = http_response_init("RTSP/1.0", 401, "Unauthorized");
    http_response_add_header(*response, "CSeq", cseq);
    http_response_add_header(*response, "Server", "AirTunes/220.68");
    if (wait) refuse_guess(conn, *response, wait);
    else http_response_add_header(*response, "WWW-Authenticate", challenge);
    http_response_finish(*response, NULL, 0);
    return 0;
}

/* --- AirPlay 2 type-130 remote-control/MediaRemote data stream ------------
 * iOS opens this after RECORD: SETUP with type 130 and controlType 1
 * (<receiver>-RCS-<n>). It expects a TCP dataPort in the reply and connects
 * to it; only then does an AirPlay-video sender continue to POST /play.
 * Messages are decrypted, acknowledged and logged by type. */
static int
rcs_listen(const raop_conn_t *conn, unsigned short *port) {
    *port = 0;
    int fd = netutils_init_socket(port, conn->remotelen == 16, 0);
    if (fd >= 0 && listen(fd, 2) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int event_send_all(int fd, const unsigned char *buf, int len);

/* Types only: the messages carry titles and account details. */
static void rcs_log(void *cls, int type, int size) {
    raop_conn_t *conn = cls;
    logger_log(conn->raop->logger, LOGGER_INFO, "RCS: message type=%d bytes=%d", type, size);
}

static THREAD_RETVAL
rcs_server_thread(void *arg) {
    raop_conn_t *conn = arg;
    while (conn->rcs_running) {
        struct pollfd pfd = { .fd = conn->rcs_fd, .events = POLLIN, .revents = 0 };
        if (poll(&pfd, 1, 200) <= 0)
            continue;
        int fd = accept(conn->rcs_fd, NULL, NULL);
        if (fd < 0)
            continue;
        logger_log(conn->raop->logger, LOGGER_INFO,
                   "RCS: sender connected to data port %u", conn->rcs_port);
        struct timeval timeout = {2, 0};
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        rcs_channel_t *r = &conn->rcs;
        r->in_count = r->out_count = 0;
        r->cipher_len = r->plain_len = 0;
        int state = 0;
        while (conn->rcs_running && state >= 0) {
            struct pollfd cp = { .fd = fd, .events = POLLIN, .revents = 0 };
            if (poll(&cp, 1, 200) <= 0)
                continue;
            unsigned char buf[4096], reply[RCS_HEADER], frame[RCS_HEADER + 18];
            int n = recv(fd, buf, sizeof(buf), 0);
            if (n <= 0)
                break;
            state = rcs_feed(r, buf, n);
            while (!state && (state = rcs_next(r, reply, rcs_log, conn)) > 0) {
                if (state == 1) {
                    n = rcs_seal(r, reply, sizeof(reply), frame);
                    if (n < 0 || event_send_all(fd, frame, n)) state = -1;
                }
                if (state > 0) state = 0;
            }
            if (state < 0)
                logger_log(conn->raop->logger, LOGGER_ERR, "RCS: unreadable or closed, ending it");
        }
        close(fd);
        logger_log(conn->raop->logger, LOGGER_INFO, "RCS: sender disconnected");
    }
    return 0;
}

static int
rcs_start(raop_conn_t *conn, uint64_t seed) {
    unsigned char secret[64];
    if (conn->rcs_fd >= 0)
        return 0;
    /* Without a paired key we still open the port: the sender waits for it. */
    int len = conn->hap ? hap_pairing_get_shared(conn->hap, secret, sizeof(secret)) : 0;
    if (len > 0 && rcs_channel_keys(&conn->rcs, secret, len, seed)) return -1;
    if (!conn->rcs.cipher) conn->rcs.cipher = malloc(RCS_BUFFER);
    if (!conn->rcs.plain) conn->rcs.plain = malloc(RCS_BUFFER);
    if (!conn->rcs.cipher || !conn->rcs.plain) return -1;
    conn->rcs_fd = rcs_listen(conn, &conn->rcs_port);
    if (conn->rcs_fd < 0)
        return -1;
    conn->rcs_running = 1;
    THREAD_CREATE(conn->rcs_thread, rcs_server_thread, conn);
    return 0;
}

static void
rcs_stop(raop_conn_t *conn) {
    if (conn->rcs_fd < 0)
        return;
    conn->rcs_running = 0;
    if (conn->rcs_thread)
        THREAD_JOIN(conn->rcs_thread);
    conn->rcs_thread = 0;
    close(conn->rcs_fd);
    conn->rcs_fd = -1;
    free(conn->rcs.cipher);
    free(conn->rcs.plain);
    conn->rcs.cipher = conn->rcs.plain = NULL;
}

/* --- HAP event/reverse channel -------------------------------------------
 * The sender connects to eventPort (from SETUP). The receiver drives the
 * connection with POST /command requests for sender-local resources.
 * On webOS the relay uses the type-130 RTSP stream. Frames use the control-channel HAP
 * framing with Events-* keys. */
static int
event_send_all(int fd, const unsigned char *buf, int len) {
    int w = 0;
    while (w < len) {
#ifdef MSG_NOSIGNAL
        int r = send(fd, buf + w, len - w, MSG_NOSIGNAL);
#else
        int r = send(fd, buf + w, len - w, 0);
#endif
        if (r <= 0)
            return -1;
        w += r;
    }
    return 0;
}

static int
event_send_frame(raop_conn_t *conn, const char *data, int len) {
    int off = 0;
    if (conn->event_conn < 0)
        return -1;
    while (off < len) {
        int blk = len - off;
        unsigned char lenb[2], nonce[12] = { 0 }, tag[16], ct[1024];
        uint64_t c = conn->event_out_ctr;
        int i;
        if (blk > 0x400)
            blk = 0x400;
        lenb[0] = (unsigned char) (blk & 0xff);
        lenb[1] = (unsigned char) ((blk >> 8) & 0xff);
        for (i = 0; i < 8; i++)
            nonce[4 + i] = (unsigned char) ((c >> (8 * i)) & 0xff);
        if (chacha20_poly1305_encrypt_aad(conn->event_out_key, nonce, lenb, 2,
                                          (const unsigned char *) data + off, blk, ct, tag) < 0)
            return -1;
        if (event_send_all(conn->event_conn, lenb, 2) != 0 ||
            event_send_all(conn->event_conn, ct, blk) != 0 ||
            event_send_all(conn->event_conn, tag, 16) != 0)
            return -1;
        conn->event_out_ctr++;
        off += blk;
    }
    return 0;
}

static int
event_send_http(raop_conn_t *conn, const char *method, const char *path,
                const char *ctype, const char *body, int blen) {
    char hdr[768];
    int n;
    if (conn->event_conn < 0)
        return -1;
    n = snprintf(hdr, sizeof(hdr),
                 "%s %s HTTP/1.1\r\nHost: airplay\r\nContent-Type: %s\r\nContent-Length: %d\r\n",
                 method, path, ctype ? ctype : "application/octet-stream", blen);
    if (conn->session_id[0] && n > 0 && n < (int) sizeof(hdr))
        n += snprintf(hdr + n, sizeof(hdr) - n, "X-Apple-Session-ID: %s\r\n",
                      conn->fcup_session[0] ? conn->fcup_session : conn->session_id);
    if (n > 0 && n < (int) sizeof(hdr))
        n += snprintf(hdr + n, sizeof(hdr) - n, "\r\n");
    if (n <= 0 || n >= (int) sizeof(hdr))
        return -1;

    /* The sender's event-channel parser treats each decrypted frame as one
     * HTTP message. Send header and body in one frame (the plists are well
     * under 1 KiB); splitting them made the sender wait for the body and
     * answer 408 Request Timeout. */
    {
        char msg[1600];
        if (n + blen > (int) sizeof(msg))
            return -1;
        memcpy(msg, hdr, n);
        if (blen > 0)
            memcpy(msg + n, body, blen);
        if (event_send_frame(conn, msg, n + blen) != 0)
            return -1;
    }
    return 0;
}

static char *
event_fcup_binary_plist(const char *url, int request_id, const char *session, int *datalen) {
    plist_t root = plist_new_dict();
    plist_t req = plist_new_dict();
    plist_t hdrs = plist_new_dict();
    char mid[32];
    char *payload = NULL;
    uint32_t payload_len = 0;

    snprintf(mid, sizeof(mid), "%d", request_id);
    plist_dict_set_item(root, "kind", plist_new_string("request"));
    plist_dict_set_item(root, "type", plist_new_string("unhandledURL"));
    plist_dict_set_item(root, "messageID", plist_new_string(mid));
    plist_dict_set_item(req, "FCUP_Response_URL", plist_new_string(url));
    plist_dict_set_item(req, "FCUP_Response_RequestID", plist_new_uint((uint64_t) request_id));
    plist_dict_set_item(req, "FCUP_Response_IsContentKeyRequest", plist_new_bool(0));
    plist_dict_set_item(hdrs, "User-Agent",
                        plist_new_string("AppleCoreMedia/1.0.0.980.77.2"));
    plist_dict_set_item(hdrs, "Accept-Encoding", plist_new_string("identity"));
    if (session && *session)
        plist_dict_set_item(hdrs, "X-Playback-Session-Id", plist_new_string(session));
    plist_dict_set_item(req, "FCUP_Response_Headers", hdrs);
    plist_dict_set_item(root, "request", req);
    plist_to_bin(root, &payload, &payload_len);
    plist_free(root);
    *datalen = (int) payload_len;
    return payload;
}

#ifdef RPIPLAY_WEBOS
/* Caller holds event_mutex. Use the type-130 stream's normal RTSP command
 * envelope and sequence space, including for follow-up segment requests. */
static int relay_request_locked(raop_conn_t *c, const char *src) {
    if (c->event_conn<0 || !c->relay_stream || strlen(src)>=sizeof(c->relay_expected)) return -1;
    int id=c->event_fcup_id++, len=0;
    char *body=event_fcup_binary_plist(src,id,c->relay_session,&len);
    if (!body) return -1;
    plist_t outer=plist_new_dict(), params=plist_new_dict();
    plist_dict_set_item(params,"data",plist_new_data(body,len));
    plist_dict_set_item(outer,"params",params);
    plist_mem_free(body);
    char *bin=NULL;
    uint32_t size=0;
    plist_to_bin(outer,&bin,&size);
    plist_free(outer);
    if (!bin) return -1;
    char buf[4096];
    int n=snprintf(buf,sizeof(buf),"POST /command RTSP/1.0\r\nX-Apple-StreamID: %llu\r\n"
        "Content-Type: application/x-apple-binary-plist\r\nContent-Length: %u\r\nCSeq: %u\r\n\r\n",
        (unsigned long long)c->relay_stream,size,++c->event_seq);
    int rc=-1;
    if (n>0 && n<(int)sizeof(buf) && size<=sizeof(buf)-n) {
        memcpy(buf+n,bin,size);
        rc=event_send_frame(c,buf,n+size);
    }
    plist_mem_free(bin);
    if (!rc) {
        c->relay_request=id;
        strcpy(c->relay_expected,src);
    }
    logger_log(c->raop->logger,LOGGER_INFO,"FCUP request %d stream=%llu result=%d",
        id,(unsigned long long)c->relay_stream,rc);
    return rc;
}

static void relay_poll(raop_conn_t *c) {
    MUTEX_LOCK(c->event_mutex);
    if (c->relay_pid>0 && !c->relay_request) {
        char line[928];
        ssize_t n=recv(c->relay_fd,line,sizeof(line)-1,MSG_DONTWAIT|MSG_PEEK);
        if (n>1 && line[n-1]=='\n' && recv(c->relay_fd,line,n,MSG_DONTWAIT)==n) {
            line[n-1]=0;
            if (relay_request_locked(c,line)<0) fcup_body(c->relay_fd,NULL,NULL,0);
        }
    }
    MUTEX_UNLOCK(c->event_mutex);
}
#endif

static int
event_send_fcup(raop_conn_t *conn) {
#ifdef RPIPLAY_WEBOS
    MUTEX_LOCK(conn->event_mutex);
    int result=conn->fcup_done ? 0 : relay_request_locked(conn,conn->play_url);
    MUTEX_UNLOCK(conn->event_mutex);
    return result;
#else
    char *payload;
    int payload_len = 0, id, ret;
    const char *session;
    if (conn->event_conn < 0 || !conn->play_url[0])
        return 0;
    MUTEX_LOCK(conn->event_mutex);
    id = conn->event_fcup_id++;
    session = conn->session_id[0] ? conn->session_id : conn->item_uuid;
    payload = event_fcup_binary_plist(conn->play_url, id, session, &payload_len);
    if (!payload) {
        MUTEX_UNLOCK(conn->event_mutex);
        return -1;
    }
    logger_log(conn->raop->logger, LOGGER_INFO,
               "EVENT: FCUP bin req %d bytes=%d", id, payload_len);
    ret = event_send_http(conn, "POST", "/command",
                          "application/x-apple-binary-plist", payload, payload_len);
    logger_log(conn->raop->logger, LOGGER_INFO,
               "EVENT: FCUP request %d result=%d", id, ret);
    plist_mem_free(payload);
    MUTEX_UNLOCK(conn->event_mutex);
    return ret;
#endif
}

static int
event_send_fcup_retry(raop_conn_t *conn) {
    time_t now = time(NULL);
    if (!conn->play_url[0] || conn->fcup_done)
        return 0;
#ifdef RPIPLAY_WEBOS
    MUTEX_LOCK(conn->event_mutex);
    int wait_for_reply = conn->event_conn < 0 || !conn->relay_stream ||
        (conn->relay_request && now - conn->fcup_last < 6);
    MUTEX_UNLOCK(conn->event_mutex);
    if (wait_for_reply) return 0;
#endif
    /* The app's loopback HLS server often starts only after `setRate`.
     * Retry a few times instead of giving up on the first 408. */
    if (conn->fcup_tries >= 10)
        return 0;
    if (conn->fcup_tries > 0 && now - conn->fcup_last < 2)
        return 0;
    conn->fcup_last = now;
    conn->fcup_tries++;
    return event_send_fcup(conn);
}

static void
event_decrypt_into(raop_conn_t *conn, const unsigned char *buf, int len) {
    int off = 0;
    if (conn->event_inlen + len > (int) sizeof(conn->event_inbuf))
        conn->event_inlen = 0;
    if (len > (int) sizeof(conn->event_inbuf))
        return;
    memcpy(conn->event_inbuf + conn->event_inlen, buf, len);
    conn->event_inlen += len;
    while (conn->event_inlen - off >= 2) {
        unsigned blen = conn->event_inbuf[off] | (conn->event_inbuf[off + 1] << 8);
        int total = 2 + (int) blen + 16;
        unsigned char nonce[12] = { 0 }, plain[1024];
        uint64_t c = conn->event_in_ctr;
        int n, i;
        if (blen > sizeof(plain))
            return;
        if (conn->event_inlen - off < total)
            break;
        for (i = 0; i < 8; i++)
            nonce[4 + i] = (unsigned char) ((c >> (8 * i)) & 0xff);
        n = chacha20_poly1305_decrypt_aad(conn->event_in_key, nonce,
                                          conn->event_inbuf + off, 2,
                                          conn->event_inbuf + off + 2, (int) blen,
                                          conn->event_inbuf + off + 2 + blen, plain);
        if (n < 0) {
            logger_log(conn->raop->logger, LOGGER_ERR,
                       "EVENT: decrypt failed (key direction or counter)");
            return;
        }
        /* Never log the sender's headers or binary reply body. */
        if (n >= 12 && (!memcmp(plain,"RTSP/1.0 ",9) || !memcmp(plain,"HTTP/1.1 ",9)))
            logger_log(conn->raop->logger, LOGGER_INFO, "EVENT reply status: %.3s", plain+9);
        conn->event_in_ctr++;
        off += total;
    }
    if (off > 0) {
        if (conn->event_inlen > off) {
            memmove(conn->event_inbuf, conn->event_inbuf + off, conn->event_inlen - off);
            conn->event_inlen -= off;
        } else {
            conn->event_inlen = 0;
        }
    }
}

static int event_music_poll(raop_conn_t *conn) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) return 0;
    enum music_key key = music_remote_take(&conn->music_remote,
                                           (uint64_t)ts.tv_sec*1000 + ts.tv_nsec/1000000);
    uint32_t ms = 0;
    if (key == MUSIC_NONE) {
        if (!music_remote_take_seek(&conn->music_remote, &ms)) return 0;
        key = MUSIC_SEEK;
    }
    char frame[2048];
    int n = music_command(frame, sizeof(frame), conn->music_remote.group, key, ms);
    if (n < 0) return -1;
    MUTEX_LOCK(conn->event_mutex);
    int result = event_send_frame(conn, frame, n);
    MUTEX_UNLOCK(conn->event_mutex);
    logger_log(conn->raop->logger, LOGGER_INFO, "[music] command=%d sent=%d", key, result == 0);
    return result;
}

static int event_volume_poll(raop_conn_t *conn) {
    float db;
    char frame[1024];
    if (!music_remote_take_volume(&conn->music_remote, &db)) return 0;
    int n = music_volume_command(frame, sizeof(frame), db);
    if (n < 0) return 0;
    MUTEX_LOCK(conn->event_mutex);
    int result = event_send_frame(conn, frame, n);
    MUTEX_UNLOCK(conn->event_mutex);
    logger_log(conn->raop->logger, LOGGER_INFO, "[music] volume=%.1f sent=%d", db, result == 0);
    return result;
}

static int event_key_poll(raop_conn_t *conn) {
    struct timespec ts;
    char frame[512];
    if (clock_gettime(CLOCK_MONOTONIC, &ts) ||
        !music_remote_take_key(&conn->music_remote, (uint64_t)ts.tv_sec*1000 + ts.tv_nsec/1000000))
        return 0;
    int n = mirror_key_command(frame, sizeof(frame));
    if (n < 0) return 0;
    MUTEX_LOCK(conn->event_mutex);
    int result = event_send_frame(conn, frame, n);
    MUTEX_UNLOCK(conn->event_mutex);
    logger_log(conn->raop->logger, LOGGER_INFO, "[mirror] asked for a full picture, sent=%d", result == 0);
    return result;
}

/* The picture we offer changed during a mirroring session. */
static int event_display_poll(raop_conn_t *conn) {
    if (!conn->realtime_video || !conn->display_sent) return 0;
    display_offer_t now = display_offer();
    if (display_key(&now) == conn->display_sent) return 0;
    conn->display_sent = display_key(&now);
    char frame[8192];
    int result = 0;
    for (int i = 0; i < 2 && !result; i++) {
        int n = i ? music_info_command(frame, sizeof(frame), info_plist(conn)) :
                    mirror_display_command(frame, sizeof(frame), display_plist(&now));
        if (n < 0) return 0;
        MUTEX_LOCK(conn->event_mutex);
        result = event_send_frame(conn, frame, n);
        MUTEX_UNLOCK(conn->event_mutex);
    }
    logger_log(conn->raop->logger, LOGGER_INFO, "[mirror] display is now %dx%d at %d, sent=%d",
               now.width, now.height, now.fps, result == 0);
    return result;
}

/* Watch this device's volume only while the session plays something. */
static void event_volume_watch(raop_conn_t *conn, int *watching, void **watch) {
    const raop_callbacks_t *cb = &conn->raop->callbacks;
    int active = conn->event_running && cb->volume_watch_start && cb->volume_watch_stop &&
        (conn->realtime_audio || conn->realtime_video || conn->buffered_session);
    if (active == *watching) return;
    float stale;
    if (active) {
        music_remote_take_volume(&conn->music_remote, &stale);
        *watch = cb->volume_watch_start(&conn->music_remote);
    } else if (*watch) {
        cb->volume_watch_stop(*watch);
        *watch = NULL;
    }
    *watching = active;
}

static THREAD_RETVAL
event_server_thread(void *arg) {
    raop_conn_t *conn = arg;
    while (conn->event_running) {
        struct pollfd pfd = { .fd = conn->event_fd, .events = POLLIN, .revents = 0 };
        if (poll(&pfd, 1, 200) <= 0)
            continue;
        int fd = accept(conn->event_fd, NULL, NULL);
        if (fd < 0)
            continue;
        struct timeval timeout = {2, 0};
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        MUTEX_LOCK(conn->event_mutex);
        conn->event_conn = fd;
        conn->event_in_ctr = 0;
        conn->event_out_ctr = 0;
        conn->event_inlen = 0;
        MUTEX_UNLOCK(conn->event_mutex);
        music_remote_connect(&conn->music_remote, 1);
        logger_log(conn->raop->logger, LOGGER_INFO,
                   "EVENT: sender connected on port %u", conn->event_port);
#ifndef RPIPLAY_WEBOS
        event_send_fcup(conn);
#endif

        int watching = 0;
        void *watch = NULL;
        while (conn->event_running && conn->event_conn == fd) {
            event_volume_watch(conn, &watching, &watch);
#ifdef RPIPLAY_WEBOS
            relay_poll(conn);
#endif
            struct pollfd cp = { .fd = fd, .events = POLLIN, .revents = 0 };
            if (conn->music_remote.group[0] && event_music_poll(conn) < 0) break;
            if (watch && event_volume_poll(conn) < 0) break;
            if (event_key_poll(conn) < 0) break;
            if (event_display_poll(conn) < 0) break;
            if (poll(&cp, 1, watch || conn->music_remote.group[0] ? 50 : 200) <= 0)
                continue;
            unsigned char buf[2048];
            int n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
            if (n <= 0)
                break;
            event_decrypt_into(conn, buf, n);
        }
        if (watch) conn->raop->callbacks.volume_watch_stop(watch);
        music_remote_connect(&conn->music_remote, 0);
        MUTEX_LOCK(conn->event_mutex);
        close(fd);
        conn->event_conn = -1;
        MUTEX_UNLOCK(conn->event_mutex);
        logger_log(conn->raop->logger, LOGGER_INFO, "EVENT: sender disconnected");
    }
    return 0;
}

static int
event_start(raop_conn_t *conn, const unsigned char *shared, int len) {
    unsigned char rk[32], wk[32];
    if (conn->event_fd >= 0)
        return 0;
    if (!shared || len <= 0)
        return -1;
    hap_event_keys(shared, len, rk, wk);
    /* The receiver writes with Events-Write and reads with Events-Read. */
    memcpy(conn->event_in_key, rk, 32);
    memcpy(conn->event_out_key, wk, 32);
    conn->event_out_ctr = conn->event_in_ctr = 0;
    conn->event_fd = rcs_listen(conn, &conn->event_port);
    if (conn->event_fd < 0)
        return -1;
    conn->event_running = 1;
    conn->event_fcup_id = 1;
    THREAD_CREATE(conn->event_thread, event_server_thread, conn);
    logger_log(conn->raop->logger, LOGGER_INFO,
               "EVENT: listening on port %u", conn->event_port);
    return 0;
}

static void
event_stop(raop_conn_t *conn) {
    if (conn->event_fd < 0)
        return;
    conn->event_running = 0;
    if (conn->event_thread)
        THREAD_JOIN(conn->event_thread);
    conn->event_thread = 0;
    MUTEX_LOCK(conn->event_mutex);
    if (conn->event_conn >= 0) {
        close(conn->event_conn);
        conn->event_conn = -1;
    }
    MUTEX_UNLOCK(conn->event_mutex);
    close(conn->event_fd);
    conn->event_fd = -1;
}

static void *
conn_init(void *opaque, unsigned char *local, int locallen, unsigned char *remote, int remotelen) {
    raop_t *raop = opaque;
    raop_conn_t *conn;

    assert(raop);

    conn = calloc(1, sizeof(raop_conn_t));
    if (!conn) {
        return NULL;
    }
    conn->raop = raop;
    conn->raop_rtp = NULL;
    conn->raop_ntp = NULL;
    conn->rcs_fd = -1;
    conn->event_fd = -1;
    conn->event_conn = -1;
    conn->control_fd = -1;
    MUTEX_CREATE(conn->event_mutex);
    conn->fairplay = fairplay_init(raop->logger);

    if (!conn->fairplay) {
        free(conn);
        return NULL;
    }
    fairplay_allow_v2(conn->fairplay, raop->classic_audio);
    conn->pairing = pairing_session_init(raop->pairing);
    if (!conn->pairing) {
        fairplay_destroy(conn->fairplay);
        free(conn);
        return NULL;
    }

    music_remote_init(&conn->music_remote);
    /* One form for each address, so that the same device compares equal. */
    if (netaddr_mapped(local, locallen)) {
        local += 12;
        locallen = 4;
    }
    if (netaddr_mapped(remote, remotelen)) {
        remote += 12;
        remotelen = 4;
    }
    char address[NETADDR_TEXT];
    logger_log(conn->raop->logger, LOGGER_INFO, "Local: %s", netaddr_text(local, locallen, address));
    logger_log(conn->raop->logger, LOGGER_INFO, "Remote: %s", netaddr_text(remote, remotelen, address));

    conn->local = malloc(locallen);
    assert(conn->local);
    memcpy(conn->local, local, locallen);

    conn->remote = malloc(remotelen);
    assert(conn->remote);
    memcpy(conn->remote, remote, remotelen);

    conn->locallen = locallen;
    conn->remotelen = remotelen;
    if (remotelen > 0 && remotelen <= (int) sizeof(conn->sender.owner.peer)) {
        memcpy(conn->sender.owner.peer, remote, remotelen);
        conn->sender.owner.length = remotelen;
    }

    if (raop->callbacks.conn_init) {
        raop->callbacks.conn_init(raop->callbacks.cls);
    }

    MUTEX_LOCK(raop->session_mutex);
    conn->next = raop->conns;
    raop->conns = conn;
    MUTEX_UNLOCK(raop->session_mutex);
    return conn;
}

/* --- one sender at a time: the newest one that starts to play --- */

static int
same_text(const char *a, const char *b) {
    return *a && !strcmp(a, b);
}

/* Any match will do. One device opens several connections, and not all of
 * them name it. A wrong yes leaves two senders alone, a wrong no would make
 * a device end its own session. The groupUUID names a set of speakers. */
static int
same_sender(const sender_t *a, const sender_t *b) {
    return (a->owner.length && a->owner.length == b->owner.length &&
            !memcmp(a->owner.peer, b->owner.peer, a->owner.length)) ||
        same_text(a->owner.session, b->owner.session) ||
        same_text(a->device, b->device) || same_text(a->dacp, b->dacp);
}

/* Also when a third connection ties the two together. */
static int
same_device(raop_t *raop, const sender_t *a, const sender_t *b) {
    if (same_sender(a, b)) return 1;
    for (raop_conn_t *c = raop->conns; c; c = c->next)
        if (same_sender(&c->sender, a) && same_sender(&c->sender, b)) return 1;
    return 0;
}

static int
conn_playing(const raop_conn_t *conn) {
#ifdef RPIPLAY_WEBOS
    if (conn->direct_item || conn->perch_pid > 0) return 1;
#endif
    return conn->realtime_audio || conn->realtime_video || conn->buffered_session;
}

static int
sender_playing(raop_t *raop, const sender_t *sender) {
    for (raop_conn_t *c = raop->conns; c; c = c->next)
        if (conn_playing(c) && same_sender(&c->sender, sender)) return 1;
    return raop->screen_category && same_sender(&raop->screen, sender);
}

/* Join the media workers. A late frame can otherwise reopen the player. */
static void
conn_stop_media(raop_conn_t *conn) {
    buffered_stop(conn);
#ifdef RPIPLAY_WEBOS
    play_queue_clear(&conn->queue);
    if (conn->direct_item) direct_queue(conn, VIDEO_STOP, NULL, 0);
    conn->direct_item = 0;
    fcup_reset(conn);
    perch_close(conn,0);
#endif
    if (conn->raop_rtp) raop_rtp_destroy(conn->raop_rtp);
    conn->raop_rtp = NULL;
    if (conn->raop_rtp_mirror) raop_rtp_mirror_destroy(conn->raop_rtp_mirror);
    conn->raop_rtp_mirror = NULL;
    conn->realtime_audio = conn->realtime_video = 0;
}

/* Call with an accepted request that is about to play, before it opens an
 * output. Ends the session of any other sender that is playing: its media
 * stops here, and its server thread sees the end of its control connection
 * and closes that and the event connection. Senders that only look around
 * keep theirs. Returns whether someone was playing. */
static int
conn_takeover(raop_conn_t *conn) {
    raop_t *raop = conn->raop;
    int count = 0;
    raop_conn_t *c;
    for (c = raop->conns; c; c = c->next) {
        if (c->evicted || same_device(raop, &c->sender, &conn->sender) ||
            !sender_playing(raop, &c->sender)) continue;
        c->evicted = 1;
        count++;
    }
    int screen = raop->screen_category && !same_device(raop, &raop->screen, &conn->sender);
    if (!count && !screen) return 0;
    logger_log(raop->logger, LOGGER_INFO, "Another sender takes over, closing %d connections", count);
    for (c = raop->conns; c; c = c->next) {
        if (!c->evicted) continue;
        conn_stop_media(c);
        /* Reading only: a reply under way still goes out. */
        if (c->control_fd >= 0) shutdown(c->control_fd, SHUT_RD);
    }
    if (screen) {
        slideshow_evict(raop->slideshow, &raop->screen.owner, raop->screen_category);
        raop->screen_category = NULL;
    }
    if (raop->callbacks.audio_flush) raop->callbacks.audio_flush(raop->callbacks.cls);
    if (raop->callbacks.output_reset) raop->callbacks.output_reset(raop->callbacks.cls);
    return 1;
}

/* A TEARDOWN may list stream types (96/103 audio, 110 mirror) or carry no
 * body (stop everything). Stop the matching stream but keep the objects:
 * iOS can start a new session with a later SETUP on the same connection
 * (e.g. after its AirPlay-video/remote-control probe), and destroying the
 * mirror here made that SETUP fail with "Mirroring not initialized". */
/* End a classic session. The audio thread borrows the timing source and the
 * remote-control mailbox, so it always goes first. */
static void
classic_stop(raop_conn_t *conn)
{
    if (!conn->classic_announced) return;
    raop_rtp_destroy(conn->raop_rtp);
    conn->raop_rtp = NULL;
    if (conn->raop_ntp) raop_ntp_destroy(conn->raop_ntp);
    conn->raop_ntp = NULL;
    OPENSSL_cleanse(conn->classic_key, sizeof(conn->classic_key));
    OPENSSL_cleanse(&conn->classic_audio, sizeof(conn->classic_audio));
    conn->classic_announced = 0;
}

static void
conn_teardown(raop_conn_t *conn, http_request_t *request) {
    int audio = 1, buffered = 1, video = 1, rcs = 1;
    int dlen = 0;
    const char *data = http_request_get_data(request, &dlen);
    /* Stream-specific teardown can leave a sibling stream using the session. */
    if (!dlen) fairplay_reset(conn->fairplay);
#ifdef RPIPLAY_WEBOS
    uint64_t requested_stream = perch_stream_id(request);
    int end_direct = dlen == 0 && (!requested_stream || requested_stream == conn->perch_stream);
#endif

    if (data && dlen > 0) {
        plist_t root = NULL;
        plist_from_bin(data, dlen, &root);
        if (root) {
            plist_t streams = plist_dict_get_item(root, "streams");
            if (PLIST_IS_ARRAY(streams)) {
                audio = buffered = video = rcs = 0;
                int n = plist_array_get_size(streams);
                for (int i = 0; i < n; i++) {
                    plist_t s = plist_array_get_item(streams, i);
                    plist_t t = plist_dict_get_item(s, "type");
                    uint64_t type = 0;
                    if (t)
                        plist_get_uint_val(t, &type);
#ifdef RPIPLAY_WEBOS
                    // Safari can close a video tab and keep RTSP alive.
                    // A late teardown must not close a newer queue item.
                    if ((conn->direct_item || conn->relay_stream) && (!type || type == 130)) {
                        uint64_t sid = 0;
                        plist_t id = plist_dict_get_item(s, "streamID");
                        if (id && PLIST_IS_UINT(id)) plist_get_uint_val(id, &sid);
                        if (!sid) sid = requested_stream;
                        if (sid && sid == conn->perch_stream) end_direct = 1;
                        logger_log(conn->raop->logger, LOGGER_INFO,
                                   "Direct teardown stream=%llu owner=%llu type=%llu",
                                   (unsigned long long)sid, (unsigned long long)conn->perch_stream,
                                   (unsigned long long)type);
                    }
#endif
                    if (type == 96)
                        audio = 1;
                    else if (type == 103 && conn->buffered_session) {
                        plist_t scid = plist_dict_get_item(s, "streamConnectionID");
                        uint64_t id = 0;
                        if (scid && PLIST_IS_UINT(scid)) plist_get_uint_val(scid, &id);
                        if (!scid || (PLIST_IS_UINT(scid) && id == buffered_session_id(conn->buffered_session)))
                            buffered = 1;
                    }
                    else if (type == 110)
                        video = 1;
                    else if (type == 130)
                        rcs = 1;
                }
            }
            plist_free(root);
        }
    }

#ifdef RPIPLAY_WEBOS
    if (end_direct) fcup_reset(conn);
    if (conn->direct_item && end_direct) {
        play_queue_clear(&conn->queue);
        direct_queue(conn, VIDEO_STOP, NULL, 0);
        conn->direct_item = 0;
        conn->perch_ready = 0;
        conn->rate = 0;
    }
#endif
    if (rcs)
        rcs_stop(conn);
    if (conn->buffered_session)
        logger_log(conn->raop->logger, LOGGER_INFO, "[buffered] teardown matched=%d", buffered);
    if (audio) conn->realtime_audio = 0;
    if (video) conn->realtime_video = 0;
    if (buffered) buffered_stop(conn);
    update_volume_route(conn);
    if (audio && conn->raop_rtp) {
        raop_rtp_stop(conn->raop_rtp);
        music_remote_clear(&conn->music_remote);
    }
#ifdef RPIPLAY_DACP
    if (audio) music_dacp_stop(&conn->dacp);
#endif
    /* A classic sender may ANNOUNCE again on this connection. */
    if (audio) classic_stop(conn);
    if (video && conn->raop_rtp_mirror)
        raop_rtp_mirror_stop(conn->raop_rtp_mirror);
    if (audio && conn->raop->callbacks.audio_flush)
        conn->raop->callbacks.audio_flush(conn->raop->callbacks.cls);
    if (video && conn->raop->callbacks.video_flush)
        conn->raop->callbacks.video_flush(conn->raop->callbacks.cls);
    if (video && conn->raop_rtp_mirror)
        raop_rtp_mirror_over(conn->raop_rtp_mirror, "the sender stopped mirroring");
}

static void
conn_handle(raop_conn_t *conn, http_request_t *request, http_response_t **response) {
    logger_log(conn->raop->logger, LOGGER_DEBUG, "conn_request");
    const char *method;
    const char *url;
    const char *cseq;

    char *response_data = NULL;
    int response_datalen = 0;

    method = http_request_get_method(request);
    url = http_request_get_url(request);
    cseq = http_request_get_header(request, "CSeq");
    if (!method) {
        return;
    }

    {
        const char *sid = http_request_get_header(request, "X-Apple-Session-ID");
        if (sid && *sid) {
            snprintf(conn->session_id, sizeof(conn->session_id), "%s", sid);
            snprintf(conn->sender.owner.session, sizeof(conn->sender.owner.session), "%s", sid);
        }
        const char *dacp = http_request_get_header(request, "DACP-ID");
        if (dacp && *dacp)
            snprintf(conn->sender.dacp, sizeof(conn->sender.dacp), "%s", dacp);
    }

    /* AirPlay's HTTP API (video playback, queue, /play, ...) is HTTP/1.1
     * and carries no CSeq; RTSP requests always do. The old code dropped
     * every CSeq-less request, so /play never reached a handler. */
    int is_http = (cseq == NULL);

    if (!is_http && !conn_authorize(conn, request, method, cseq, response)) {
        return;
    }

    *response = http_response_init(is_http ? "HTTP/1.1" : "RTSP/1.0", 200, "OK");

    if (!is_http)
        http_response_add_header(*response, "CSeq", cseq);
    //http_response_add_header(*response, "Apple-Jack-Status", "connected; type=analog");
    http_response_add_header(*response, "Server", "AirTunes/220.68");

    logger_log(conn->raop->logger, LOGGER_INFO, "Request: %s %s (%s)",
               method, url, is_http ? "HTTP" : "RTSP");
#ifdef RPIPLAY_AUDIO_ONLY
    if (video_path(url)) {
        http_response_set_status(*response, is_http ? "HTTP/1.1" : "RTSP/1.0", 404, "Not Found");
        http_response_add_header(*response, "Content-Length", "0");
        http_response_finish(*response, NULL, 0);
        return;
    }
#endif
    /* Which step a classic sender stops at, and whether it expects a signed
     * answer. Presence only: the values are session credentials. */
    if (conn->raop->classic_audio && !is_http)
        logger_log(conn->raop->logger, LOGGER_INFO, "[classic] %s challenge=%d transport=%d", method,
                   http_request_get_header(request, "Apple-Challenge") != NULL,
                   http_request_get_header(request, "Transport") != NULL);

    if (is_http) {
        /* AirPlay video/session API (HTTP/1.1). */
        raop_handler_t http_handler = NULL;
        if (!strcmp(method, "GET") && !strcmp(url, "/info"))
            http_handler = &raop_handler_info;
        else if (!strcmp(method, "GET") &&
                 (!strcmp(url, "/server-info") || !strncmp(url, "/server-info", 12)))
            http_handler = &raop_handler_server_info;
        else if (!strcmp(method, "POST") && !strcmp(url, "/action"))
            http_handler = &raop_handler_action;
        else if (!strcmp(method, "POST") && !strcmp(url, "/fp-setup")) {
            /* This exchange requires RTSP with a CSeq on the same connection. */
            fairplay_reset(conn->fairplay);
            http_response_set_status(*response, "HTTP/1.1", 400, "Bad Request");
        }
        else if (!strcmp(method, "POST") && !strcmp(url, "/pair-verify") &&
                 conn->raop->mode == RAOP_MODE_AP1 && conn->raop->access == RAOP_ACCESS_OPEN) {
            /* macOS opens a separate HTTP connection for video. Its two
             * signed verification messages use the advertised receiver key.
             * This exchange never grants PIN or password authorization. */
            int length = 0;
            const unsigned char *data = (const unsigned char *)http_request_get_data(request, &length);
            const char *type = http_request_get_header(request, "Content-Type");
            if (!ap1_http_verify_message(conn->http_verify_step, data, length, type)) {
                http_response_set_status(*response, "HTTP/1.1", 400, "Bad Request");
                http_response_set_disconnect(*response, 1);
            } else {
                if (!conn->http_verify_step) pairing_session_set_setup_status(conn->pairing);
                conn->http_verify_step++;
                http_handler = &raop_handler_pairverify;
            }
        }
        else if (video_path(url))
            http_handler = &raop_handler_play;

        if (http_handler) {
            http_handler(conn, request, *response, &response_data, &response_datalen);
        }
        if (conn->reverse_link) {
            http_response_finish(*response, NULL, 0);
            return;
        }

        if (response_datalen > 0) {
            http_response_finish(*response, response_data, response_datalen);
            free(response_data);
        } else {
            http_response_add_header(*response, "Content-Length", "0");
            http_response_finish(*response, NULL, 0);
        }
        return;
    }

    logger_log(conn->raop->logger, LOGGER_DEBUG, "Handling request %s with URL %s", method, url);
    raop_handler_t handler = NULL;
    if (!strcmp(method, "GET") && !strcmp(url, "/info")) {
        handler = &raop_handler_info;
    } else if (!strcmp(method, "POST") && !strcmp(url, "/pair-pin-start")) {
        handler = &raop_handler_pairpinstart;
    } else if (!strcmp(method, "POST") && !strcmp(url, "/pair-setup-pin")) {
        handler = &raop_handler_pairsetup_pin;
    } else if (!strcmp(method, "POST") && !strcmp(url, "/pair-setup")) {
        handler = &raop_handler_pairsetup;
    } else if (!strcmp(method, "POST") && !strcmp(url, "/pair-add")) {
        handler = &raop_handler_pairadd;
    } else if (!strcmp(method, "POST") && !strcmp(url, "/pair-remove")) {
        handler = &raop_handler_pairremove;
    } else if (!strcmp(method, "POST") && !strcmp(url, "/pair-list")) {
        handler = &raop_handler_pairlist;
    } else if (!strcmp(method, "POST") && !strcmp(url, "/pair-verify")) {
        handler = &raop_handler_pairverify;
    } else if (!strcmp(method, "POST") && !strcmp(url, "/fp-setup")) {
        handler = &raop_handler_fpsetup;
    } else if (!strcmp(method, "POST") && !strcmp(url, "/auth-setup")) {
        handler = &raop_handler_authsetup;
    } else if (!strcmp(method, "OPTIONS")) {
        handler = &raop_handler_options;
    } else if (!strcmp(method, "ANNOUNCE")) {
        handler = &raop_handler_announce;
    } else if (!strcmp(method, "SETUP")) {
        handler = conn->classic_announced ? &raop_handler_setup_classic : &raop_handler_setup;
    } else if (!strcmp(method, "GET_PARAMETER")) {
        handler = &raop_handler_get_parameter;
    } else if (!strcmp(method, "SET_PARAMETER")) {
        handler = &raop_handler_set_parameter;
    } else if (!strcmp(method, "POST") && !strcmp(url, "/feedback")) {
        handler = &raop_handler_feedback;
    } else if (!strcmp(method, "POST") && !strcmp(url, "/command")) {
        handler = &raop_handler_command;
    } else if (!strcmp(method, "POST") && !strcmp(url, "/action")) {
        handler = &raop_handler_action;
    } else if (video_path(url)) {
        handler = &raop_handler_play;
    } else if (!strcmp(method, "RECORD")) {
        handler = &raop_handler_record;
    } else if (!strcmp(method, "SETPEERS") || !strcmp(method, "SETPEERSX")) {
        int n = 0;
        const char *body = http_request_get_data(request, &n);
        int count = buffered_set_peers(conn, body, n, !strcmp(method, "SETPEERSX"));
        /* Keep the existing empty acknowledgement for pre-SETUP requests
         * and unsupported lists. Only a valid authenticated update applies. */
        if (count >= 0)
            logger_log(conn->raop->logger, LOGGER_INFO, "[buffered] %s extra=%d", method, count);
        else
            logger_log(conn->raop->logger, LOGGER_INFO, "[buffered] %s ignored bytes=%d", method, n);
    } else if (!strcmp(method, "FLUSHBUFFERED") || !strcmp(method, "SETRATEANCHORTIME")) {
        if (conn->buffered_handle) {
            int n = 0;
            const char *body = http_request_get_data(request, &n);
            if (n <= 0 || buffered_session_command(conn->buffered_session, method, body, n)
                         != BUFFERED_CONTROL_OK)
                logger_log(conn->raop->logger, LOGGER_WARNING, "[buffered] rejected %s", method);
            else
                logger_log(conn->raop->logger, LOGGER_INFO, "[buffered] accepted %s", method);
        }
    } else if (!strcmp(method, "FLUSH")) {
        const char *rtpinfo;
        int next_seq = -1;

        rtpinfo = http_request_get_header(request, "RTP-Info");
        if (rtpinfo) {
            logger_log(conn->raop->logger, LOGGER_DEBUG, "Flush with RTP-Info: %s", rtpinfo);
            if (!strncmp(rtpinfo, "seq=", 4)) {
                next_seq = strtol(rtpinfo + 4, NULL, 10);
            }
        }
        if (conn->raop_rtp) {
            raop_rtp_flush(conn->raop_rtp, next_seq);
        } else {
            logger_log(conn->raop->logger, LOGGER_WARNING, "RAOP not initialized at FLUSH");
        }
    } else if (!strcmp(method, "TEARDOWN")) {
        conn_teardown(conn, request);
    } else if (strcmp(method, "GET") && strcmp(method, "POST") && strcmp(method, "PAUSE")) {
        /* An empty 200 would tell the sender that the step had worked. */
        logger_log(conn->raop->logger, LOGGER_WARNING, "Unsupported RTSP method %s", method);
        http_response_set_status(*response, "RTSP/1.0", 501, "Not Implemented");
    }
    if (handler != NULL) {
        handler(conn, request, *response, &response_data, &response_datalen);
    }
    http_response_finish(*response, response_data, response_datalen);
    if (response_data) {
        free(response_data);
        response_data = NULL;
        response_datalen = 0;
    }
}

static void
conn_request(void *ptr, http_request_t *request, http_response_t **response) {
    raop_conn_t *conn = ptr;
    MUTEX_LOCK(conn->raop->session_mutex);
    /* No response closes the connection. */
    if (!conn->evicted) conn_handle(conn, request, response);
    MUTEX_UNLOCK(conn->raop->session_mutex);
}

static void
conn_socket(void *ptr, int fd) {
    ((raop_conn_t *) ptr)->control_fd = fd;
}

static void
conn_destroy(void *ptr) {
    raop_conn_t *conn = ptr;
    raop_t *raop = conn->raop;

    logger_log(conn->raop->logger, LOGGER_INFO, "Destroying connection");
    MUTEX_LOCK(raop->session_mutex);
    raop_conn_t **link = &raop->conns;
    while (*link && *link != conn) link = &(*link)->next;
    if (*link) *link = conn->next;
    if (!raop->conns) raop->screen_category = NULL;     /* the renderer closes */

    /* In case TEARDOWN was not called. Before resetting the renderer or
     * freeing the timing source of the media workers. */
    conn_stop_media(conn);
    if (conn->raop->callbacks.conn_destroy) {
        conn->raop->callbacks.conn_destroy(conn->raop->callbacks.cls);
    }

    if (conn->raop_ntp) {
        raop_ntp_destroy(conn->raop_ntp);
    }
    rcs_stop(conn);
    event_stop(conn);
#ifdef RPIPLAY_DACP
    music_dacp_stop(&conn->dacp);
#endif
    MUTEX_DESTROY(conn->music_remote.lock);
    MUTEX_DESTROY(conn->event_mutex);

    if (!conn->evicted && conn->raop->callbacks.video_flush)
        conn->raop->callbacks.video_flush(conn->raop->callbacks.cls);

    OPENSSL_cleanse(conn->classic_key, sizeof(conn->classic_key));
    OPENSSL_cleanse(&conn->classic_audio, sizeof(conn->classic_audio));
    free(conn->local);
    free(conn->remote);
    pairing_session_destroy(conn->pairing);
    fairplay_destroy(conn->fairplay);
    if (conn->hap) hap_pairing_destroy((hap_pairing_t *) conn->hap);
    if (conn->ptp) ptp_stop((ptp_t *) conn->ptp);
    free(conn);
    MUTEX_UNLOCK(raop->session_mutex);
}

/* After the 101 reply the sender answers requests on this connection. */
static int
conn_detach(void *ptr, int fd)
{
    raop_conn_t *conn = ptr;
    if (!conn->reverse_link) return 0;
    slideshow_link(conn->raop->slideshow, &conn->reverse_owner, conn->reverse_link - 1, dup(fd));
    return 1;
}

static int
conn_hap(void *ptr)
{
    raop_conn_t *conn = ptr;
    int p = conn->hap_pending;
    conn->hap_pending = 0;
    return p;
}

static int
conn_hap_keys(void *ptr, unsigned char out_key[32], unsigned char in_key[32])
{
    raop_conn_t *conn = ptr;
    unsigned char shared[64];
    int l;
    if (!conn->hap)
        return -1;
    l = hap_pairing_get_shared((hap_pairing_t *) conn->hap, shared, sizeof(shared));
    if (l <= 0)
        return -1;
    /* outgoing (responses) uses Control-Read; incoming (requests) Control-Write */
    hap_control_keys(shared, l, out_key, in_key);
    /* httpd decrypts all subsequent requests, including any bytes
     * following the pairing request in this same TCP read. */
    conn->hap_active = 1;
    return 0;
}

raop_t *
raop_init(int max_clients, raop_callbacks_t *callbacks) {
    raop_t *raop;
    pairing_t *pairing;
    httpd_t *httpd;
    httpd_t *httpd_airplay, *httpd_classic;
    httpd_callbacks_t httpd_cbs;

    assert(callbacks);
    assert(max_clients > 0);
    assert(max_clients < 100);

    /* Initialize the network */
    if (netutils_init() < 0) {
        return NULL;
    }

    /* Validate the callbacks structure */
    if (!callbacks->audio_process ||
        !callbacks->video_process) {
        return NULL;
    }

    /* Allocate the raop_t structure */
    raop = calloc(1, sizeof(raop_t));
    if (!raop) {
        return NULL;
    }
    MUTEX_CREATE(raop->auth_mutex);
    MUTEX_CREATE(raop->session_mutex);

    /* Initialize the logger */
    raop->logger = logger_init();
    /* RPIPLAY_KEYFILE: keep the receiver's pairing key there, so devices that
     * paired with a code still know this receiver after a restart */
    int new_key = 0;
    const char *keyfile = getenv("RPIPLAY_KEYFILE");
    pairing = pairing_init_generate("", keyfile ? keyfile : "", &new_key);
    if (new_key) {
        logger_log(raop->logger, LOGGER_INFO, "AirPlay access: new pairing key in %s", keyfile);
    }
    if (!pairing) {
        free(raop);
        return NULL;
    }

    /* Set HTTP callbacks to our handlers */
    memset(&httpd_cbs, 0, sizeof(httpd_cbs));
    httpd_cbs.opaque = raop;
    const char *estimate = getenv("RPIPLAY_PTP_RTT");
    httpd_cbs.conn_rtt = estimate && !strcmp(estimate,"1") ? conn_rtt : NULL;
    httpd_cbs.conn_init = &conn_init;
    httpd_cbs.conn_request = &conn_request;
    httpd_cbs.conn_destroy = &conn_destroy;
    httpd_cbs.conn_socket = &conn_socket;
    httpd_cbs.conn_hap = &conn_hap;
    httpd_cbs.conn_detach = &conn_detach;
    httpd_cbs.conn_hap_keys = &conn_hap_keys;

    /* Initialize the http daemon. A second listener is needed because iOS
     * exposes _raop (audio) and _airplay (video/control) as separate routes;
     * pointing both at one port collapses them into an audio-only device. */
    httpd = httpd_init(raop->logger, &httpd_cbs, max_clients);
    httpd_airplay = httpd_init(raop->logger, &httpd_cbs, max_clients);
    httpd_classic = httpd_init(raop->logger, &httpd_cbs, max_clients);
    if (!httpd || !httpd_airplay || !httpd_classic) {
        httpd_destroy(httpd);
        httpd_destroy(httpd_airplay);
        httpd_destroy(httpd_classic);
        pairing_destroy(pairing);
        free(raop);
        return NULL;
    }
    /* Copy callbacks structure */
    memcpy(&raop->callbacks, callbacks, sizeof(raop_callbacks_t));
    raop->pairing = pairing;
    raop->httpd = httpd;
    raop->httpd_airplay = httpd_airplay;
    raop->httpd_classic = httpd_classic;
    raop->slideshow = slideshow_init(raop->logger, show_slide, raop);
    return raop;
}

void
raop_destroy(raop_t *raop) {
    if (raop) {
        raop_stop(raop);
        slideshow_destroy(raop->slideshow);
        pairing_destroy(raop->pairing);
        httpd_destroy(raop->httpd);
        httpd_destroy(raop->httpd_airplay);
        httpd_destroy(raop->httpd_classic);
        logger_destroy(raop->logger);
        MUTEX_DESTROY(raop->auth_mutex);
        MUTEX_DESTROY(raop->session_mutex);
        free(raop);

        /* Cleanup the network */
        netutils_cleanup();
    }
}

int
raop_is_running(raop_t *raop) {
    assert(raop);

    return httpd_is_running(raop->httpd);
}

void
raop_set_log_level(raop_t *raop, int level) {
    assert(raop);

    logger_set_level(raop->logger, level);
}

void
raop_set_access(raop_t *raop, int access, const char *password, const char *registry) {
    assert(raop);
    MUTEX_LOCK(raop->auth_mutex);
    raop->nonce[0] = '\0';
    raop->auth_fails = 0;
    memset(&raop->guesses, 0, sizeof(raop->guesses));
    raop->password[0] = '\0';
    raop->access = RAOP_ACCESS_OPEN;
    if (access == RAOP_ACCESS_PIN || access == RAOP_ACCESS_PIN_ALWAYS) {
        raop->access = access;
    } else if (access == RAOP_ACCESS_PASSWORD && password && *password) {
        raop->access = access;
        snprintf(raop->password, sizeof(raop->password), "%s", password);
    }
    snprintf(raop->registry, sizeof(raop->registry), "%s",
             registry && raop->access != RAOP_ACCESS_PIN_ALWAYS ? registry : "");
    MUTEX_UNLOCK(raop->auth_mutex);
}

int
raop_get_access(raop_t *raop) {
    assert(raop);
    return raop->access;
}

void
raop_set_mode(raop_t *raop, int mode) {
    assert(raop);
    raop->mode = (mode == RAOP_MODE_AP2 || mode == RAOP_MODE_HYBRID) ? mode : RAOP_MODE_AP1;
    logger_log(raop->logger, LOGGER_INFO, "AirPlay mode: %s",
               raop->mode == RAOP_MODE_AP2 ? "AirPlay 2 (force)" :
               raop->mode == RAOP_MODE_HYBRID ? "hybrid (AirPlay 1 + 2)" : "AirPlay 1 (current)");
}

int
raop_set_classic_audio(raop_t *raop, int enabled) {
    assert(raop);
    raop->classic_audio = enabled && raop->mode == RAOP_MODE_AP1 && raop->callbacks.music_open;
    return raop->classic_audio;
}

int
raop_get_mode(raop_t *raop) {
    assert(raop);
    return raop->mode;
}

static unsigned long long
receiver_features(raop_t *raop) {
    assert(raop);
    if (raop->mode == RAOP_MODE_AP1)
        return 0x0000001E5A7FEFF7ULL;
    /* Preserve the existing TV impersonation profile. The normal mirror
     * profile adds PTP and buffered playback only for an opted-in sink. */
    unsigned long long mask = tv_video_profile() ?
        0x038BCB46007F8AD0ULL : 0x0383C846007FCAD0ULL;
    if (realtime_only(raop)) {
        /* The TV video profile includes PTP and buffered audio by default. */
        mask &= ~((3ULL << 40) | (1ULL << 52));
    } else if (raop->callbacks.buffered_formats && raop->callbacks.buffered_start &&
               raop->callbacks.buffered_stop) {
        mask |= 3ULL << 40;
        const char *trial = getenv("RPIPLAY_PEERSX_TEST");
        if (trial && !strcmp(trial,"1")) mask |= 1ULL << 52;
    }
#ifdef RPIPLAY_WEBOS
    if (mirror_hevc_enabled()) mask |= 1ULL << 42;
#endif
    /* Licensed MFi identity loaded (bit 26, HasUnifiedAdvertiserInfo, is the
     * /auth-setup capability); bit 51 is not used. Advertise MFi only when a
     * method=1 M4 signer is actually available: the SAP identity alone is not
     * enough, because if macOS picks method=1 and M4 fails its AirPlay UI
     * falls back to a PIN dialog that cannot succeed. Off in the public build
     * (no identity loaded). See METHOD1-MFI-NOTES.md. */
    if (mfi_sap_enabled() && hap_pairing_mfi_m4_available()) mask |= 1ULL << 26;
    /* Transient pairing uses a fixed public code, so it is refused when a
     * code or password is set. Offering it makes iOS try nothing else. */
    if (raop->access != RAOP_ACCESS_OPEN) mask &= ~(1ULL << 48);
    return mask;
}

unsigned long long
raop_get_features(raop_t *raop) {
#ifdef RPIPLAY_AUDIO_ONLY
    return receiver_features(raop) & ~AIRPLAY_VIDEO_BITS;
#else
    return receiver_features(raop);
#endif
}

const char *
raop_get_features_txt(raop_t *raop) {
    assert(raop);
#ifdef RPIPLAY_AUDIO_ONLY
    unsigned long long offer = raop_get_features(raop);
    snprintf(raop->buffered_txt, sizeof(raop->buffered_txt), "0x%X,0x%X",
             (unsigned)offer, (unsigned)(offer >> 32));
    return raop->buffered_txt;
#else
    if (raop->mode == RAOP_MODE_AP1) {
        /* Bits 0 and 4 let macOS select URL video and HLS. Only offer
         * this route where HTTP video verification is supported. */
        return raop->callbacks.video_control && raop->access == RAOP_ACCESS_OPEN
            ? AP1_VIDEO_FEATURES : AIRPLAY_FEATURES;
    }
    if (raop->access != RAOP_ACCESS_OPEN || realtime_only(raop) || (raop->callbacks.buffered_formats &&
        raop->callbacks.buffered_start && raop->callbacks.buffered_stop)) {
        /* HEVC selection is per /info query as before. */
        unsigned long long mask = raop_get_features(raop) & ~(1ULL << 42);
        snprintf(raop->buffered_txt, sizeof(raop->buffered_txt), "0x%X,0x%X",
                 (unsigned)mask, (unsigned)(mask >> 32));
        return raop->buffered_txt;
    }
    return tv_video_profile() ? "0x7F8AD0,0x38BCB46" : "0x7FCAD0,0x383C846";
#endif
}

void
raop_set_tv_model(raop_t *raop, const char *model) {
    assert(raop);
    size_t n = model ? strlen(model) : 0;
    raop->tv_model[0] = 0;
    if (!n || n >= sizeof(raop->tv_model)) return;
    if (strspn(model, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-") != n) return;
    memcpy(raop->tv_model, model, n + 1);
}

const char *
raop_get_model(raop_t *raop) {
    assert(raop);
#ifdef RPIPLAY_AUDIO_ONLY
    return AIRPLAY_MODEL;
#endif
    if (raop->mode == RAOP_MODE_AP1)
        return "AppleTV2,1";
    if (!tv_video_profile()) return "AppleTV2,1";
    return raop->tv_model[0] ? raop->tv_model : "LG TV";
}

const char *
raop_get_srcvers(raop_t *raop) {
    assert(raop);
    if (raop->mode == RAOP_MODE_AP1)
        return "220.68";
    /* Compare the two existing source versions independently of the TV
     * model, MFi flag and video profile. Only for buffered lab trials. */
    const char *probe = getenv("RPIPLAY_MUSIC_VERSION_TEST");
#if defined(RPIPLAY_MUSIC_VERSION_DEFAULT) || defined(RPIPLAY_AUDIO_ONLY)
    if (!probe) probe = "1";
#endif
    int trial = probe && !strcmp(probe, "1") && raop->callbacks.buffered_formats &&
                raop->callbacks.buffered_start && raop->callbacks.buffered_stop;
    return tv_video_profile() || trial ? "377.25.06" : "220.68";
}

void
raop_set_port(raop_t *raop, unsigned short port) {
    assert(raop);
    raop->port = port;
}

unsigned short
raop_get_port(raop_t *raop) {
    assert(raop);
    return raop->port;
}

void *
raop_get_callback_cls(raop_t *raop) {
    assert(raop);
    return raop->callbacks.cls;
}

void
raop_set_log_callback(raop_t *raop, raop_log_callback_t callback, void *cls) {
    assert(raop);

    logger_set_callback(raop->logger, callback, cls);
}

void
raop_set_dnssd(raop_t *raop, dnssd_t *dnssd) {
    unsigned char public_key[ED25519_KEY_SIZE];
    assert(dnssd);
    pairing_get_public_key(raop->pairing, public_key);
    char *pk_hex = utils_hex_to_string(public_key, ED25519_KEY_SIZE);
    dnssd_set_pk(dnssd, pk_hex);
    free(pk_hex);
    raop->dnssd = dnssd;
}


int
raop_start(raop_t *raop, unsigned short *port) {
    int r;
    unsigned short ap = 0;
    int i;
    assert(raop);
    assert(port);
    r = httpd_start(raop->httpd, port);
    if (r <= 0)
        return r;
    /* _airplay gets its own live listener, normally port+1. If that is
     * taken, try the next few ports; the mDNS record advertises whichever
     * one bound. */
    for (i = 1; i < 10; i++) {
        ap = (unsigned short) (*port + i);
        if (httpd_start(raop->httpd_airplay, &ap) > 0) {
            raop->airplay_port = ap;
            logger_log(raop->logger, LOGGER_INFO,
                       "AirPlay HTTP listener on %u (RTSP on %u)", ap, *port);
            break;
        }
    }
    if (!raop->airplay_port) {
        logger_log(raop->logger, LOGGER_WARNING,
                   "no separate _airplay port; sharing %u", *port);
        raop->airplay_port = *port;
    }
    if (raop->classic_audio) {
        ap = RAOP_CLASSIC_PORT;
        if (httpd_start(raop->httpd_classic, &ap) > 0)
            logger_log(raop->logger, LOGGER_INFO, "Classic audio listener on %u", ap);
        else
            logger_log(raop->logger, LOGGER_WARNING,
                       "Port %u unavailable, classic audio will be slow to connect", ap);
    }
    return r;
}

unsigned short
raop_get_airplay_port(raop_t *raop) {
    assert(raop);
    return raop->airplay_port ? raop->airplay_port : raop->port;
}

void
raop_stop(raop_t *raop) {
    assert(raop);
    httpd_stop(raop->httpd_classic);
    httpd_stop(raop->httpd_airplay);
    httpd_stop(raop->httpd);
}
