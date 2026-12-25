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
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <time.h>

#include "raop_rtp.h"
#include "live_format.h"
#include "raop.h"
#include "raop_classic.h"
#include "raop_buffer.h"
#include "netutils.h"
#include "netaddr.h"
#include "compat.h"
#include "logger.h"
#include "byteutils.h"
#include "mirror_buffer.h"
#include "stream.h"

#define NO_FLUSH (-42)
#define MAX_RTP_COVERART_SIZE (4 * 1024 * 1024)

#define RAOP_RTP_SAMPLE_RATE (44100.0 / 1000000.0)
#define RAOP_RTP_SYNC_DATA_COUNT 8

typedef struct raop_rtp_sync_data_s {
    uint64_t ntp_time; // The local wall clock time at the time of rtp_time
    uint32_t rtp_time; // The remote rtp clock time corresponding to ntp_time
} raop_rtp_sync_data_t;

struct raop_rtp_s {
    logger_t *logger;
    raop_callbacks_t callbacks;
    unsigned music_rate, music_spf, music_bits;
    unsigned packets, repeats;  /* audio thread only */
    int music_codec;            /* RAOP_MUSIC_*, ALAC unless classic audio says otherwise */ /* immutable from start through join */
    struct music_remote *music_remote;
    int classic;                /* ANNOUNCE session: audio is sent well ahead */

    // Time and sync
    raop_ntp_t *ntp;
    double rtp_sync_scale;
    unsigned live_format, live_spf;     /* for audio_process, see live_format.h */
    int64_t rtp_sync_offset;
    raop_rtp_sync_data_t sync_data[RAOP_RTP_SYNC_DATA_COUNT];
    int sync_data_index;

    // Transmission Stats, could be used if a playout buffer is needed
    // float interarrival_jitter; // As defined by RTP RFC 3550, Section 6.4.1
    // unsigned int last_packet_transit_time;
    //int transit = (packet_receive_time - packet_send_time);
    // int d = transit - last_packet_transit_time;
    // if (d < 0) d = -d;
    // interarrival_jitter = (1.f / 16.f) * ((double) d - interarrival_jitter);

    /* Buffer to handle all resends */
    raop_buffer_t *buffer;

    /* Remote address as sockaddr */
    struct sockaddr_storage remote_saddr;
    socklen_t remote_saddr_len;

    /* MUTEX LOCKED VARIABLES START */
    /* These variables only edited mutex locked */
    int running;
    int joined;

    float volume;
    int volume_changed;
    unsigned char *metadata;
    int metadata_len;
    unsigned char *coverart;
    int coverart_len;
    int coverart_changed;
    char *dacp_id;
    char *active_remote_header;
    unsigned int progress_start;
    unsigned int progress_curr;
    unsigned int progress_end;
    int progress_changed;

    int flush;
    thread_handle_t thread;
    mutex_handle_t run_mutex;
    /* MUTEX LOCKED VARIABLES END */

    /* Remote control and timing ports */
    unsigned short control_rport;

    /* Sockets for control and data */
    int csock, dsock;

    /* Local control, timing and data ports */
    unsigned short control_lport;
    unsigned short data_lport;

    /* Initialized after the first control packet */
    struct sockaddr_storage control_saddr;
    socklen_t control_saddr_len;
    unsigned short control_seqnum;
};

static int
raop_rtp_parse_remote(raop_rtp_t *raop_rtp, const unsigned char *remote, int remotelen)
{
    char address[NETADDR_TEXT];
    assert(raop_rtp);
    logger_log(raop_rtp->logger, LOGGER_DEBUG, "raop_rtp remote ip = %s", netaddr_text(remote, remotelen, address));
    raop_rtp->remote_saddr_len = netaddr_sockaddr(&raop_rtp->remote_saddr, remote, remotelen, 0);
    return raop_rtp->remote_saddr_len ? 0 : -1;
}

raop_rtp_t *
raop_rtp_init(logger_t *logger, raop_callbacks_t *callbacks, raop_ntp_t *ntp, const unsigned char *remote, int remotelen,
              const unsigned char *aeskey, const unsigned char *aesiv, const unsigned char *ecdh_secret)
{
    raop_rtp_t *raop_rtp;

    assert(logger);
    assert(callbacks);

    raop_rtp = calloc(1, sizeof(raop_rtp_t));
    if (!raop_rtp) {
        return NULL;
    }
    raop_rtp->logger = logger;
    raop_rtp->ntp = ntp;
    raop_rtp->classic = ecdh_secret == NULL;

    raop_rtp->rtp_sync_offset = 0;
    raop_rtp->rtp_sync_scale = RAOP_RTP_SAMPLE_RATE;
    raop_rtp->live_format = LIVE_MIRROR;
    raop_rtp->live_spf = 480;
    raop_rtp->sync_data_index = 0;
    for (int i = 0; i < RAOP_RTP_SYNC_DATA_COUNT; ++i) {
        raop_rtp->sync_data[i].ntp_time = 0;
        raop_rtp->sync_data[i].rtp_time = 0;
    }

    memcpy(&raop_rtp->callbacks, callbacks, sizeof(raop_callbacks_t));
    raop_rtp->buffer = raop_buffer_init(logger, aeskey, aesiv, ecdh_secret);
    if (!raop_rtp->buffer) {
        free(raop_rtp);
        return NULL;
    }
    if (raop_rtp_parse_remote(raop_rtp, remote, remotelen) < 0) {
        free(raop_rtp);
        return NULL;
    }

    raop_rtp->running = 0;
    raop_rtp->joined = 1;
    raop_rtp->flush = NO_FLUSH;

    MUTEX_CREATE(raop_rtp->run_mutex);
    return raop_rtp;
}


void
raop_rtp_destroy(raop_rtp_t *raop_rtp)
{
    if (raop_rtp) {
        raop_rtp_stop(raop_rtp);
        MUTEX_DESTROY(raop_rtp->run_mutex);
        raop_buffer_destroy(raop_rtp->buffer);
        free(raop_rtp->metadata);
        free(raop_rtp->coverart);
        free(raop_rtp->dacp_id);
        free(raop_rtp->active_remote_header);
        free(raop_rtp);
    }
}

static int
raop_rtp_resend_callback(void *opaque, unsigned short seqnum, unsigned short count)
{
    raop_rtp_t *raop_rtp = opaque;
    unsigned char packet[8];
    unsigned short ourseqnum;
    struct sockaddr *addr;
    socklen_t addrlen;
    int ret;

    addr = (struct sockaddr *)&raop_rtp->control_saddr;
    addrlen = raop_rtp->control_saddr_len;

    logger_log(raop_rtp->logger, LOGGER_DEBUG, "raop_rtp got resend request %d %d", seqnum, count);
    ourseqnum = raop_rtp->control_seqnum++;

    /* Fill the request buffer */
    packet[0] = 0x80;
    packet[1] = 0x55|0x80;
    packet[2] = (ourseqnum >> 8);
    packet[3] =  ourseqnum;
    packet[4] = (seqnum >> 8);
    packet[5] =  seqnum;
    packet[6] = (count >> 8);
    packet[7] =  count;

    ret = sendto(raop_rtp->csock, (const char *)packet, sizeof(packet), 0, addr, addrlen);
    if (ret == -1) {
        logger_log(raop_rtp->logger, LOGGER_WARNING, "raop_rtp resend failed: %d", SOCKET_GET_ERROR());
    }

    return 0;
}

static int
raop_rtp_init_sockets(raop_rtp_t *raop_rtp, int use_ipv6, int use_udp)
{
    int csock = -1, dsock = -1;
    unsigned short cport = 0, dport = 0;

    assert(raop_rtp);

    csock = netutils_init_socket(&cport, use_ipv6, 1);
    dsock = netutils_init_socket(&dport, use_ipv6, 1);

    if (csock == -1 || dsock == -1) {
        goto sockets_cleanup;
    }

    /* Two seconds of uncompressed sound can arrive at once: 500 KB, and the
     * kernel counts more than that. Only root may pass its usual limit. */
    int space = 1 << 20;
#ifdef SO_RCVBUFFORCE
    if (setsockopt(dsock, SOL_SOCKET, SO_RCVBUFFORCE, &space, sizeof(space)))
#endif
        setsockopt(dsock, SOL_SOCKET, SO_RCVBUF, (const char *) &space, sizeof(space));

    /* Set socket descriptors */
    raop_rtp->csock = csock;
    raop_rtp->dsock = dsock;

    /* Set port values */
    raop_rtp->control_lport = cport;
    raop_rtp->data_lport = dport;
    return 0;

    sockets_cleanup:
    if (csock != -1) closesocket(csock);
    if (dsock != -1) closesocket(dsock);
    return -1;
}

static int
raop_rtp_process_events(raop_rtp_t *raop_rtp, void *music)
{
    int flush;
    float volume;
    int volume_changed;
    unsigned char *metadata;
    int metadata_len;
    unsigned char *coverart;
    int coverart_len;
    int coverart_changed;
    char *dacp_id;
    char *active_remote_header;
    unsigned int progress_start;
    unsigned int progress_curr;
    unsigned int progress_end;
    int progress_changed;

    assert(raop_rtp);

    MUTEX_LOCK(raop_rtp->run_mutex);
    if (!raop_rtp->running) {
        MUTEX_UNLOCK(raop_rtp->run_mutex);
        return 1;
    }

    /* Read the volume level */
    volume = raop_rtp->volume;
    volume_changed = raop_rtp->volume_changed;
    raop_rtp->volume_changed = 0;

    /* Read the flush value */
    flush = raop_rtp->flush;
    raop_rtp->flush = NO_FLUSH;

    /* Read the metadata */
    metadata = raop_rtp->metadata;
    metadata_len = raop_rtp->metadata_len;
    raop_rtp->metadata = NULL;
    raop_rtp->metadata_len = 0;

    /* Read the coverart */
    coverart_changed = raop_rtp->coverart_changed;
    raop_rtp->coverart_changed = 0;
    coverart = raop_rtp->coverart;
    coverart_len = raop_rtp->coverart_len;
    raop_rtp->coverart = NULL;
    raop_rtp->coverart_len = 0;

    /* Read DACP remote control data */
    dacp_id = raop_rtp->dacp_id;
    active_remote_header = raop_rtp->active_remote_header;
    raop_rtp->dacp_id = NULL;
    raop_rtp->active_remote_header = NULL;

    /* Read the progress values */
    progress_start = raop_rtp->progress_start;
    progress_curr = raop_rtp->progress_curr;
    progress_end = raop_rtp->progress_end;
    progress_changed = raop_rtp->progress_changed;
    raop_rtp->progress_changed = 0;

    MUTEX_UNLOCK(raop_rtp->run_mutex);

    /* Call set_volume callback if changed */
    if (volume_changed) {
        if (raop_rtp->callbacks.audio_set_volume) {
            raop_rtp->callbacks.audio_set_volume(raop_rtp->callbacks.cls, volume);
        }
    }

    /* Handle flush if requested */
    if (flush != NO_FLUSH) {
        raop_buffer_flush(raop_rtp->buffer, flush);
        if (music) {
            raop_rtp->callbacks.music_flush(music);
        } else if (!raop_rtp->music_rate && raop_rtp->callbacks.audio_flush) {
            raop_rtp->callbacks.audio_flush(raop_rtp->callbacks.cls);
        }
    }

    if (metadata != NULL) {
        if (music && raop_rtp->callbacks.music_metadata) {
            raop_rtp->callbacks.music_metadata(music, metadata, (size_t)metadata_len);
        }
        if (raop_rtp->callbacks.audio_set_metadata) {
            raop_rtp->callbacks.audio_set_metadata(raop_rtp->callbacks.cls, metadata, metadata_len);
        }
        free(metadata);
        metadata = NULL;
    }

    if (coverart_changed) {
        if (music && raop_rtp->callbacks.music_coverart) {
            raop_rtp->callbacks.music_coverart(music, coverart, (size_t)coverart_len);
        }
        if (coverart && raop_rtp->callbacks.audio_set_coverart) {
            raop_rtp->callbacks.audio_set_coverart(raop_rtp->callbacks.cls, coverart, coverart_len);
        }
        free(coverart);
        coverart = NULL;
    }
    if (dacp_id && active_remote_header) {
        if (raop_rtp->callbacks.audio_remote_control_id) {
            raop_rtp->callbacks.audio_remote_control_id(raop_rtp->callbacks.cls, dacp_id, active_remote_header);
        }
        free(dacp_id);
        free(active_remote_header);
        dacp_id = NULL;
        active_remote_header = NULL;
    }

    if (progress_changed) {
        if (music && raop_rtp->callbacks.music_progress) {
            const uint32_t ticks[3] = { progress_start, progress_curr, progress_end };
            raop_rtp->callbacks.music_progress(music, ticks);
        }
        if (raop_rtp->callbacks.audio_set_progress) {
            raop_rtp->callbacks.audio_set_progress(raop_rtp->callbacks.cls, progress_start, progress_curr, progress_end);
        }
    }
    return 0;
}

void raop_rtp_sync_clock(raop_rtp_t *raop_rtp, uint32_t rtp_time, uint64_t ntp_time) {
    raop_rtp->sync_data_index = (raop_rtp->sync_data_index + 1) % RAOP_RTP_SYNC_DATA_COUNT;
    raop_rtp->sync_data[raop_rtp->sync_data_index].rtp_time = rtp_time;
    raop_rtp->sync_data[raop_rtp->sync_data_index].ntp_time = ntp_time;

    uint32_t valid_data_count = 0;
    valid_data_count = 0;
    int64_t total_offsets = 0;
    for (int i = 0; i < RAOP_RTP_SYNC_DATA_COUNT; ++i) {
        if (raop_rtp->sync_data[i].ntp_time == 0) continue;
        total_offsets += (int64_t) (((double) raop_rtp->sync_data[i].rtp_time) / raop_rtp->rtp_sync_scale) - raop_rtp->sync_data[i].ntp_time;
        valid_data_count++;
    }
    int64_t avg_offset = total_offsets / valid_data_count;
    int64_t correction = avg_offset - raop_rtp->rtp_sync_offset;
    raop_rtp->rtp_sync_offset = avg_offset;

    logger_log(raop_rtp->logger, LOGGER_DEBUG, "raop_rtp sync correction=%lld", correction);
}

uint64_t raop_rtp_convert_rtp_time(raop_rtp_t *raop_rtp, uint32_t rtp_time) {
    return (uint64_t) (((double) rtp_time) / raop_rtp->rtp_sync_scale) - raop_rtp->rtp_sync_offset;
}

/* The sender's schedule for classic music. False if the thread should end. */
static bool
raop_rtp_music_sync(raop_rtp_t *rtp, void *music, uint32_t rtp_time, uint64_t local_us)
{
    if (!music || !rtp->classic || !rtp->callbacks.music_clock || !rtp->ntp ||
        !raop_ntp_synced(rtp->ntp)) return true;
    /* The sender syncs right after a FLUSH was answered. Forget the old
     * schedule first, not the new one. */
    if (raop_rtp_process_events(rtp, music)) return false;
    /* The sender stamps a sync as it sends it. Otherwise its clock is not the
     * one it answers timing requests with. */
    int64_t ahead = (int64_t)(local_us - raop_ntp_get_local_time(rtp->ntp));
    struct timespec now;
    if (ahead > 1000000 || ahead < -1000000 || clock_gettime(CLOCK_MONOTONIC, &now)) return true;
    rtp->callbacks.music_clock(music, rtp_time,
        (int64_t)now.tv_sec*1000000000 + now.tv_nsec + ahead*1000);
    return true;
}

/* Both regular and retransmitted packets pass through the same decrypt and
 * sequence checks. Callbacks borrow the resulting payload until they return. */
static void
raop_rtp_receive_audio(raop_rtp_t *rtp, void *music, unsigned char *packet,
                       int length, unsigned *rejected)
{
    int timed = music && rtp->classic && rtp->callbacks.music_packet_at;
    int queued = -1;
    if (length >= 12) {
        uint32_t rtp_time = byteutils_get_int_be(packet, 4);
        queued = raop_buffer_enqueue(rtp->buffer, packet, length,
            timed ? rtp_time : raop_rtp_convert_rtp_time(rtp, rtp_time), 1);
    }
    rtp->packets++;
    if (!queued) rtp->repeats++;        /* a copy, or too late to use */
    if (queued < 0) {
        ++*rejected;
        if (*rejected == 1 || *rejected % 256 == 0)
            logger_log(rtp->logger, LOGGER_WARNING,
                       "raop_rtp dropped invalid audio packet (length=%d, rejected=%u)",
                       length, *rejected);
        return;
    }

    int no_resend = (rtp->control_rport == 0);
    void *payload;
    unsigned int size;
    uint64_t timestamp;
    while ((payload = raop_buffer_dequeue(rtp->buffer, &size, &timestamp, no_resend))) {
        if (timed && size) {
            rtp->callbacks.music_packet_at(music, payload, size, (uint32_t)timestamp);
        } else if (music && size) {
            rtp->callbacks.music_packet(music, payload, size);
        } else if (size && !rtp->music_rate && rtp->callbacks.audio_process) {
            aac_decode_struct aac_data;
            aac_data.data_len = size;
            aac_data.data = payload;
            aac_data.pts = timestamp;
            aac_data.format = rtp->live_format;
            aac_data.spf = rtp->live_spf;
            rtp->callbacks.audio_process(rtp->callbacks.cls, rtp->ntp, &aac_data);
        }
        free(payload);
    }
    if (!no_resend)
        raop_buffer_handle_resends(rtp->buffer, raop_rtp_resend_callback, rtp);
}

static THREAD_RETVAL
raop_rtp_thread_udp(void *arg)
{
    raop_rtp_t *raop_rtp = arg;
    unsigned char packet[RAOP_PACKET_LEN];
    int packetlen;
    struct sockaddr_storage saddr;
    socklen_t saddrlen;
    assert(raop_rtp);

    unsigned rejected = 0;
    void *music = NULL;
    raop_callbacks_t *cb = &raop_rtp->callbacks;
    if (raop_rtp->music_rate) {
        if (cb->music_open && cb->music_packet && cb->music_tick &&
            cb->music_flush && cb->music_close)
            music = cb->music_open(raop_rtp->music_codec, raop_rtp->music_rate,
                                   raop_rtp->music_spf, raop_rtp->music_bits);
        if (music && cb->music_bind_remote)
            cb->music_bind_remote(music, raop_rtp->music_remote);
        if (music && raop_rtp->classic && cb->music_reserve)
            cb->music_reserve(music, raop_rtp->music_rate * 7 / 2);   /* 2.25 s, and room for a late start */
        if (!music)
            logger_log(raop_rtp->logger, LOGGER_ERR,
                       "raop_rtp music output unavailable, dropping music");
    }

    while(1) {
        fd_set rfds;
        struct timeval tv;
        int nfds, ret;

        /* Check if we are still running and process callbacks */
        if (raop_rtp_process_events(raop_rtp, music)) {
            break;
        }

        /* Keep playout draining between packets, even when the sender pauses. */
        if (music) cb->music_tick(music);
        tv.tv_sec = 0;
        tv.tv_usec = music ? 2000 : 5000;

        /* Get the correct nfds value */
        nfds = raop_rtp->csock+1;
        if (raop_rtp->dsock >= nfds)
            nfds = raop_rtp->dsock+1;

        /* Set rfds and call select */
        FD_ZERO(&rfds);
        FD_SET(raop_rtp->csock, &rfds);
        FD_SET(raop_rtp->dsock, &rfds);

        ret = select(nfds, &rfds, NULL, NULL, &tv);
        if (ret == 0) {
            /* Timeout happened */
            continue;
        } else if (ret == -1) {
            if (errno == EINTR) continue;
            logger_log(raop_rtp->logger, LOGGER_ERR, "raop_rtp error in select");
            break;
        }

        if (FD_ISSET(raop_rtp->csock, &rfds)) {
            saddrlen = sizeof(saddr);
            packetlen = recvfrom(raop_rtp->csock, (char *)packet, sizeof(packet), 0,
                                 (struct sockaddr *)&saddr, &saddrlen);

            if (packetlen < 2) continue;
            memcpy(&raop_rtp->control_saddr, &saddr, saddrlen);
            raop_rtp->control_saddr_len = saddrlen;
            int type_c = packet[1] & ~0x80;
            logger_log(raop_rtp->logger, LOGGER_DEBUG, "raop_rtp type_c 0x%02x, packetlen = %d", type_c, packetlen);
            if (type_c == 0x56) {
                if (packetlen >= 4)
                    raop_rtp_receive_audio(raop_rtp, music, packet + 4, packetlen - 4, &rejected);
            } else if (type_c == 0x54 && packetlen >= 20) {
                // The unit for the rtp clock is 1 / sample rate = 1 / 44100
                uint32_t sync_rtp = byteutils_get_int_be(packet, 4) - RAOP_CLASSIC_LATENCY;
                uint64_t sync_ntp_raw = byteutils_get_long_be(packet, 8);
                uint64_t sync_ntp_remote = raop_ntp_timestamp_to_micro_seconds(sync_ntp_raw, true);
                uint64_t sync_ntp_local = raop_ntp_convert_remote_time(raop_rtp->ntp, sync_ntp_remote);
                // It's not clear what the additional rtp timestamp indicates
                uint32_t next_rtp = byteutils_get_int_be(packet, 16);
                logger_log(raop_rtp->logger, LOGGER_DEBUG, "raop_rtp sync: ntp=%llu, local ntp: %llu, rtp=%u, rtp_next=%u",
                           sync_ntp_remote, sync_ntp_local, sync_rtp, next_rtp);
                raop_rtp_sync_clock(raop_rtp, sync_rtp, sync_ntp_local);
                if (!raop_rtp_music_sync(raop_rtp, music, sync_rtp, sync_ntp_local)) break;
            } else {
                logger_log(raop_rtp->logger, LOGGER_DEBUG, "raop_rtp unknown packet");
            }
        }

        if (FD_ISSET(raop_rtp->dsock, &rfds)) {
            saddrlen = sizeof(saddr);
            packetlen = recvfrom(raop_rtp->dsock, (char *)packet, sizeof(packet), 0,
                                 (struct sockaddr *)&saddr, &saddrlen);
            if (packetlen >= 0)
                raop_rtp_receive_audio(raop_rtp, music, packet, packetlen, &rejected);
        }
    }

    if (music) cb->music_close(music);
    logger_log(raop_rtp->logger, LOGGER_INFO, "raop_rtp audio packets=%u repeats=%u rejected=%u lost=%u asked=%u",
               raop_rtp->packets, raop_rtp->repeats, rejected,
               raop_buffer_lost(raop_rtp->buffer), raop_rtp->control_seqnum);

    // Ensure running reflects the actual state
    MUTEX_LOCK(raop_rtp->run_mutex);
    raop_rtp->running = false;
    MUTEX_UNLOCK(raop_rtp->run_mutex);

    logger_log(raop_rtp->logger, LOGGER_DEBUG, "raop_rtp exiting thread");

    return 0;
}

void
raop_rtp_set_music_format(raop_rtp_t *rtp, unsigned rate, unsigned spf, unsigned bits,
                          struct music_remote *remote)
{
    assert(rtp);
    MUTEX_LOCK(rtp->run_mutex);
    if (rtp->joined && !rtp->running) {
        rtp->music_rate = rate && spf ? rate : 0;
        rtp->music_spf = rate && spf ? spf : 0;
        rtp->music_bits = bits;
        rtp->music_remote = remote;
        rtp->rtp_sync_scale = rtp->music_rate ? rate / 1000000.0 : RAOP_RTP_SAMPLE_RATE;
        rtp->live_format = LIVE_MIRROR;
        rtp->live_spf = 480;
        if (rtp->music_codec >= RAOP_MUSIC_LIVE) rtp->music_codec = 0;
    }
    MUTEX_UNLOCK(rtp->run_mutex);
}

/* Before starting: any format of live_format.h, to the music player or else
 * to audio_process, which mixes it into the mirrored picture. */
void
raop_rtp_set_live_format(raop_rtp_t *rtp, unsigned number, unsigned spf, struct music_remote *remote, int music)
{
    const live_format_t *f = live_format(number);
    assert(rtp && f);
    if (!spf) spf = f->spf ? f->spf : 352;
    raop_rtp_set_music_format(rtp, music ? f->rate : 0, music ? spf : 0, music ? f->bits : 0, remote);
    MUTEX_LOCK(rtp->run_mutex);
    if (rtp->joined && !rtp->running) {
        rtp->live_format = number;
        rtp->live_spf = spf;
        rtp->rtp_sync_scale = f->rate / 1000000.0;
        if (music) rtp->music_codec = RAOP_MUSIC_LIVE + (int)number;
    }
    MUTEX_UNLOCK(rtp->run_mutex);
}

/* Classic RAOP only, before starting: the ANNOUNCE codec and encryption. */
void
raop_rtp_set_classic_format(raop_rtp_t *rtp, int codec, int encrypted)
{
    assert(rtp);
    rtp->music_codec = codec;
    if (!encrypted) raop_buffer_set_clear(rtp->buffer);
}

// Start rtp service, three udp ports
void
raop_rtp_set_audio_chacha_key(raop_rtp_t *raop_rtp, const unsigned char key[32], const unsigned char *shared)
{
    assert(raop_rtp);
    raop_buffer_set_chacha(raop_rtp->buffer, key, shared);
}

void
raop_rtp_start_audio(raop_rtp_t *raop_rtp, int use_udp, unsigned short control_rport,
                     unsigned short *control_lport, unsigned short *data_lport)
{
    logger_log(raop_rtp->logger, LOGGER_INFO, "raop_rtp starting audio");
    int use_ipv6 = 0;

    assert(raop_rtp);

    MUTEX_LOCK(raop_rtp->run_mutex);
    if (raop_rtp->running || !raop_rtp->joined) {
        MUTEX_UNLOCK(raop_rtp->run_mutex);
        return;
    }

    /* Initialize ports and sockets */
    raop_rtp->control_rport = control_rport;
    /* Packets can go missing before the sender's first control message. Ask at
     * the port it named in SETUP; the thread then follows the real source. */
    raop_rtp->control_saddr_len = 0;
    if (control_rport) {
        raop_rtp->control_saddr = raop_rtp->remote_saddr;
        netaddr_set_port(&raop_rtp->control_saddr, control_rport);
        raop_rtp->control_saddr_len = raop_rtp->remote_saddr_len;
    }
    use_ipv6 = raop_rtp->remote_saddr.ss_family == AF_INET6;
    if (raop_rtp_init_sockets(raop_rtp, use_ipv6, use_udp) < 0) {
        logger_log(raop_rtp->logger, LOGGER_ERR, "raop_rtp initializing sockets failed");
        MUTEX_UNLOCK(raop_rtp->run_mutex);
        return;
    }
    if (control_lport) *control_lport = raop_rtp->control_lport;
    if (data_lport) *data_lport = raop_rtp->data_lport;
    /* Create the thread and initialize running values */
    raop_rtp->running = 1;
    raop_rtp->joined = 0;

    THREAD_CREATE(raop_rtp->thread, raop_rtp_thread_udp, raop_rtp);
    MUTEX_UNLOCK(raop_rtp->run_mutex);
}

void
raop_rtp_set_volume(raop_rtp_t *raop_rtp, float volume)
{
    assert(raop_rtp);

    if (volume > 0.0f) {
        volume = 0.0f;
    } else if (volume < -144.0f) {
        volume = -144.0f;
    }

    /* Set volume in thread instead */
    MUTEX_LOCK(raop_rtp->run_mutex);
    raop_rtp->volume = volume;
    raop_rtp->volume_changed = 1;
    MUTEX_UNLOCK(raop_rtp->run_mutex);
}

void
raop_rtp_set_metadata(raop_rtp_t *raop_rtp, const char *data, int datalen)
{
    unsigned char *metadata;

    assert(raop_rtp);

    if (datalen <= 0) {
        return;
    }
    metadata = malloc(datalen);
    assert(metadata);
    memcpy(metadata, data, datalen);

    /* Set metadata in thread instead */
    MUTEX_LOCK(raop_rtp->run_mutex);
    free(raop_rtp->metadata); /* Replace a pending update before the next RTP tick. */
    raop_rtp->metadata = metadata;
    raop_rtp->metadata_len = datalen;
    MUTEX_UNLOCK(raop_rtp->run_mutex);
}

void
raop_rtp_set_coverart(raop_rtp_t *raop_rtp, const char *data, int datalen)
{
    unsigned char *coverart = NULL;
    assert(raop_rtp);

    if (datalen < 0 || datalen > MAX_RTP_COVERART_SIZE || (datalen && !data))
        return;
    if (datalen) {
        coverart = malloc((size_t)datalen);
        if (!coverart) return;
        memcpy(coverart, data, (size_t)datalen);
    }

    /* Replace only pending data. The RTP thread owns anything already dequeued.
     * An explicit clear has no bytes, so it needs its own pending flag. */
    MUTEX_LOCK(raop_rtp->run_mutex);
    free(raop_rtp->coverart);
    raop_rtp->coverart = coverart;
    raop_rtp->coverart_len = datalen;
    raop_rtp->coverart_changed = 1;
    MUTEX_UNLOCK(raop_rtp->run_mutex);
}

void
raop_rtp_remote_control_id(raop_rtp_t *raop_rtp, const char *dacp_id, const char *active_remote_header)
{
    assert(raop_rtp);

    if (!dacp_id || !active_remote_header) {
        return;
    }

    /* Set dacp stuff in thread instead */
    MUTEX_LOCK(raop_rtp->run_mutex);
    raop_rtp->dacp_id = strdup(dacp_id);
    raop_rtp->active_remote_header = strdup(active_remote_header);
    MUTEX_UNLOCK(raop_rtp->run_mutex);
}

void
raop_rtp_set_progress(raop_rtp_t *raop_rtp, unsigned int start, unsigned int curr, unsigned int end)
{
    assert(raop_rtp);

    /* Set progress in thread instead */
    MUTEX_LOCK(raop_rtp->run_mutex);
    raop_rtp->progress_start = start;
    raop_rtp->progress_curr = curr;
    raop_rtp->progress_end = end;
    raop_rtp->progress_changed = 1;
    MUTEX_UNLOCK(raop_rtp->run_mutex);
}

void
raop_rtp_flush(raop_rtp_t *raop_rtp, int next_seq)
{
    assert(raop_rtp);

    /* Call flush in thread instead */
    MUTEX_LOCK(raop_rtp->run_mutex);
    raop_rtp->flush = next_seq;
    MUTEX_UNLOCK(raop_rtp->run_mutex);
}

void
raop_rtp_stop(raop_rtp_t *raop_rtp)
{
    assert(raop_rtp);

    /* A worker that exited on EOF still needs joining. */
    MUTEX_LOCK(raop_rtp->run_mutex);
    if (raop_rtp->joined) {
        MUTEX_UNLOCK(raop_rtp->run_mutex);
        return;
    }
    raop_rtp->running = 0;
    MUTEX_UNLOCK(raop_rtp->run_mutex);

    /* Join the thread */
    THREAD_JOIN(raop_rtp->thread);

    if (raop_rtp->csock != -1) closesocket(raop_rtp->csock);
    if (raop_rtp->dsock != -1) closesocket(raop_rtp->dsock);

    /* Flush buffer into initial state */
    raop_buffer_flush(raop_rtp->buffer, -1);

    /* Mark thread as joined */
    MUTEX_LOCK(raop_rtp->run_mutex);
    free(raop_rtp->coverart);
    raop_rtp->coverart = NULL;
    raop_rtp->coverart_len = 0;
    raop_rtp->coverart_changed = 0;
    raop_rtp->joined = 1;
    MUTEX_UNLOCK(raop_rtp->run_mutex);
}

int
raop_rtp_is_running(raop_rtp_t *raop_rtp)
{
    assert(raop_rtp);
    MUTEX_LOCK(raop_rtp->run_mutex);
    int running = raop_rtp->running;
    MUTEX_UNLOCK(raop_rtp->run_mutex);
    return running;
}

