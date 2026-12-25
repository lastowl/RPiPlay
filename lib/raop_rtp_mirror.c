/*
 * Copyright (c) 2019 dsafa22, All Rights Reserved.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 */

#include "raop_rtp_mirror.h"
#include "music_remote.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <errno.h>
#include <time.h>
#include <stdbool.h>
#include <netinet/tcp.h>

#include "raop.h"
#include "netutils.h"
#include "netaddr.h"
#include "compat.h"
#include "logger.h"
#include "byteutils.h"
#include "mirror_buffer.h"
#include "stream.h"


#include "mirror_nal.h"
#ifdef RPIPLAY_WEBOS
#include "mirror_test.h"
#endif

struct raop_rtp_mirror_s {
    logger_t *logger;
    raop_callbacks_t callbacks;
    raop_ntp_t *ntp;

    /* Buffer to handle all resends */
    mirror_buffer_t *buffer;
    struct music_remote *remote; /* borrowed; NULL if the sender takes no commands */

    /* Remote address as sockaddr */
    struct sockaddr_storage remote_saddr;
    socklen_t remote_saddr_len;

    /* MUTEX LOCKED VARIABLES START */
    /* These variables only edited mutex locked */
    int running;
    int joined;

    int flush;
    thread_handle_t thread_mirror;
    mutex_handle_t run_mutex;

    /* MUTEX LOCKED VARIABLES END */
    int mirror_data_sock;

    unsigned short mirror_data_lport;
};

static int
raop_rtp_parse_remote(raop_rtp_mirror_t *raop_rtp_mirror, const unsigned char *remote, int remotelen)
{
    char address[NETADDR_TEXT];
    assert(raop_rtp_mirror);
    logger_log(raop_rtp_mirror->logger, LOGGER_DEBUG, "raop_rtp_mirror remote ip = %s", netaddr_text(remote, remotelen, address));
    raop_rtp_mirror->remote_saddr_len = netaddr_sockaddr(&raop_rtp_mirror->remote_saddr, remote, remotelen, 0);
    return raop_rtp_mirror->remote_saddr_len ? 0 : -1;
}

#define NO_FLUSH (-42)
raop_rtp_mirror_t *raop_rtp_mirror_init(logger_t *logger, raop_callbacks_t *callbacks, raop_ntp_t *ntp,
                                        const unsigned char *remote, int remotelen,
                                        const unsigned char *aeskey, const unsigned char *ecdh_secret)
{
    raop_rtp_mirror_t *raop_rtp_mirror;

    assert(logger);
    assert(callbacks);

    raop_rtp_mirror = calloc(1, sizeof(raop_rtp_mirror_t));
    if (!raop_rtp_mirror) {
        return NULL;
    }
    raop_rtp_mirror->logger = logger;
    raop_rtp_mirror->ntp = ntp;

    memcpy(&raop_rtp_mirror->callbacks, callbacks, sizeof(raop_callbacks_t));
    raop_rtp_mirror->buffer = mirror_buffer_init(logger, aeskey, ecdh_secret);
    if (!raop_rtp_mirror->buffer) {
        free(raop_rtp_mirror);
        return NULL;
    }
    if (raop_rtp_parse_remote(raop_rtp_mirror, remote, remotelen) < 0) {
        free(raop_rtp_mirror);
        return NULL;
    }
    raop_rtp_mirror->running = 0;
    raop_rtp_mirror->joined = 1;
    raop_rtp_mirror->flush = NO_FLUSH;

    MUTEX_CREATE(raop_rtp_mirror->run_mutex);
    return raop_rtp_mirror;
}

void
raop_rtp_init_mirror_aes(raop_rtp_mirror_t *raop_rtp_mirror, uint64_t streamConnectionID)
{
    mirror_buffer_init_aes(raop_rtp_mirror->buffer, streamConnectionID);
}

void
raop_rtp_init_mirror_chacha(raop_rtp_mirror_t *raop_rtp_mirror, uint64_t streamConnectionID)
{
    mirror_buffer_init_chacha(raop_rtp_mirror->buffer, streamConnectionID);
}

void
raop_rtp_mirror_set_secret(raop_rtp_mirror_t *raop_rtp_mirror, const unsigned char *secret, int len)
{
    mirror_buffer_set_secret(raop_rtp_mirror->buffer, secret, len);
}

void
raop_rtp_mirror_set_remote(raop_rtp_mirror_t *raop_rtp_mirror, struct music_remote *remote)
{
    raop_rtp_mirror->remote = remote;
}

//#define DUMP_H264

#define RAOP_PACKET_LEN 32768
#define STREAM_GONE_SECONDS 3       /* then stop showing its last picture */

int
raop_rtp_mirror_keepalive(int fd)
{
    int on = 1, idle = 6, interval = 2, probes = 3;
    if (setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on)) < 0 ||
        setsockopt(fd, SOL_TCP, TCP_KEEPIDLE, &idle, sizeof(idle)) < 0 ||
        setsockopt(fd, SOL_TCP, TCP_KEEPINTVL, &interval, sizeof(interval)) < 0 ||
        setsockopt(fd, SOL_TCP, TCP_KEEPCNT, &probes, sizeof(probes)) < 0) return -1;
    return 0;
}

/* Whose picture is on the screen. A phone that comes back quickly has a new
 * mirror running before its old one ends, and the old one must not close it. */
static raop_rtp_mirror_t *showing;

static void
show(raop_rtp_mirror_t *mirror, h264_decode_struct *frame)
{
    __atomic_store_n(&showing, mirror, __ATOMIC_SEQ_CST);
    mirror->callbacks.video_process(mirror->callbacks.cls, mirror->ntp, frame);
}

void
raop_rtp_mirror_over(raop_rtp_mirror_t *mirror, const char *why)
{
    raop_rtp_mirror_t *mine = mirror;
    if (!__atomic_compare_exchange_n(&showing, &mine, NULL, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return;
    logger_log(mirror->logger, LOGGER_INFO, "Mirror picture over: %s", why);
    if (mirror->callbacks.video_end) mirror->callbacks.video_end(mirror->callbacks.cls);
}

/**
 * Mirror
 */
static THREAD_RETVAL
raop_rtp_mirror_thread(void *arg)
{
    raop_rtp_mirror_t *raop_rtp_mirror = arg;
    assert(raop_rtp_mirror);

    int stream_fd = -1;
    unsigned char packet[128];
    memset(packet, 0 , 128);
    unsigned char* payload = NULL;
    unsigned int readstart = 0;
    int codec = -1, hevc_session = 0;
    time_t closed_at = 0;

#ifdef DUMP_H264
    // C decrypted
    FILE* file = fopen("/home/pi/Airplay.h264", "wb");
    // Encrypted source file
    FILE* file_source = fopen("/home/pi/Airplay.source", "wb");
    FILE* file_len = fopen("/home/pi/Airplay.len", "wb");
#endif

    while (1) {
        fd_set rfds;
        struct timeval tv;
        int nfds, ret;
        MUTEX_LOCK(raop_rtp_mirror->run_mutex);
        if (!raop_rtp_mirror->running) {
            MUTEX_UNLOCK(raop_rtp_mirror->run_mutex);
            break;
        }
        MUTEX_UNLOCK(raop_rtp_mirror->run_mutex);

        struct timespec clock;
        if (closed_at && !clock_gettime(CLOCK_MONOTONIC, &clock) && clock.tv_sec - closed_at >= STREAM_GONE_SECONDS) {
            closed_at = 0;
            raop_rtp_mirror_over(raop_rtp_mirror, "the sender closed the stream");
        }

        /* Set timeout value to 5ms */
        tv.tv_sec = 0;
        tv.tv_usec = 5000;

        /* Get the correct nfds value and set rfds */
        FD_ZERO(&rfds);
        if (stream_fd == -1) {
            FD_SET(raop_rtp_mirror->mirror_data_sock, &rfds);
            nfds = raop_rtp_mirror->mirror_data_sock+1;
        } else {
            FD_SET(stream_fd, &rfds);
            nfds = stream_fd+1;
        }
        ret = select(nfds, &rfds, NULL, NULL, &tv);
        if (ret == 0) {
            /* Timeout happened */
            continue;
        } else if (ret == -1) {
            logger_log(raop_rtp_mirror->logger, LOGGER_ERR, "raop_rtp_mirror error in select");
            break;
        }

        if (stream_fd == -1 && FD_ISSET(raop_rtp_mirror->mirror_data_sock, &rfds)) {
            struct sockaddr_storage saddr;
            socklen_t saddrlen;

            logger_log(raop_rtp_mirror->logger, LOGGER_DEBUG, "raop_rtp_mirror accepting client");
            saddrlen = sizeof(saddr);
            stream_fd = accept(raop_rtp_mirror->mirror_data_sock, (struct sockaddr *)&saddr, &saddrlen);
            if (stream_fd == -1) {
                logger_log(raop_rtp_mirror->logger, LOGGER_ERR, "raop_rtp_mirror error in accept %d %s", errno, strerror(errno));
                break;
            }

            // We're calling recv for a certain amount of data, so we need a timeout
            struct timeval tv;
            tv.tv_sec = 0;
            tv.tv_usec = 5000;
            if (setsockopt(stream_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
                logger_log(raop_rtp_mirror->logger, LOGGER_ERR, "raop_rtp_mirror could not set stream socket timeout %d %s", errno, strerror(errno));
                break;
            }
            if (raop_rtp_mirror_keepalive(stream_fd) < 0)
                logger_log(raop_rtp_mirror->logger, LOGGER_WARNING, "raop_rtp_mirror could not set stream socket keepalive %d %s", errno, strerror(errno));
            closed_at = 0;
            readstart = 0;
            codec = -1;
        }

        if (stream_fd != -1 && FD_ISSET(stream_fd, &rfds)) {

            // The first 128 bytes are some kind of header for the payload that follows
            while (payload == NULL && readstart < 128) {
                ret = recv(stream_fd, packet + readstart, 128 - readstart, 0);
                if (ret <= 0) break;
                readstart = readstart + ret;
            }

            if (payload == NULL && ret == 0) {
                logger_log(raop_rtp_mirror->logger, LOGGER_ERR, "raop_rtp_mirror tcp socket closed");
                closesocket(stream_fd);
                readstart = 0;  /* A reconnect starts with a new header. */
                stream_fd = -1;
                if (!clock_gettime(CLOCK_MONOTONIC, &clock)) closed_at = clock.tv_sec;
                continue;
            } else if (payload == NULL && ret == -1) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) continue; // Timeouts can happen even if the connection is fine
                logger_log(raop_rtp_mirror->logger, LOGGER_ERR, "raop_rtp_mirror error in header recv: %d", errno);
                break;
            }

            int payload_size = byteutils_get_int(packet, 0);
            unsigned short payload_type = byteutils_get_short(packet, 4) & 0xff;
            unsigned short payload_option = byteutils_get_short(packet, 6);

            if (payload == NULL) {
                if (payload_size < 0 || payload_size > 32*1024*1024) break;
                payload = malloc(payload_size ? payload_size : 1);
                if (!payload) break;
                readstart = 0;
            }

            while (readstart < payload_size) {
                // Payload data
                ret = recv(stream_fd, payload + readstart, payload_size - readstart, 0);
                if (ret <= 0) break;
                readstart = readstart + ret;
            }

            if (ret == 0) {
                logger_log(raop_rtp_mirror->logger, LOGGER_ERR, "raop_rtp_mirror tcp socket closed");
                break;
            } else if (ret == -1) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) continue; // Timeouts can happen even if the connection is fine
                logger_log(raop_rtp_mirror->logger, LOGGER_ERR, "raop_rtp_mirror error in recv: %d", errno);
                break;
            }

            if (payload_type == 0) {
                // Normal video data (VCL NAL)

                // Conveniently, the video data is already stamped with the remote wall clock time,
                // so no additional clock syncing needed. The only thing odd here is that the video
                // ntp time stamps don't include the SECONDS_FROM_1900_TO_1970, so it's really just
                // counting micro seconds since last boot.
                uint64_t ntp_timestamp_raw = byteutils_get_long(packet, 8);
                uint64_t ntp_timestamp_remote = raop_ntp_timestamp_to_micro_seconds(ntp_timestamp_raw, false);
                uint64_t ntp_timestamp = raop_ntp_convert_remote_time(raop_rtp_mirror->ntp, ntp_timestamp_remote);

                uint64_t ntp_now = raop_ntp_get_local_time(raop_rtp_mirror->ntp);
                logger_log(raop_rtp_mirror->logger, LOGGER_DEBUG, "raop_rtp_mirror video ntp = %llu, now = %llu, latency = %lld",
                           ntp_timestamp, ntp_now, ((int64_t) ntp_now) - ((int64_t) ntp_timestamp));

#ifdef DUMP_H264
                fwrite(payload, payload_size, 1, file_source);
                fwrite(&readstart, sizeof(readstart), 1, file_len);
#endif

                // Decrypt data
                unsigned char* payload_decrypted = malloc(payload_size);
                if (!payload_decrypted) break;
                int payload_decrypted_size = 0;
                if (mirror_buffer_decrypt_frame(raop_rtp_mirror->buffer, payload, payload_size,
                                                payload_decrypted, &payload_decrypted_size,
                                                packet, 128) != 0 ||
                    payload_decrypted_size <= 0) {
                    logger_log(raop_rtp_mirror->logger, LOGGER_ERR,
                               "raop_rtp_mirror could not decrypt a %d-byte payload", payload_size);
                    /* Later frames build on the lost one. */
                    if (raop_rtp_mirror->remote) music_remote_want_key(raop_rtp_mirror->remote, 1);
                    free(payload_decrypted);
                    free(payload);
                    payload = NULL;
                    memset(packet, 0, 128);
                    readstart = 0;
                    continue;
                }

                if (codec >= 0 && mirror_annexb(payload_decrypted, payload_decrypted_size)) {
                    h264_decode_struct frame = {0};
                    frame.data_len = payload_decrypted_size;
                    frame.data = payload_decrypted;
                    frame.frame_type = codec + 1;
                    frame.pts = ntp_timestamp;
#ifdef DUMP_H264
                    fwrite(frame.data, frame.data_len, 1, file);
#endif
                    show(raop_rtp_mirror, &frame);
                    if (raop_rtp_mirror->remote)
                        music_remote_want_key(raop_rtp_mirror->remote, frame.want_key);
                }
                free(payload_decrypted);
            } else if (payload_type == 1 && payload_size) {
                int hevc = payload_size >= 8 && !memcmp(payload+4, "hvc1", 4);
                int enabled = !hevc;
#ifdef RPIPLAY_WEBOS
                /* A quality change mid-session leaves the sender on the codec it
                 * started with, even when the new offer is H.264 only. */
                enabled |= hevc_session || mirror_hevc_enabled();
#endif
                codec = -1;
                unsigned char *config = enabled && payload_size <= 102400 ?
                    malloc(payload_size+4) : NULL;
                int count = config ? mirror_config(payload, payload_size, config, hevc) : 0;
                logger_log(raop_rtp_mirror->logger, count ? LOGGER_INFO : LOGGER_WARNING,
                           "Mirror configuration %s bytes=%d AnnexB=%d",
                           hevc ? "HEVC" : "AVC", payload_size, count);
                if (!count)
                    logger_log(raop_rtp_mirror->logger, LOGGER_ERR,
                               "Mirror picture stopped: %s, waiting for a usable stream header",
                               enabled ? "header not understood" : "HEVC is not accepted here");
                if (count) {
                    codec = hevc ? 2 : 0;
                    hevc_session |= hevc;
                    h264_decode_struct frame = {0};
                    frame.data = config;
                    frame.data_len = count;
                    frame.frame_type = codec;
                    if (hevc) {
                        unsigned w=payload[32]*256u+payload[33];
                        unsigned h=payload[34]*256u+payload[35];
                        logger_log(raop_rtp_mirror->logger, LOGGER_INFO,
                                   "HEVC %ux%u profile=%u level=%u chroma=%u bits=%u",
                                   w,h,payload[95]&31,payload[106],payload[110]&3,8+(payload[111]&7));
                    }
#ifdef DUMP_H264
                    fwrite(config, count, 1, file);
#endif
                    show(raop_rtp_mirror, &frame);
                }
                free(config);
            }

            free(payload);
            payload = NULL;
            memset(packet, 0, 128);
            readstart = 0;
        }
    }

    free(payload);
    /* Close the stream file descriptor */
    if (stream_fd != -1) {
        closesocket(stream_fd);
    }

#ifdef DUMP_H264
        fclose(file);
    fclose(file_source);
    fclose(file_len);
#endif

    // Ensure running reflects the actual state
    MUTEX_LOCK(raop_rtp_mirror->run_mutex);
    int lost = raop_rtp_mirror->running;    /* nobody asked it to stop */
    raop_rtp_mirror->running = false;
    MUTEX_UNLOCK(raop_rtp_mirror->run_mutex);
    if (lost) raop_rtp_mirror_over(raop_rtp_mirror, "the stream was lost");

    logger_log(raop_rtp_mirror->logger, LOGGER_DEBUG, "raop_rtp_mirror exiting TCP thread");

    return 0;
}

void
raop_rtp_start_mirror(raop_rtp_mirror_t *raop_rtp_mirror, int use_udp, unsigned short *mirror_data_lport)
{
    logger_log(raop_rtp_mirror->logger, LOGGER_INFO, "raop_rtp_mirror starting mirroring");
    int use_ipv6 = 0;

    assert(raop_rtp_mirror);

    MUTEX_LOCK(raop_rtp_mirror->run_mutex);
    if (raop_rtp_mirror->running || !raop_rtp_mirror->joined) {
        MUTEX_UNLOCK(raop_rtp_mirror->run_mutex);
        return;
    }

    use_ipv6 = raop_rtp_mirror->remote_saddr.ss_family == AF_INET6;
    if (raop_rtp_init_mirror_sockets(raop_rtp_mirror, use_ipv6) < 0) {
        logger_log(raop_rtp_mirror->logger, LOGGER_ERR, "raop_rtp_mirror initializing sockets failed");
        MUTEX_UNLOCK(raop_rtp_mirror->run_mutex);
        return;
    }
    if (mirror_data_lport) *mirror_data_lport = raop_rtp_mirror->mirror_data_lport;

    /* Create the thread and initialize running values */
    raop_rtp_mirror->running = 1;
    raop_rtp_mirror->joined = 0;

    THREAD_CREATE(raop_rtp_mirror->thread_mirror, raop_rtp_mirror_thread, raop_rtp_mirror);
    MUTEX_UNLOCK(raop_rtp_mirror->run_mutex);
}

void raop_rtp_mirror_stop(raop_rtp_mirror_t *raop_rtp_mirror) {
    assert(raop_rtp_mirror);

    /* A worker that exited on EOF still needs joining. */
    MUTEX_LOCK(raop_rtp_mirror->run_mutex);
    if (raop_rtp_mirror->joined) {
        MUTEX_UNLOCK(raop_rtp_mirror->run_mutex);
        return;
    }
    raop_rtp_mirror->running = 0;
    MUTEX_UNLOCK(raop_rtp_mirror->run_mutex);

    /* Join the thread */
    THREAD_JOIN(raop_rtp_mirror->thread_mirror);

    if (raop_rtp_mirror->mirror_data_sock != -1) {
        closesocket(raop_rtp_mirror->mirror_data_sock);
        raop_rtp_mirror->mirror_data_sock = -1;
    }

    /* Mark thread as joined */
    MUTEX_LOCK(raop_rtp_mirror->run_mutex);
    raop_rtp_mirror->joined = 1;
    MUTEX_UNLOCK(raop_rtp_mirror->run_mutex);
}

void raop_rtp_mirror_destroy(raop_rtp_mirror_t *raop_rtp_mirror) {
    if (raop_rtp_mirror) {
        raop_rtp_mirror_stop(raop_rtp_mirror);
        raop_rtp_mirror_over(raop_rtp_mirror, "the connection ended");
        MUTEX_DESTROY(raop_rtp_mirror->run_mutex);
        mirror_buffer_destroy(raop_rtp_mirror->buffer);
        free(raop_rtp_mirror);
    }
}

static int
raop_rtp_init_mirror_sockets(raop_rtp_mirror_t *raop_rtp_mirror, int use_ipv6)
{
    int dsock = -1;
    unsigned short dport = 0;

    assert(raop_rtp_mirror);

    dsock = netutils_init_socket(&dport, use_ipv6, 0);
    if (dsock == -1) {
        goto sockets_cleanup;
    }

    /* Listen to the data socket if using TCP */
    if (listen(dsock, 1) < 0) {
        goto sockets_cleanup;
    }

    /* Set socket descriptors */
    raop_rtp_mirror->mirror_data_sock = dsock;

    /* Set port values */
    raop_rtp_mirror->mirror_data_lport = dport;
    return 0;

    sockets_cleanup:
    if (dsock != -1) closesocket(dsock);
    return -1;
}
