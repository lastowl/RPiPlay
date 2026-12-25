/**
 *  Copyright (C) 2018  Juho Vähä-Herttua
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

/* This file should be only included from raop.c as it defines static handler
 * functions and depends on raop internals */

#include "dnssdint.h"
#include "audio_metadata.h"
#include "audio_volume.h"
#include "utils.h"
#include "tlv8.h"
#include "mfi_sap.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <plist/plist.h>
#include "queue_state.h"
#ifdef RPIPLAY_WEBOS
#include "perch.h"
#include "fcup.h"
#include "mirror_test.h"
#endif

typedef void (*raop_handler_t)(raop_conn_t *, http_request_t *,
                               http_response_t *, char **, int *);

/* An absent format on the original iPhone route means 16-bit ALAC.
 * Keep AAC-ELD mirroring on the video renderer. Never infer 24 bits from
 * the track description or an advertised capability mask. */
static unsigned
realtime_music_format(plist_t stream, unsigned *rate)
{
    const char *keys[] = {"ct", "sr", "spf", "audioFormat", "ss", "bitDepth"};
    uint64_t v[6] = {0};
    *rate = 0;
    for (unsigned i = 0; i < 6; i++) {
        plist_t n = plist_dict_get_item(stream, keys[i]);
        if (!n && i >= 3) continue;
        if (!n || !PLIST_IS_UINT(n)) return 0;
        plist_get_uint_val(n, &v[i]);
        if (!v[i]) return 0;
    }
    if (v[0] != 2 || (v[1] != 44100 && v[1] != 48000) || v[2] != 352) return 0;
    uint64_t base = v[1] == 44100 ? 1ULL << 18 : 1ULL << 20;
    unsigned bits = v[3] == (base << 1) || (!v[3] && (v[4] == 24 || v[5] == 24)) ? 24 : 16;
    if ((v[3] && v[3] != (bits == 24 ? base << 1 : base)) ||
        (v[4] && v[4] != bits) || (v[5] && v[5] != bits)) return 0;
    *rate = (unsigned)v[1];
    return bits;
}

/* Legacy and paired senders both use type 96. Select the renderer from
 * the stream description only after the corresponding session is ready.
 * Mirror AAC-ELD stays with the video renderer. */
static unsigned
select_realtime_music(raop_t *raop, int hap_shared_len, plist_t stream, unsigned *rate)
{
    *rate = 0;
    if (!raop->callbacks.music_open ||
        (hap_shared_len <= 0 && raop_get_mode(raop) == RAOP_MODE_AP2)) return 0;
    return realtime_music_format(stream, rate);
}

/* What a live stream may use. The TV decodes the whole table; elsewhere the
 * renderer has always been offered this set. */
static uint64_t
realtime_audio_formats(raop_t *raop)
{
    (void)raop;
#if (defined(RPIPLAY_WEBOS) || defined(RPIPLAY_AUDIO_ONLY)) && defined(RPIPLAY_WITH_ALAC)
    return live_format_mask();
#else
    return 0x3fffffc;
#endif
}

/* The described format, or NULL when there is no decoder for it. */
static const live_format_t *
realtime_audio_format(plist_t stream, unsigned *spf)
{
    static const char *const key[] = {"audioFormat", "ct", "sr", "spf", "ss", "bitDepth", "ch"};
    uint64_t v[7] = {0};
    for (unsigned i = 0; i < 7; i++) {
        plist_t n = plist_dict_get_item(stream, key[i]);
        if (n && PLIST_IS_UINT(n)) plist_get_uint_val(n, &v[i]);
    }
    const live_format_t *f = live_format_find(v[0], v[1], v[2], v[3], v[4] ? v[4] : v[5], v[6]);
    *spf = f ? (unsigned)v[3] : 0;
    return f;
}

/* The same identity in mDNS, /info and pairing. */
static const char *
raop_pi(raop_t *raop, char out[37])
{
    int length = 0;
    const char *hw_addr = raop->dnssd ? dnssd_get_hw_addr(raop->dnssd, &length) : NULL;
    return airplay_pi(out, hw_addr, length);
}

#ifndef RPIPLAY_AUDIO_ONLY
/* A picture on this connection, or one set up by the same request. */
static int
has_picture(raop_conn_t *conn, plist_t streams)
{
    if (conn->realtime_video) return 1;
    for (uint32_t i = 0; i < plist_array_get_size(streams); i++) {
        plist_t n = plist_dict_get_item(plist_array_get_item(streams, i), "type");
        uint64_t type = 0;
        if (n && PLIST_IS_UINT(n)) plist_get_uint_val(n, &type);
        if (type == 110) return 1;
    }
    return 0;
}
#endif

/* Registering just the music callbacks selects type 96 with NTP. */
static int
realtime_only(raop_t *raop)
{
    return raop->callbacks.music_open && !raop->callbacks.buffered_start;
}

static int
buffered_enabled(raop_conn_t *conn)
{
    return raop_get_mode(conn->raop) != RAOP_MODE_AP1 &&
           conn->raop->callbacks.buffered_start && conn->raop->callbacks.buffered_stop;
}

/* SETPEERS may precede stream setup. Hold the receiver's requested level
 * until type 103 starts. Keep the established TV control path for type 96
 * and mirroring. Never raise a playing stream's level on peer removal. */
static void
update_volume_route(raop_conn_t *conn)
{
    const raop_callbacks_t *cb = &conn->raop->callbacks;
    if (cb->buffered_device_volume && cb->audio_get_volume && cb->audio_set_volume) {
        /* A webOS endpoint has one physical volume control. Membership
         * changes alone must never move it or apply a second gain. */
        conn->group_volume = 0;
        conn->group_db = 0;
        return;
    }
    if (conn->buffered_session) {
        if (conn->group_peers) conn->group_volume = 1;
    } else {
        conn->group_volume = conn->group_peers && !conn->realtime_audio && !conn->realtime_video;
        if (!conn->group_volume) conn->group_db = 0;
    }
}

/* A sender can retry SETUP on the same control connection after its
 * previous worker has closed the output. Leave active streams alone. */
static int
buffered_route_available(raop_conn_t *conn)
{
    if (!conn->buffered_session) return 1;
    if (!buffered_session_can_replace(conn->buffered_session)) return 0;
    buffered_stop(conn);
    update_volume_route(conn);
    return 1;
}

/* Restrict additional passive clock sources to the local private /24
 * of this receiver. Never resolve hostnames or send traffic to them. */
static int
buffered_lan_peer(const unsigned char *local, const unsigned char *ip)
{
    return !memcmp(local, ip, 3) && ip[3] && ip[3] != 255 &&
           (ip[0] == 10 || (ip[0] == 172 && ip[1] >= 16 && ip[1] < 32) ||
            (ip[0] == 192 && ip[1] == 168) || (ip[0] == 169 && ip[1] == 254));
}

/* The same for one address of a group member. Returns 1 to use it, 0 to pass
 * over it, -1 to refuse the list. `known`: the sender's or this TV's own. */
static int
buffered_group_peer(raop_conn_t *conn, ptp_address_t *a, int *known)
{
    if (conn->locallen == 4) {
        /* Members that also have IPv6 are only followed over IPv4. */
        if (a->length != 4) return 0;
        if (!memcmp(a->bytes, conn->local, 4) || !memcmp(a->bytes, conn->remote, 4)) {
            *known = 1;
            return 0;
        }
        return buffered_lan_peer(conn->local, a->bytes) ? 1 : -1;
    }
    /* An IPv6 sender lists every address of each member, of both families,
     * and some may belong to other networks. Follow those within reach.
     * A link-local one is on the interface this connection uses. */
    int own = 0;
    netaddr_set_scope(a->bytes, a->length, netaddr_interface(conn->local, conn->locallen));
    if (a->length == conn->remotelen && !memcmp(a->bytes, conn->remote, a->length)) {
        *known = 1;
        return 0;
    }
    int near = netaddr_on_link(a->bytes, a->length, &own);
    if (own) *known = 1;
    if (a->length == 4 && !buffered_lan_peer(a->bytes, a->bytes)) return 0;
    return near && !own;
}

/* SETPEERS carries strings. SETPEERSX groups Addresses by endpoint.
 * ClockID and ClockPorts never override the time selected by the anchor.
 * See OwnTone src/outputs/airplay.c, payload_make_setpeersx. Parse
 * into temporary storage so a malformed update cannot erase a working
 * group. A valid empty array restores sender-only timing. */
static int
buffered_set_peers(raop_conn_t *conn, const char *body, int length, int extended)
{
    if (!conn->authenticated || !conn->hap_active || !conn->ptp || !buffered_enabled(conn) ||
        !conn->local || !conn->remote || conn->locallen != conn->remotelen ||
        (conn->locallen != 4 && conn->locallen != 16) ||
        !body || length < 40 || length > (extended ? 16384 : 4096) || memcmp(body, "bplist00", 8))
        return -1;

    plist_t peers = NULL;
    plist_from_bin(body, (uint32_t)length, &peers);
    if (!peers) return -1;
    ptp_address_t addresses[PTP_MAX_PEERS];
    int used = 0, result = -1;
    if (!PLIST_IS_ARRAY(peers)) goto done;
    uint32_t n = plist_array_get_size(peers);
    if (n > 64) goto done;
    unsigned total = 0;
    for (uint32_t i = 0; i < n; ++i) {
        plist_t entry = plist_array_get_item(peers,i);
        plist_t list = NULL;
        unsigned count = 1;
        if (extended) {
            if (!entry || !PLIST_IS_DICT(entry)) goto done;
            list = plist_dict_get_item(entry,"Addresses");
            if (!list || !PLIST_IS_ARRAY(list)) goto done;
            count = plist_array_get_size(list);
            if (!count || count > 16) goto done;
        }
        total += count;
        if (total > 128) goto done;
        int start = used, known = 0;
        for (unsigned k = 0; k < count; k++) {
            plist_t item = extended ? plist_array_get_item(list,k) : entry;
            if (!item || !PLIST_IS_STRING(item)) goto done;
            uint64_t size = 0;
            const char *text = plist_get_string_ptr(item,&size);
            if (!text || !size || size >= INET6_ADDRSTRLEN || strlen(text) != size) goto done;
            /* A zone names an interface of the sender, not one of ours. */
            char plain[INET6_ADDRSTRLEN];
            strcpy(plain, text);
            if (conn->locallen == 16) plain[strcspn(plain,"%")] = 0;
            ptp_address_t a = {{0}, 0};
            if (strchr(plain,'%') || !(a.length = netaddr_parse(plain,a.bytes))) goto done;
            int use = buffered_group_peer(conn, &a, &known);
            if (use < 0) goto done;
            if (!use) continue;
            int j = 0;
            while (j < used && memcmp(&addresses[j], &a, sizeof(a))) ++j;
            if (j != used) continue;
            if (used == PTP_MAX_PEERS) goto done;
            addresses[used++] = a;
        }
        /* Additional interfaces of the sender or this TV aren't speakers. */
        if (known) used = start;
    }
    ptp_set_peers(conn->ptp, addresses, (size_t)used);
    conn->group_peers = used;
    update_volume_route(conn);
    result = used;
done:
    plist_free(peers);
    return result;
}

/* AAC-LC 5.1 and 5.1.2, as format numbers. A Mac that sends surround picks
 * 5.1.2 for Atmos if it is offered, but the AAC encoder in macOS 27.3.1 refuses
 * that layout and Music then sends nothing. So accept it, but never offer it. */
#define SURROUND_51     (1ULL << 39)
#define SURROUND_512    (1ULL << 40)

/* A temporary receiver can isolate type 103 ALAC negotiation. Never
 * invent new decoder capabilities or restrict the type 96 fallback. */
static uint64_t
buffered_offer_mask(const raop_callbacks_t *cb)
{
    uint64_t alac = cb->buffered_formats & (15ULL << 18);
    const char *only = getenv("RPIPLAY_BUFFERED_ALAC_ONLY");
    return alac && only && !strcmp(only, "1") ? alac : cb->buffered_formats;
}

static void
buffered_add_formats(raop_conn_t *conn, plist_t formats)
{
    uint64_t mask = buffered_offer_mask(&conn->raop->callbacks);
    int offer_buffered = buffered_enabled(conn) && mask;
    if (!offer_buffered && !realtime_only(conn->raop)) return;

    if (conn->raop->callbacks.music_open) {
        /* Real-time stereo ALAC plus the existing 44.1 kHz AAC-ELD mirror. */
        plist_t realtime = plist_new_dict();
        plist_dict_set_item(realtime, "type", plist_new_uint(96));
        plist_dict_set_item(realtime, "audioInputFormats", plist_new_uint(0));
        plist_dict_set_item(realtime, "audioOutputFormats",
                            plist_new_uint(realtime_audio_formats(conn->raop)));
        plist_array_append_item(formats, realtime);
    }
    if (!offer_buffered) return;
    plist_t format = plist_new_dict();
    plist_dict_set_item(format, "type", plist_new_uint(103));
    plist_dict_set_item(format, "audioInputFormats", plist_new_uint(0));
    plist_dict_set_item(format, "audioOutputFormats", plist_new_uint(mask & ~SURROUND_512));
    plist_array_append_item(formats, format);
}

/* Per-stream offers as licensed receivers send them. macOS 27.3 ignores the
 * type 103 mask in audioFormats but follows this, and then sends 48 kHz AAC.
 * Sonos lists format numbers ("ext", the default); HomePod is reported to send
 * bit masks ("int"). RPIPLAY_STREAM_FORMATS=0 leaves the key out. */
static void
offer_stream_formats(raop_conn_t *conn, plist_t info)
{
    const char *how = getenv("RPIPLAY_STREAM_FORMATS");
    uint64_t mask = buffered_offer_mask(&conn->raop->callbacks) &
                    ((63ULL << 18) | SURROUND_51);
    if (!how) how = "ext";
    if (!strcmp(how, "0") || !buffered_enabled(conn) || !mask) return;
    static const char *const key[] = {"bufferStream", "audioStream"};
    plist_t d = plist_new_dict();
    int ext = !strcmp(how, "ext");
    for (unsigned i = 0; i < 2; i++) {
        plist_t v = ext ? plist_new_array() : plist_new_uint(mask);
        for (unsigned n = 0; ext && n < 64; n++)
            if (mask >> n & 1) plist_array_append_item(v, plist_new_uint(n));
        plist_dict_set_item(d, key[i], v);
    }
    plist_dict_set_item(info, ext ? "supportedAudioFormatsExtended" : "supportedFormats", d);
}

/* HAP peers normally negotiate PTP before sending a separate stream SETUP.
 * Use the control socket's endpoints, never addresses supplied in the plist.
 * Return true when the buffered receiver should report timingPort = 0. */
static int
setup_buffered_ptp(raop_conn_t *conn, plist_t request, plist_t response)
{
    if (realtime_only(conn->raop)) return 0;
    plist_t protocol = plist_dict_get_item(request, "timingProtocol");
    plist_t peer = plist_dict_get_item(request, "timingPeerInfo");
    if (protocol) {
        if (!PLIST_IS_STRING(protocol)) return 0;
        char *name = NULL;
        plist_get_string_val(protocol, &name);
        int ptp = name && !strcmp(name, "PTP");
        if (name) plist_mem_free(name);
        if (!ptp) return 0;
    } else if (!PLIST_IS_DICT(peer)) {
        return 0;
    }

    if (!conn->remote || (conn->remotelen != 4 && conn->remotelen != 16)) return 0;
    char address[NETADDR_TEXT];
    if (!conn->ptp) {
        netaddr_text(conn->remote, conn->remotelen, address);
        unsigned delay_ns = conn->hap_active && conn->authenticated &&
            conn->rtt_observations >= 3 ? conn->min_rtt_us * 500u : 0;
#ifdef RPIPLAY_MUSIC_TEST
        if (getenv("RPIPLAY_PTP_RTT"))
            fprintf(stderr,"ptp: RTT observations=%u min_us=%u\n",conn->rtt_observations,conn->min_rtt_us);
#endif
        conn->ptp = ptp_start(conn->raop->logger, address, delay_ns);
    }
    const unsigned char *local = conn->local;
    if (!conn->ptp || !buffered_enabled(conn) || conn->locallen != conn->remotelen || !local ||
        (conn->locallen == 4 ? !local[0] || local[0] >= 224 : local[0] == 0xff)) return 0;

    if (PLIST_IS_DICT(peer)) {
        netaddr_plain_text(local, conn->locallen, address);
        plist_t info = plist_new_dict();
        plist_t addresses = plist_new_array();
        plist_array_append_item(addresses, plist_new_string(address));
        plist_dict_set_item(info, "Addresses", addresses);
        plist_dict_set_item(info, "ID", plist_new_string(address));
        plist_dict_set_item(response, "timingPeerInfo", info);
    }
    return 1;
}

typedef struct { int width, height, fps, overscanned, hevc; } display_offer_t;

static display_offer_t display_offer(void) {
    display_offer_t d = {1920, 1080, 60, 1, 0};
#ifdef RPIPLAY_WEBOS
    mirror_profile_refresh();
    enum mirror_probe probe=mirror_profile();
    if (probe==MIRROR_UHD30 || probe==MIRROR_UHD60 || probe==MIRROR_HEVC60 || probe==MIRROR_QHD60) {
        if (probe==MIRROR_UHD30) d.fps=30;
        else if (probe==MIRROR_HEVC60) d.fps=mirror_profile_fps();
        d.width=probe==MIRROR_QHD60 ? 2560 : 3840;
        int profile_width=probe==MIRROR_HEVC60 ? mirror_profile_width() : 0;
        if (profile_width) {
            d.width=profile_width;
            d.overscanned=0;
        }
        d.height=d.width*9/16;
    }
    d.hevc=mirror_hevc_enabled();
#endif
    return d;
}

static unsigned display_key(const display_offer_t *d) {
    return (unsigned)(d->width << 16 | d->hevc << 15 | d->height << 1 | d->overscanned) ^ (unsigned)d->fps << 24 ^ 1u << 31;
}

static plist_t display_plist(const display_offer_t *offer) {
    plist_t displays_node = plist_new_array();
    plist_t displays_0_node = plist_new_dict();
    plist_t displays_0_uuid_node = plist_new_string("e0ff8a27-6738-3d56-8a16-cc53aacee925");
    plist_t displays_0_width_physical_node = plist_new_uint(0);
    plist_t displays_0_height_physical_node = plist_new_uint(0);
    plist_t displays_0_width_node = plist_new_uint(offer->width);
    plist_t displays_0_height_node = plist_new_uint(offer->height);
    plist_t displays_0_width_pixels_node = plist_new_uint(offer->width);
    plist_t displays_0_height_pixels_node = plist_new_uint(offer->height);
    plist_t displays_0_rotation_node = plist_new_bool(0);
    plist_t displays_0_refresh_rate_node = plist_new_real(1.0 / offer->fps);
    plist_t displays_0_max_fps_node = plist_new_uint(offer->fps);
    plist_t displays_0_overscanned_node = plist_new_bool(offer->overscanned);
    plist_t displays_0_features = plist_new_uint(14);

    plist_dict_set_item(displays_0_node, "uuid", displays_0_uuid_node);
    plist_dict_set_item(displays_0_node, "widthPhysical", displays_0_width_physical_node);
    plist_dict_set_item(displays_0_node, "heightPhysical", displays_0_height_physical_node);
    plist_dict_set_item(displays_0_node, "width", displays_0_width_node);
    plist_dict_set_item(displays_0_node, "height", displays_0_height_node);
    plist_dict_set_item(displays_0_node, "widthPixels", displays_0_width_pixels_node);
    plist_dict_set_item(displays_0_node, "heightPixels", displays_0_height_pixels_node);
    plist_dict_set_item(displays_0_node, "rotation", displays_0_rotation_node);
    plist_dict_set_item(displays_0_node, "refreshRate", displays_0_refresh_rate_node);
    plist_dict_set_item(displays_0_node, "maxFPS", displays_0_max_fps_node);
    plist_dict_set_item(displays_0_node, "overscanned", displays_0_overscanned_node);
    plist_dict_set_item(displays_0_node, "features", displays_0_features);
    plist_array_append_item(displays_node, displays_0_node);
    return displays_node;
}

static plist_t
info_plist(raop_conn_t *conn)
{
    assert(conn->raop->dnssd);

    int airplay_txt_len = 0;
    const char *airplay_txt = dnssd_get_airplay_txt(conn->raop->dnssd, &airplay_txt_len);

    int name_len = 0;
    const char *name = dnssd_get_name(conn->raop->dnssd, &name_len);

    int hw_addr_raw_len = 0;
    const char *hw_addr_raw = dnssd_get_hw_addr(conn->raop->dnssd, &hw_addr_raw_len);

    char *hw_addr = calloc(1, 3 * hw_addr_raw_len);
    int hw_addr_len = utils_hwaddr_airplay(hw_addr, 3 * hw_addr_raw_len, hw_addr_raw, hw_addr_raw_len);

    /* Use the same receiver identity as raop_set_dnssd(), including when
     * the service loads a persistent device identity at startup. */
    unsigned char public_key[ED25519_KEY_SIZE];
    pairing_get_public_key(conn->raop->pairing, public_key);

    plist_t r_node = plist_new_dict();

    plist_t txt_airplay_node = plist_new_data(airplay_txt, airplay_txt_len);
    plist_dict_set_item(r_node, "txtAirPlay", txt_airplay_node);

    unsigned long long info_features = raop_get_features(conn->raop);
    if (tv_video_profile())
        info_features &= ~(1ULL << 51);  /* mDNS says video/MFi; /info asks for non-MFi pairing */
    plist_t features_node = plist_new_uint(info_features);
    plist_dict_set_item(r_node, "features", features_node);

    plist_t name_node = plist_new_string(name);
    plist_dict_set_item(r_node, "name", name_node);

    /* A sender may pick anything listed, so list what can be played. */
    uint64_t live_formats = realtime_audio_formats(conn->raop);
    plist_t audio_formats_node = plist_new_array();
    plist_t audio_format_0_node = plist_new_dict();
    plist_t audio_format_0_type_node = plist_new_uint(100);
    plist_t audio_format_0_audio_input_formats_node = plist_new_uint(live_formats);
    plist_t audio_format_0_audio_output_formats_node = plist_new_uint(live_formats);
    plist_dict_set_item(audio_format_0_node, "type", audio_format_0_type_node);
    plist_dict_set_item(audio_format_0_node, "audioInputFormats", audio_format_0_audio_input_formats_node);
    plist_dict_set_item(audio_format_0_node, "audioOutputFormats", audio_format_0_audio_output_formats_node);
    plist_array_append_item(audio_formats_node, audio_format_0_node);
    plist_t audio_format_1_node = plist_new_dict();
    plist_t audio_format_1_type_node = plist_new_uint(101);
    plist_t audio_format_1_audio_input_formats_node = plist_new_uint(live_formats);
    plist_t audio_format_1_audio_output_formats_node = plist_new_uint(live_formats);
    plist_dict_set_item(audio_format_1_node, "type", audio_format_1_type_node);
    plist_dict_set_item(audio_format_1_node, "audioInputFormats", audio_format_1_audio_input_formats_node);
    plist_dict_set_item(audio_format_1_node, "audioOutputFormats", audio_format_1_audio_output_formats_node);
    plist_array_append_item(audio_formats_node, audio_format_1_node);
    buffered_add_formats(conn, audio_formats_node);
    plist_dict_set_item(r_node, "audioFormats", audio_formats_node);
    offer_stream_formats(conn, r_node);

    char pi[37];
    plist_t pi_node = plist_new_string(raop_pi(conn->raop, pi));
    plist_dict_set_item(r_node, "pi", pi_node);

    plist_t vv_node = plist_new_uint(strtol(AIRPLAY_VV, NULL, 10));
    plist_dict_set_item(r_node, "vv", vv_node);

    /* statusFlags: bit2 audio-cable, bit6 supports-from-cloud, bit9
     * ONE_TIME_PAIRING_REQUIRED (0x200). Add bit3 PIN_REQUIRED /
     * bit7 PASSWORD_REQUIRED from the access mode. */
    unsigned status_flags = 68 | 0x200;
    if (tv_video_profile() && conn->raop->access != RAOP_ACCESS_OPEN)
        status_flags |= 0x400;
    if (conn->raop->access == RAOP_ACCESS_PIN_ALWAYS ||
        (conn->raop->access == RAOP_ACCESS_PIN && conn->raop->mode == RAOP_MODE_AP1))
        status_flags |= 0x8;      /* PIN_REQUIRED: every time, see access_flags */
    else if (conn->raop->access == RAOP_ACCESS_PASSWORD)
        status_flags |= 0x80;     /* PASSWORD_REQUIRED */
    plist_t status_flags_node = plist_new_uint(status_flags);
    plist_dict_set_item(r_node, "statusFlags", status_flags_node);

    plist_t keep_alive_low_power_node = plist_new_bool(1);
    plist_dict_set_item(r_node, "keepAliveLowPower", keep_alive_low_power_node);

    plist_t source_version_node = plist_new_string(raop_get_srcvers(conn->raop));
    plist_dict_set_item(r_node, "sourceVersion", source_version_node);

    plist_dict_set_item(r_node, "sdk", plist_new_string(AIRPLAY_SDK));
    plist_dict_set_item(r_node, "build", plist_new_string(AIRPLAY_BUILD));
    plist_dict_set_item(r_node, "firmwareBuildDate", plist_new_string(AIRPLAY_FW_DATE));
    plist_dict_set_item(r_node, "protocolVersion", plist_new_string("1.1"));
    plist_dict_set_item(r_node, "manufacturer", plist_new_string(AIRPLAY_MANUFACTURER));
    plist_dict_set_item(r_node, "serialNumber", plist_new_string(hw_addr));
    plist_dict_set_item(r_node, "volumeControlType", plist_new_uint(1));
    plist_dict_set_item(r_node, "nameIsFactoryDefault", plist_new_bool(0));
    {
        plist_t os_info = plist_new_dict();
        plist_dict_set_item(os_info, "osName", plist_new_string(AIRPLAY_OSNAME));
        plist_dict_set_item(os_info, "osVersion", plist_new_string(AIRPLAY_OSVERS));
        plist_dict_set_item(r_node, "OSInfo", os_info);
    }

    plist_t pk_node = plist_new_data((const char *)public_key, sizeof(public_key));
    plist_dict_set_item(r_node, "pk", pk_node);

    plist_t keep_alive_send_stats_as_body_node = plist_new_bool(1);
    plist_dict_set_item(r_node, "keepAliveSendStatsAsBody", keep_alive_send_stats_as_body_node);

    plist_t device_id_node = plist_new_string(hw_addr);
    plist_dict_set_item(r_node, "deviceID", device_id_node);

    /* Zero for both stream types, as always. The true value is the audio output
     * delay, which nobody has measured with a microphone, and a sender may
     * shift its picture by whatever stands here. */
    plist_t audio_latencies_node = plist_new_array();
    plist_t audio_latencies_0_node = plist_new_dict();
    plist_t audio_latencies_0_output_latency_micros_node = plist_new_uint(0);
    plist_t audio_latencies_0_type_node = plist_new_uint(100);
    plist_t audio_latencies_0_audio_type_node = plist_new_string("default");
    plist_t audio_latencies_0_input_latency_micros_node = plist_new_uint(0);
    plist_dict_set_item(audio_latencies_0_node, "outputLatencyMicros", audio_latencies_0_output_latency_micros_node);
    plist_dict_set_item(audio_latencies_0_node, "type", audio_latencies_0_type_node);
    plist_dict_set_item(audio_latencies_0_node, "audioType", audio_latencies_0_audio_type_node);
    plist_dict_set_item(audio_latencies_0_node, "inputLatencyMicros", audio_latencies_0_input_latency_micros_node);
    plist_array_append_item(audio_latencies_node, audio_latencies_0_node);
    plist_t audio_latencies_1_node = plist_new_dict();
    plist_t audio_latencies_1_output_latency_micros_node = plist_new_uint(0);
    plist_t audio_latencies_1_type_node = plist_new_uint(101);
    plist_t audio_latencies_1_audio_type_node = plist_new_string("default");
    plist_t audio_latencies_1_input_latency_micros_node = plist_new_uint(0);
    plist_dict_set_item(audio_latencies_1_node, "outputLatencyMicros", audio_latencies_1_output_latency_micros_node);
    plist_dict_set_item(audio_latencies_1_node, "type", audio_latencies_1_type_node);
    plist_dict_set_item(audio_latencies_1_node, "audioType", audio_latencies_1_audio_type_node);
    plist_dict_set_item(audio_latencies_1_node, "inputLatencyMicros", audio_latencies_1_input_latency_micros_node);
    plist_array_append_item(audio_latencies_node, audio_latencies_1_node);
    plist_dict_set_item(r_node, "audioLatencies", audio_latencies_node);

    plist_t model_node = plist_new_string(raop_get_model(conn->raop));
    plist_dict_set_item(r_node, "model", model_node);

    plist_t mac_address_node = plist_new_string(hw_addr);
    plist_dict_set_item(r_node, "macAddress", mac_address_node);

#ifndef RPIPLAY_AUDIO_ONLY
    /* Video/HTTP playback capabilities (as reported by the LG receiver).
     * App-driven AirPlay video senders check these before handing over an
     * HLS URL with POST /play. */
    plist_t playback_caps_node = plist_new_dict();
    plist_dict_set_item(playback_caps_node, "fairPlayCDMPluginVersion", plist_new_string("0.0"));
    plist_dict_set_item(playback_caps_node, "fairPlayLibVersion", plist_new_string("0.0"));
    plist_dict_set_item(playback_caps_node, "hlsJSVersion", plist_new_string("4.1.12"));
    plist_dict_set_item(playback_caps_node, "supportsFPSSecureStop", plist_new_bool(1));
    plist_dict_set_item(playback_caps_node, "webAppVersion", plist_new_string("19.81.10"));
    plist_dict_set_item(r_node, "playbackCapabilities", playback_caps_node);

    display_offer_t offer = display_offer();
    conn->display_sent = display_key(&offer);
    logger_log(conn->raop->logger, LOGGER_INFO, "Mirror advertised %dx%d at %d overscanned=%d",
               offer.width, offer.height, offer.fps, offer.overscanned);
    plist_dict_set_item(r_node, "displays", display_plist(&offer));
#endif

    free(hw_addr);
    return r_node;
}

static void
raop_handler_info(raop_conn_t *conn,
                  http_request_t *request, http_response_t *response,
                  char **response_data, int *response_datalen)
{
    plist_t r_node = info_plist(conn);
    plist_to_bin(r_node, response_data, (uint32_t *) response_datalen);
    logger_log(conn->raop->logger, LOGGER_DEBUG, "INFO len = %d", *response_datalen);
    http_response_add_header(response, "Content-Type", "application/x-apple-binary-plist");
    plist_free(r_node);
}

/* HTTP GET /server-info: the capability document an AirPlay video sender
 * reads before POST /play. Mirrors the fields UxPlay returns. */
static void
raop_handler_server_info(raop_conn_t *conn,
                         http_request_t *request, http_response_t *response,
                         char **response_data, int *response_datalen)
{
    raop_t *raop = conn->raop;
    int hw_addr_raw_len = 0;
    const char *hw_addr_raw = dnssd_get_hw_addr(raop->dnssd, &hw_addr_raw_len);
    char *hw_addr = calloc(1, 3 * hw_addr_raw_len);
    utils_hwaddr_airplay(hw_addr, 3 * hw_addr_raw_len, hw_addr_raw, hw_addr_raw_len);

    plist_t r_node = plist_new_dict();
#ifdef RPIPLAY_AUDIO_ONLY
    plist_dict_set_item(r_node, "features", plist_new_uint(raop_get_features(raop)));
#else
    /* bits 0-6 and 9: video, photo, FairPlay video, video volume, HLS,
     * slideshow, audio */
    plist_dict_set_item(r_node, "features", plist_new_uint(0x27F));
#endif
    plist_dict_set_item(r_node, "macAddress", plist_new_string(hw_addr));
    plist_dict_set_item(r_node, "deviceid", plist_new_string(hw_addr));
    plist_dict_set_item(r_node, "model", plist_new_string(raop_get_model(conn->raop)));
    plist_dict_set_item(r_node, "osBuildVersion", plist_new_string(AIRPLAY_OSBUILD));
    plist_dict_set_item(r_node, "protovers", plist_new_string("1.0"));
    plist_dict_set_item(r_node, "srcvers", plist_new_string(raop_get_srcvers(conn->raop)));
    plist_dict_set_item(r_node, "vv", plist_new_uint(strtol(AIRPLAY_VV, NULL, 10)));
    plist_to_xml(r_node, response_data, (uint32_t *) response_datalen);
    plist_free(r_node);
    http_response_add_header(response, "Content-Type", "text/x-apple-plist+xml");
    free(hw_addr);
}

/* --- Pairing with a code or password (iOS "pair-setup-pin", SRP-6a).
 * Ported from UxPlay's raop_handlers.h (GPL-3.0, F. Duncanh), which built it
 * on the csrp library (lib/srp.c). Flow, with pw=true advertised:
 *   sf 0x8c: POST /pair-pin-start -> the receiver shows a code
 *   sf 0x84: the device asks its user for the password instead
 *   POST /pair-setup-pin x3: SRP with that code as the secret, then the
 *   device and receiver swap long-term ed25519 keys (encrypted)
 *   POST /pair-verify: as usual. A device that paired before goes straight
 *   here; it is let in if its key is in the paired-devices list. */

static void
raop_handler_pairpinstart(raop_conn_t *conn,
                          http_request_t *request, http_response_t *response,
                          char **response_data, int *response_datalen)
{
    raop_t *raop = conn->raop;
    if (raop->access == RAOP_ACCESS_PASSWORD) {
        /* iOS sends this before it asks its user for the password, and gives
         * up on an error. There is nothing to show. */
        logger_log(raop->logger, LOGGER_INFO, "AirPlay access: device will ask for the password");
        return;
    }
    if (raop->access != RAOP_ACCESS_PIN && raop->access != RAOP_ACCESS_PIN_ALWAYS) {
        http_response_set_status(response, "RTSP/1.0", 404, "Not Found");
        return;
    }
    logger_log(raop->logger, LOGGER_INFO, "AirPlay access: device asked for a code");
    show_new_code(raop);
}

static void
raop_handler_pairsetup_pin(raop_conn_t *conn,
                           http_request_t *request, http_response_t *response,
                           char **response_data, int *response_datalen)
{
    raop_t *raop = conn->raop;
    const char *request_data = NULL;
    int request_datalen = 0;
    const char *ctype = http_request_get_header(request, "Content-Type");
    plist_t req_root_node = NULL;

    if (raop->access == RAOP_ACCESS_OPEN) {
        http_response_set_status(response, "RTSP/1.0", 404, "Not Found");
        return;
    }
    request_data = http_request_get_data(request, &request_datalen);
    if (request_datalen <= 0 || !ctype || !strstr(ctype, "apple-binary-plist")) {
        logger_log(raop->logger, LOGGER_ERR, "pair-setup-pin: no plist from the device");
        goto authentication_failed;
    }
    plist_from_bin(request_data, request_datalen, &req_root_node);
    if (!req_root_node) goto authentication_failed;
    plist_t req_method_node = plist_dict_get_item(req_root_node, "method");
    plist_t req_user_node = plist_dict_get_item(req_root_node, "user");
    plist_t req_pk_node = plist_dict_get_item(req_root_node, "pk");
    plist_t req_proof_node = plist_dict_get_item(req_root_node, "proof");
    plist_t req_epk_node = plist_dict_get_item(req_root_node, "epk");
    plist_t req_authtag_node = plist_dict_get_item(req_root_node, "authTag");

    if (PLIST_IS_STRING(req_method_node) && PLIST_IS_STRING(req_user_node)) {
        /* step 1: the device names itself; answer with the SRP salt and B */
        const char *salt = NULL;
        char secret[64] = { 0 };
        char *pk = NULL;
        int len_pk = 0, len_salt = 0;
        char *method = NULL;
        char *user = NULL;
        plist_get_string_val(req_method_node, &method);
        int is_pin = method && !strcmp(method, "pin");
        plist_mem_free(method);
        if (!is_pin) {
            logger_log(raop->logger, LOGGER_ERR, "pair-setup-pin: unknown method");
            plist_free(req_root_node);
            goto authentication_failed;
        }
        MUTEX_LOCK(raop->auth_mutex);
        memcpy(secret, raop->password, sizeof(secret) - 1);
        MUTEX_UNLOCK(raop->auth_mutex);
        if (!secret[0]) {
            /* code modes: no code on screen (no /pair-pin-start yet) */
            logger_log(raop->logger, LOGGER_INFO, "AirPlay access: pairing without a code on screen");
            plist_free(req_root_node);
            goto authentication_failed;
        }
        plist_get_string_val(req_user_node, &user);
        int ret = srp_new_user(conn->pairing, raop->pairing, (const char *) user,
                               (const char *) secret, &salt, &len_salt, &pk, &len_pk);
        memset(secret, 0, sizeof(secret));
        plist_mem_free(user);
        plist_free(req_root_node);
        if (ret < 0) {
            logger_log(raop->logger, LOGGER_ERR, "pair-setup-pin: SRP setup failed (%d)", ret);
            goto authentication_failed;
        }
        plist_t res_root_node = plist_new_dict();
        plist_dict_set_item(res_root_node, "pk", plist_new_data(pk, len_pk));
        plist_dict_set_item(res_root_node, "salt", plist_new_data(salt, len_salt));
        free(pk);
        plist_to_bin(res_root_node, response_data, (uint32_t *) response_datalen);
        plist_free(res_root_node);
        http_response_add_header(response, "Content-Type", "application/x-apple-binary-plist");
        return;
    } else if (PLIST_IS_DATA(req_pk_node) && PLIST_IS_DATA(req_proof_node)) {
        /* step 2: the device proves it knows the code */
        char *client_pk = NULL;
        char *client_proof = NULL;
        unsigned char proof[SRP_PROOF_SIZE] = { 0 };
        uint64_t client_pk_len = 0;
        uint64_t client_proof_len = 0;
        unsigned wait = 0;
        int ret = -1;
        plist_get_data_val(req_pk_node, &client_pk, &client_pk_len);
        plist_get_data_val(req_proof_node, &client_proof, &client_proof_len);
        if (client_proof_len == SRP_PROOF_SIZE && client_pk_len > 0 && client_pk_len < 4096 &&
            !(wait = code_guess(conn))) {
            memcpy(proof, client_proof, sizeof(proof));
            ret = srp_validate_proof(conn->pairing, raop->pairing, (const unsigned char *) client_pk,
                                     (int) client_pk_len, proof, (int) sizeof(proof));
        }
        plist_mem_free(client_proof);
        plist_mem_free(client_pk);
        plist_free(req_root_node);
        if (wait) {
            refuse_guess(conn, response, wait);
            return;
        }
        if (ret < 0) {
            code_wrong(raop);
            goto authentication_failed;
        }
        code_right(conn);
        plist_t res_root_node = plist_new_dict();
        plist_dict_set_item(res_root_node, "proof", plist_new_data((const char *) proof, SRP_PROOF_SIZE));
        plist_to_bin(res_root_node, response_data, (uint32_t *) response_datalen);
        plist_free(res_root_node);
        http_response_add_header(response, "Content-Type", "application/x-apple-binary-plist");
        return;
    } else if (PLIST_IS_DATA(req_epk_node) && PLIST_IS_DATA(req_authtag_node)) {
        /* step 3: swap long-term keys, encrypted with the SRP session key */
        char *client_epk = NULL;
        char *client_authtag = NULL;
        uint64_t client_epk_len = 0;
        uint64_t client_authtag_len = 0;
        unsigned char epk[ED25519_KEY_SIZE];
        unsigned char authtag[GCM_AUTHTAG_SIZE];
        int ret = -1;
        plist_get_data_val(req_epk_node, &client_epk, &client_epk_len);
        plist_get_data_val(req_authtag_node, &client_authtag, &client_authtag_len);
        if (client_epk_len == ED25519_KEY_SIZE && client_authtag_len == GCM_AUTHTAG_SIZE) {
            memcpy(epk, client_epk, ED25519_KEY_SIZE);
            memcpy(authtag, client_authtag, GCM_AUTHTAG_SIZE);
            ret = srp_confirm_pair_setup(conn->pairing, raop->pairing, epk, authtag);
        }
        plist_mem_free(client_authtag);
        plist_mem_free(client_epk);
        plist_free(req_root_node);
        if (ret < 0) {
            logger_log(raop->logger, LOGGER_ERR, "pair-setup-pin: key exchange failed");
            goto authentication_failed;
        }
        pairing_session_set_setup_status(conn->pairing);
        conn->pin_paired = 1;
        char *device_id = NULL;
        char *client_pk64 = NULL;
        get_pairing_session_client_data(conn->pairing, &device_id, &client_pk64);
        registry_add(raop, client_pk64, device_id);
        free(client_pk64);
        logger_log(raop->logger, LOGGER_INFO, "AirPlay access: device paired");
        hide_code(raop);
        plist_t res_root_node = plist_new_dict();
        plist_dict_set_item(res_root_node, "epk", plist_new_data((const char *) epk, ED25519_KEY_SIZE));
        plist_dict_set_item(res_root_node, "authTag", plist_new_data((const char *) authtag, GCM_AUTHTAG_SIZE));
        plist_to_bin(res_root_node, response_data, (uint32_t *) response_datalen);
        plist_free(res_root_node);
        http_response_add_header(response, "Content-Type", "application/x-apple-binary-plist");
        return;
    }
    plist_free(req_root_node);
 authentication_failed:
    http_response_set_status(response, "RTSP/1.0", 470, "Client Authentication Failure");
}

static hap_pairing_t *
conn_hap_pairing(raop_conn_t *conn) {
    if (!conn->hap) {
        char pi[37];
        conn->hap = hap_pairing_init(conn->raop->pairing, raop_pi(conn->raop, pi));
        if (conn->raop->access == RAOP_ACCESS_PIN_ALWAYS || conn->raop->access == RAOP_ACCESS_PASSWORD)
            hap_pairing_session_only(conn->hap);
    }
    return conn->hap;
}

static void
raop_handler_pairsetup(raop_conn_t *conn,
                       http_request_t *request, http_response_t *response,
                       char **response_data, int *response_datalen)
{
    unsigned char public_key[ED25519_KEY_SIZE];
    const char *data;
    int datalen;

    /* AirPlay 2: HomeKit TLV8 Pair Setup (M1-M6). iOS uses this instead of
     * /pair-setup-pin once the receiver advertises HAP pairing features. */
    {
        const char *ctype = http_request_get_header(request, "Content-Type");
        data = http_request_get_data(request, &datalen);
        if ((ctype && strstr(ctype, "tlv8")) || datalen != 32) {
            unsigned char outbuf[1600];
            size_t outlen = 0;
            char pin[64];
            int pinlen = 0;

            if (!conn_hap_pairing(conn)) {
                http_response_set_status(response, "RTSP/1.0", 500, "Internal Error");
                return;
            }
            MUTEX_LOCK(conn->raop->auth_mutex);
            snprintf(pin, sizeof(pin), "%s", conn->raop->password);
            MUTEX_UNLOCK(conn->raop->auth_mutex);
            pinlen = (int) strlen(pin);
            uint8_t st = 0;
            {
                int stf = 0;
                if (tlv8_get((const uint8_t *) data, datalen, 6 /* STATE */, &st, 1, &stf) > 0) {
                    uint8_t pf[80]; int pflen = 0, pff = 0;
                    if (tlv8_get((const uint8_t *) data, datalen, 4 /* PROOF */, pf, sizeof(pf), &pflen) > 0)
                        logger_log(conn->raop->logger, LOGGER_INFO,
                                   "HAP pair-setup proof length=%d", pflen);
                    uint8_t method = 0, flags = 0;
                    int f = 0;
                    logger_log(conn->raop->logger, LOGGER_INFO, "HAP pair-setup request state=%d", st);
                    if (tlv8_get((const uint8_t *) data, datalen, 0 /* METHOD */, &method, 1, &f) > 0)
                        logger_log(conn->raop->logger, LOGGER_INFO, "HAP pair-setup method=%u", method);
                    if (tlv8_get((const uint8_t *) data, datalen, 19 /* FLAGS */, &flags, 1, &f) > 0)
                        logger_log(conn->raop->logger, LOGGER_INFO, "HAP pair-setup flags=0x%02x", flags);
                }
            }
            int require_pin = conn->raop->access == RAOP_ACCESS_OPEN ? 0 :
                              conn->raop->access == RAOP_ACCESS_PASSWORD ? 2 : 1;
            logger_log(conn->raop->logger, LOGGER_INFO,
                       "HAP pair-setup: access=%d pinlen=%d require_pin=%d",
                       conn->raop->access, pinlen, require_pin);
            /* X-Apple-HKP: 2/3 = normal pairing with the on-screen code,
             * 4 = transient pairing with the fixed code 3939 (see the LG
             * receiver's _requestProcessPairSetupCoreUtils). */
            const char *hkp_hdr = http_request_get_header(request, "X-Apple-HKP");
            int hkp = hkp_hdr ? atoi(hkp_hdr) : 0;
            int force_transient = (hkp == 4);
            logger_log(conn->raop->logger, LOGGER_INFO,
                       "HAP pair-setup X-Apple-HKP=%s", hkp_hdr ? hkp_hdr : "(none)");
            if (force_transient && !require_pin) {
                snprintf(pin, sizeof(pin), "3939");
                pinlen = 4;
            }
            /* M3 carries the proof; the fixed 3939 of open access is no secret */
            int guess = require_pin && st == 3;
            unsigned wait = guess ? code_guess(conn) : 0;
            if (wait) {
                logger_log(conn->raop->logger, LOGGER_INFO,
                           "AirPlay access: too many wrong tries, %u s to wait", wait);
                hap_pairing_backoff(4, wait, outbuf, sizeof(outbuf), &outlen);
                if ((*response_data = malloc(outlen))) {
                    memcpy(*response_data, outbuf, outlen);
                    *response_datalen = (int) outlen;
                }
                http_response_add_header(response, "Content-Type", "application/pairing+tlv8");
                return;
            }
            int hs = hap_pairing_setup((hap_pairing_t *) conn->hap, pin, pinlen, require_pin,
                                       force_transient,
                                       (const unsigned char *) data, datalen,
                                       outbuf, sizeof(outbuf), &outlen);
            if (hs != 0 || outlen == 0) {
                logger_log(conn->raop->logger, LOGGER_ERR,
                           "HAP pair-setup failed (%d, outlen=%zu, transient=%d)",
                           hs, outlen, hap_pairing_is_transient((hap_pairing_t *) conn->hap));
                if (guess) code_wrong(conn->raop);
                http_response_set_status(response, "RTSP/1.0", 470, "Client Authentication Failure");
                return;
            }
            if (guess) code_right(conn);
            logger_log(conn->raop->logger, LOGGER_INFO,
                       "HAP pair-setup ok (%zu bytes, transient=%d)",
                       outlen, hap_pairing_is_transient((hap_pairing_t *) conn->hap));
            {
                unsigned char sh[64];
                int shl = hap_pairing_get_shared((hap_pairing_t *) conn->hap, sh, sizeof(sh));
                if (shl > 0) {
                    logger_log(conn->raop->logger, LOGGER_INFO,
                               "HAP transient pair-setup complete (%d-byte key)", shl);
                    conn->hap_pending = 1;
                    conn->authenticated = 1;   /* SRP with the PIN authenticated this device */
                    conn->pin_paired = 1;
                    hide_code(conn->raop);     /* drop the on-screen code overlay */
                }
            }
            *response_data = malloc(outlen);
            if (*response_data) {
                memcpy(*response_data, outbuf, outlen);
                *response_datalen = (int) outlen;
            }
            http_response_add_header(response, "Content-Type", "application/pairing+tlv8");
            return;
        }
    }

    if (datalen != 32) {
        logger_log(conn->raop->logger, LOGGER_ERR, "Invalid pair-setup data");
        return;
    }
    /* code modes: pairing without the code would get round it */
    if (conn->raop->access == RAOP_ACCESS_PIN || conn->raop->access == RAOP_ACCESS_PIN_ALWAYS) {
        logger_log(conn->raop->logger, LOGGER_INFO, "AirPlay access: pairing without a code refused");
        http_response_set_status(response, "RTSP/1.0", 470, "Connection Authorization Required");
        return;
    }

    pairing_get_public_key(conn->raop->pairing, public_key);
    pairing_session_set_setup_status(conn->pairing);

    *response_data = malloc(sizeof(public_key));
    if (*response_data) {
        http_response_add_header(response, "Content-Type", "application/octet-stream");
        memcpy(*response_data, public_key, sizeof(public_key));
        *response_datalen = sizeof(public_key);
    }
}

static void
raop_handler_pairverify(raop_conn_t *conn,
                        http_request_t *request, http_response_t *response,
                        char **response_data, int *response_datalen)
{
    raop_t *raop = conn->raop;
    int check_registry = 0;

    /* AirPlay 2: HomeKit TLV8 Pair Verify (M1-M4). Establishes the encrypted
     * control-channel session; the shared secret also keys the DataStream. */
    {
        const char *ctype = http_request_get_header(request, "Content-Type");
        const unsigned char *data2;
        int datalen2;
        data2 = (const unsigned char *) http_request_get_data(request, &datalen2);
        if ((ctype && strstr(ctype, "tlv8")) ||
            (datalen2 >= 1 && data2[0] != 0 && data2[0] != 1)) {
            unsigned char outbuf[1024], shared[64];
            size_t outlen = 0;
            int sharedlen;

            if (!conn_hap_pairing(conn)) {
                http_response_set_status(response, "RTSP/1.0", 500, "Internal Error");
                return;
            }
            if (hap_pairing_verify((hap_pairing_t *) conn->hap, data2, datalen2,
                                   outbuf, sizeof(outbuf), &outlen) != 0 || outlen == 0) {
                http_response_set_status(response, "RTSP/1.0", 470, "Client Authentication Failure");
                return;
            }
            sharedlen = hap_pairing_get_shared((hap_pairing_t *) conn->hap, shared, sizeof(shared));
            if (sharedlen > 0) {
                logger_log(raop->logger, LOGGER_INFO, "HAP pair-verify complete (%d-byte shared key)", sharedlen);
                conn->hap_pending = 1;
                conn->authenticated = 1;
                conn->pin_paired = 1;
                hide_code(raop);
            }
            *response_data = malloc(outlen);
            if (*response_data) {
                memcpy(*response_data, outbuf, outlen);
                *response_datalen = (int) outlen;
            }
            http_response_add_header(response, "Content-Type", "application/pairing+tlv8");
            return;
        }
    }
    if (pairing_session_check_handshake_status(conn->pairing)) {
        /* no pair-setup on this connection: a device that paired before */
        if (raop->access == RAOP_ACCESS_OPEN) {
            return;
        }
        pairing_session_set_setup_status(conn->pairing);
        check_registry = 1;
    }
    unsigned char public_key[X25519_KEY_SIZE];
    unsigned char signature[PAIRING_SIG_SIZE];
    const unsigned char *data;
    int datalen;

    data = (unsigned char *) http_request_get_data(request, &datalen);
    if (datalen < 4) {
        logger_log(conn->raop->logger, LOGGER_ERR, "Invalid pair-verify data");
        return;
    }
    switch (data[0]) {
        case 1:
            if (datalen != 4 + X25519_KEY_SIZE + X25519_KEY_SIZE) {
                logger_log(conn->raop->logger, LOGGER_ERR, "Invalid pair-verify data");
                return;
            }
            /* We can fall through these errors, the result will just be garbage... */
            if (pairing_session_handshake(conn->pairing, data + 4, data + 4 + X25519_KEY_SIZE)) {
                logger_log(conn->raop->logger, LOGGER_ERR, "Error initializing pair-verify handshake");
            }
            if (pairing_session_get_public_key(conn->pairing, public_key)) {
                logger_log(conn->raop->logger, LOGGER_ERR, "Error getting ECDH public key");
            }
            if (pairing_session_get_signature(conn->pairing, signature)) {
                logger_log(conn->raop->logger, LOGGER_ERR, "Error getting ED25519 signature");
            }
            if (check_registry) {
                char *pk64 = NULL;
                ed25519_pk_to_base64(data + 4 + X25519_KEY_SIZE, &pk64);
                int known = pk64 && registry_has(raop, pk64);
                free(pk64);
                if (!known && raop->access == RAOP_ACCESS_PASSWORD) {
                    /* not refused: the password is asked for at SETUP */
                    logger_log(raop->logger, LOGGER_INFO, "AirPlay access: unpaired device, password needed");
                } else if (!known) {
                    logger_log(raop->logger, LOGGER_INFO, "AirPlay access: device not paired (or forgotten)");
                    http_response_set_status(response, "RTSP/1.0", 470, "Connection Authorization Required");
                    return;
                }
                if (known) {
                    logger_log(raop->logger, LOGGER_INFO, "AirPlay access: paired device");
                    conn->pin_paired = 1;
                }
            }
            *response_data = malloc(sizeof(public_key) + sizeof(signature));
            if (*response_data) {
                http_response_add_header(response, "Content-Type", "application/octet-stream");
                memcpy(*response_data, public_key, sizeof(public_key));
                memcpy(*response_data + sizeof(public_key), signature, sizeof(signature));
                *response_datalen = sizeof(public_key) + sizeof(signature);
            }
            break;
        case 0:
            if (datalen != 4 + PAIRING_SIG_SIZE) {
                logger_log(conn->raop->logger, LOGGER_ERR, "Invalid pair-verify data");
                return;
            }

            if (pairing_session_finish(conn->pairing, data + 4)) {
                logger_log(conn->raop->logger, LOGGER_ERR, "Incorrect pair-verify signature");
                http_response_set_disconnect(response, 1);
                return;
            }
            /* the device proved it holds the key it paired with */
            if (conn->pin_paired) {
                conn->authenticated = 1;
            }
            http_response_add_header(response, "Content-Type", "application/octet-stream");
            break;
    }
}

static void
raop_handler_fpsetup(raop_conn_t *conn,
                     http_request_t *request, http_response_t *response,
                     char **response_data, int *response_datalen)
{
    int length = 0;
    const unsigned char *data = (const unsigned char *)http_request_get_data(request, &length);
    int version = -1, status = 400;
    const char *reason = "Bad Request";
    unsigned char *reply = NULL;
    int size, result;

    /* Only interpret the version-specific fields for a supported exchange.
     * An unsupported request used to fall through to the default empty 200. */
    if (!data || length < 12 || memcmp(data, "FPLY", 4)) goto rejected;
    version = data[4];
    if (version != 3 && !(version == 2 && conn->raop->classic_audio)) {
        status = 501;
        reason = "Not Implemented";
        goto rejected;
    }
    if ((length != 16 && length != 164) ||
        data[5] != 1 || data[6] != (length == 16 ? 1 : 3) ||
        data[7] || data[8] || data[9] || data[10] || data[11] != length - 12)
        goto rejected;

    size = length == 16 ? 142 : 32;
    reply = malloc(size);
    if (!reply) {
        status = 500;
        reason = "Internal Server Error";
        goto rejected;
    }
    result = length == 16 ? fairplay_setup(conn->fairplay, data, reply)
                          : fairplay_handshake(conn->fairplay, data, reply);
    if (result == FAIRPLAY_OUT_OF_SEQUENCE) {
        status = 455;
        reason = "Method Not Valid in This State";
        goto rejected;
    }
    if (result == FAIRPLAY_INTERNAL) {
        status = 500;
        reason = "Internal Server Error";
        goto rejected;
    }
    if (result) goto rejected;

    *response_data = (char *)reply;
    *response_datalen = size;
    http_response_add_header(response, "Content-Type", "application/octet-stream");
    logger_log(conn->raop->logger, LOGGER_INFO, "fp-setup version=%d bytes=%d status=200", version, length);
    return;

rejected:
    free(reply);
    fairplay_reset(conn->fairplay);
    http_response_set_status(response, "RTSP/1.0", status, reason);
    http_response_add_header(response, "Content-Length", "0");
    logger_log(conn->raop->logger, LOGGER_WARNING, "fp-setup version=%d bytes=%d status=%d",
               version, length, status);
}

/* --- MFi-SAP protected-audio entitlement (/auth-setup) ---
 * Requires a user-supplied licensed MFi identity (RPIPLAY_MFI_SAP_DIR in
 * the server); without it senders never get here because feature bit 51
 * stays clear. See lib/mfi_sap.h for the exchange format. */
static void
raop_handler_authsetup(raop_conn_t *conn,
                       http_request_t *request, http_response_t *response,
                       char **response_data, int *response_datalen)
{
    int length = 0;
    const unsigned char *data = (const unsigned char *)http_request_get_data(request, &length);
    unsigned char *reply = malloc(8192);
    size_t n = reply ? mfi_sap_handle(data, length, reply, 8192) : 0;

    if (!n) {
        int enabled = mfi_sap_enabled();
        free(reply);
        http_response_set_status(response, "RTSP/1.0", enabled ? 400 : 503,
                                 enabled ? "Bad Request" : "Service Unavailable");
        http_response_add_header(response, "Content-Length", "0");
        logger_log(conn->raop->logger, LOGGER_WARNING,
                   "auth-setup bytes=%d status=%d", length, enabled ? 400 : 503);
        return;
    }
    *response_data = (char *)reply;
    *response_datalen = (int)n;
    http_response_add_header(response, "Content-Type", "application/octet-stream");
    logger_log(conn->raop->logger, LOGGER_INFO, "auth-setup bytes=%d reply=%zu status=200",
               length, n);
}

static void
raop_handler_options(raop_conn_t *conn,
                     http_request_t *request, http_response_t *response,
                     char **response_data, int *response_datalen)
{
    http_response_add_header(response, "Public", conn->raop->classic_audio ?
        "ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, TEARDOWN, OPTIONS, GET_PARAMETER, SET_PARAMETER" :
        "SETUP, RECORD, PAUSE, FLUSH, TEARDOWN, OPTIONS, GET_PARAMETER, SET_PARAMETER");
}

/* --- HAP pairing management (/pair-add, /pair-remove, /pair-list) --- */

static int
pairing_management_allowed(raop_conn_t *conn, http_response_t *response) {
    if (!conn->hap_active || !conn->authenticated || !conn->hap ||
        hap_pairing_is_transient(conn->hap) || conn->raop->access == RAOP_ACCESS_PIN_ALWAYS ||
        conn->raop->access == RAOP_ACCESS_PASSWORD) {
        http_response_set_status(response, "RTSP/1.0", 403, "Forbidden");
        return 0;
    }
    return 1;
}

static void
tlv_reply(http_response_t *response, char **response_data, int *response_datalen,
          const uint8_t *buf, size_t len) {
    *response_data = malloc(len);
    if (*response_data) {
        memcpy(*response_data, buf, len);
        *response_datalen = (int) len;
        http_response_add_header(response, "Content-Type", "application/pairing+tlv8");
    }
}

static void
raop_handler_pairadd(raop_conn_t *conn,
                     http_request_t *request, http_response_t *response,
                     char **response_data, int *response_datalen) {
    int dlen = 0, idl, pkl, fl = 0;
    const unsigned char *data = (const unsigned char *) http_request_get_data(request, &dlen);
    uint8_t id[128], pk[32], out[16];
    size_t off;
    if (!pairing_management_allowed(conn, response)) return;
    hap_pairing_t *h = conn->hap;
    if (!h || !data || dlen <= 0) {
        http_response_set_status(response, "RTSP/1.0", 400, "Bad Request");
        return;
    }
    idl = tlv8_get(data, dlen, 1 /* IDENTIFIER */, id, sizeof(id), &fl);
    pkl = tlv8_get(data, dlen, 3 /* PUBLIC KEY */, pk, sizeof(pk), &fl);
    if (idl <= 0 || pkl != 32) {
        http_response_set_status(response, "RTSP/1.0", 400, "Bad Request");
        return;
    }
    if (hap_pairing_add(h, id, idl, pk) != 0) {
        http_response_set_status(response, "RTSP/1.0", 500, "Internal Error");
        return;
    }
    off = tlv8_add_u8(out, sizeof(out), 0, 6 /* STATE */, 2);
    logger_log(conn->raop->logger, LOGGER_INFO, "HAP /pair-add: pairing added");
    tlv_reply(response, response_data, response_datalen, out, off);
}

static void
raop_handler_pairremove(raop_conn_t *conn,
                        http_request_t *request, http_response_t *response,
                        char **response_data, int *response_datalen) {
    int dlen = 0, idl, fl = 0;
    const unsigned char *data = (const unsigned char *) http_request_get_data(request, &dlen);
    uint8_t id[128], out[16];
    size_t off;
    if (!pairing_management_allowed(conn, response)) return;
    hap_pairing_t *h = conn->hap;
    if (!h || !data || dlen <= 0) {
        http_response_set_status(response, "RTSP/1.0", 400, "Bad Request");
        return;
    }
    idl = tlv8_get(data, dlen, 1 /* IDENTIFIER */, id, sizeof(id), &fl);
    if (idl <= 0) {
        http_response_set_status(response, "RTSP/1.0", 400, "Bad Request");
        return;
    }
    if (hap_pairing_remove(h, id, idl) != 0) {
        http_response_set_status(response, "RTSP/1.0", 400, "Bad Request");
        return;
    }
    off = tlv8_add_u8(out, sizeof(out), 0, 6 /* STATE */, 2);
    logger_log(conn->raop->logger, LOGGER_INFO, "HAP /pair-remove: pairing removed");
    tlv_reply(response, response_data, response_datalen, out, off);
}

static void
raop_handler_pairlist(raop_conn_t *conn,
                      http_request_t *request, http_response_t *response,
                      char **response_data, int *response_datalen) {
    uint8_t out[2048];
    size_t outlen = 0;
    if (!pairing_management_allowed(conn, response)) return;
    hap_pairing_t *h = conn->hap;
    if (!h || hap_pairing_list(h, out, sizeof(out), &outlen) != 0) {
        http_response_set_status(response, "RTSP/1.0", 500, "Internal Error");
        return;
    }
    logger_log(conn->raop->logger, LOGGER_INFO, "HAP /pair-list: %zu bytes", outlen);
    tlv_reply(response, response_data, response_datalen, out, outlen);
}

/* --- classic RAOP audio: ANNOUNCE (SDP), then SETUP with a Transport header --- */

/* Hybrid takes a classic session from a sender that asks for one, but does
 * not invite it: Mac Music would otherwise leave the AirPlay 2 route. So no
 * port 5000, no FairPlay version 2 and no ANNOUNCE in OPTIONS there. */
static int
classic_accepts(raop_t *raop)
{
    return raop->classic_audio ||
        (raop->mode == RAOP_MODE_HYBRID && raop->access == RAOP_ACCESS_OPEN &&
         raop->callbacks.music_open);
}

static void
classic_reject(raop_conn_t *conn, http_response_t *response, const char *step,
               int status, const char *reason)
{
    logger_log(conn->raop->logger, LOGGER_WARNING, "[classic] %s status=%d", step, status);
    http_response_set_status(response, "RTSP/1.0", status, reason);
}

static void
raop_handler_announce(raop_conn_t *conn,
                      http_request_t *request, http_response_t *response,
                      char **response_data, int *response_datalen)
{
    int length = 0;
    const char *data = http_request_get_data(request, &length);
    const char *type = http_request_get_header(request, "Content-Type");

    if (!classic_accepts(conn->raop)) {
        classic_reject(conn, response, "ANNOUNCE", 501, "Not Implemented");
        return;
    }
    if (!type || strcmp(type, "application/sdp")) {
        classic_reject(conn, response, "ANNOUNCE", 415, "Unsupported Media Type");
        return;
    }
    if (conn->raop_rtp || conn->raop_ntp || conn->raop_rtp_mirror || conn->buffered_session) {
        classic_reject(conn, response, "ANNOUNCE", 455, "Method Not Valid in This State");
        return;
    }
    classic_stop(conn);     /* a repeated ANNOUNCE replaces the previous one */
    int ret = raop_classic_parse_sdp(data, length, &conn->classic_audio);
    if (ret) {
        classic_reject(conn, response, "ANNOUNCE", ret == RAOP_CLASSIC_UNSUPPORTED ? 415 : 400,
                       ret == RAOP_CLASSIC_UNSUPPORTED ? "Unsupported Media Type" : "Bad Request");
        return;
    }
    if (conn->classic_audio.encrypted &&
        fairplay_decrypt(conn->fairplay, conn->classic_audio.ekey, conn->classic_key)) {
        OPENSSL_cleanse(conn->classic_key, sizeof(conn->classic_key));
        OPENSSL_cleanse(&conn->classic_audio, sizeof(conn->classic_audio));
        fairplay_reset(conn->fairplay);
        classic_reject(conn, response, "ANNOUNCE key", 455, "Method Not Valid in This State");
        return;
    }
    conn->classic_announced = 1;
    logger_log(conn->raop->logger, LOGGER_INFO, "[classic] ANNOUNCE %s encrypted=%d rate=%u bits=%u spf=%u",
               conn->classic_audio.codec == RAOP_MUSIC_PCM ? "PCM" :
               conn->classic_audio.codec == RAOP_MUSIC_AAC ? "AAC" : "ALAC",
               conn->classic_audio.encrypted,
               conn->classic_audio.rate, conn->classic_audio.bits, conn->classic_audio.spf);
}

static void
raop_handler_setup_classic(raop_conn_t *conn,
                           http_request_t *request, http_response_t *response,
                           char **response_data, int *response_datalen)
{
    raop_t *raop = conn->raop;
    unsigned short remote_control = 0, remote_timing = 0, control = 0, data = 0, timing = 0;
    int ret = raop_classic_parse_transport(http_request_get_header(request, "Transport"),
                                           &remote_control, &remote_timing);
    if (ret) {
        classic_reject(conn, response, "SETUP", ret == RAOP_CLASSIC_UNSUPPORTED ? 461 : 400,
                       ret == RAOP_CLASSIC_UNSUPPORTED ? "Unsupported Transport" : "Bad Request");
        return;
    }
    if (conn->raop_rtp || conn->raop_ntp) {
        classic_reject(conn, response, "SETUP", 455, "Method Not Valid in This State");
        return;
    }

    conn->raop_ntp = raop_ntp_init(raop->logger, conn->remote, conn->remotelen, remote_timing);
    if (conn->raop_ntp) raop_ntp_start(conn->raop_ntp, &timing);
    if (timing)
        conn->raop_rtp = raop_rtp_init(raop->logger, &raop->callbacks, conn->raop_ntp,
                                       conn->remote, conn->remotelen, conn->classic_key,
                                       conn->classic_audio.iv, NULL);
    if (conn->raop_rtp) {
        const char *dacp_id = http_request_get_header(request, "DACP-ID");
        const char *active = http_request_get_header(request, "Active-Remote");
        music_remote_t *remote = NULL;
#ifdef RPIPLAY_DACP
        if (raop->callbacks.music_bind_remote) music_dacp_headers(&conn->dacp, dacp_id, active);
        if (conn->remotelen == conn->locallen)
            remote = music_dacp_start(&conn->dacp, conn->local, conn->remote, conn->locallen);
#endif
        if (raop->callbacks.audio_remote_control_id && dacp_id && active)
            raop_rtp_remote_control_id(conn->raop_rtp, dacp_id, active);
        raop_rtp_set_classic_format(conn->raop_rtp, conn->classic_audio.codec,
                                    conn->classic_audio.encrypted);
        raop_rtp_set_music_format(conn->raop_rtp, conn->classic_audio.rate,
                                  conn->classic_audio.spf, conn->classic_audio.bits, remote);
        conn_takeover(conn);
        raop_rtp_start_audio(conn->raop_rtp, 1, remote_control, &control, &data);
    }
    if (!control || !data) {
        classic_stop(conn);
#ifdef RPIPLAY_DACP
        music_dacp_stop(&conn->dacp);
#endif
        classic_reject(conn, response, "SETUP", 500, "Internal Server Error");
        return;
    }
    conn->realtime_audio = 1;
    update_volume_route(conn);

    char transport[128];
    snprintf(transport, sizeof(transport),
             "RTP/AVP/UDP;unicast;mode=record;server_port=%hu;control_port=%hu;timing_port=%hu",
             data, control, timing);
    http_response_add_header(response, "Transport", transport);
    http_response_add_header(response, "Session", "1");
    logger_log(raop->logger, LOGGER_INFO, "[classic] SETUP status=200");
}

static void
raop_handler_setup(raop_conn_t *conn,
                   http_request_t *request, http_response_t *response,
                   char **response_data, int *response_datalen)
{
    unsigned short remote_cport = 0;

    const char *transport;
    int use_udp;
    const char *dacp_id;
    const char *active_remote_header;

    const char *data;
    int data_len;
    unsigned char hap_shared[64];
    int hap_shared_len = -1;

    data = http_request_get_data(request, &data_len);

    dacp_id = http_request_get_header(request, "DACP-ID");
    active_remote_header = http_request_get_header(request, "Active-Remote");
#ifdef RPIPLAY_DACP
    /* A sender may supply the pair only on the initial timing SETUP. */
    if (conn->raop->callbacks.music_bind_remote)
        music_dacp_headers(&conn->dacp, dacp_id, active_remote_header);
#endif

    /* Availability alone is useful for playback tests. Never log the
     * session control credentials or queue them without a consumer. */
    logger_log(conn->raop->logger, LOGGER_INFO, "SETUP remote headers present=%d",
               !!(dacp_id && *dacp_id && active_remote_header && *active_remote_header));
    if (conn->raop->callbacks.audio_remote_control_id && conn->raop_rtp &&
        dacp_id && active_remote_header)
        raop_rtp_remote_control_id(conn->raop_rtp, dacp_id, active_remote_header);

    transport = http_request_get_header(request, "Transport");
    if (transport) {
        logger_log(conn->raop->logger, LOGGER_DEBUG, "Transport: %s", transport);
        use_udp = strncmp(transport, "RTP/AVP/TCP", 11);
    } else {
        logger_log(conn->raop->logger, LOGGER_DEBUG, "Transport: null");
        use_udp = 0;
    }

    // Parsing bplist
    plist_t req_root_node = NULL;
    plist_from_bin(data, data_len, &req_root_node);
    plist_t req_streams_node = plist_dict_get_item(req_root_node, "streams");
    plist_t req_eiv_node = plist_dict_get_item(req_root_node, "eiv");
    plist_t req_ekey_node = plist_dict_get_item(req_root_node, "ekey");

    plist_t device = plist_dict_get_item(req_root_node, "deviceID");
    if (device && PLIST_IS_STRING(device))
        snprintf(conn->sender.device, sizeof(conn->sender.device), "%s", plist_get_string_ptr(device, NULL));

    if (conn->hap)
        hap_shared_len = hap_pairing_get_shared((hap_pairing_t *) conn->hap, hap_shared, sizeof(hap_shared));

    // For the response
    plist_t res_root_node = plist_new_dict();

    if (req_eiv_node || req_ekey_node) {
        // The first SETUP call that initializes keys and timing

        unsigned char aesiv[16];
        unsigned char aeskey[16];
        logger_log(conn->raop->logger, LOGGER_DEBUG, "SETUP 1");

        // First setup
        uint64_t eiv_len = 0, ekey_len = 0;
        const char *eiv = PLIST_IS_DATA(req_eiv_node) ? plist_get_data_ptr(req_eiv_node, &eiv_len) : NULL;
        const char *ekey = PLIST_IS_DATA(req_ekey_node) ? plist_get_data_ptr(req_ekey_node, &ekey_len) : NULL;
        int valid = eiv && eiv_len == sizeof(aesiv) && ekey && ekey_len == 72;
        if (!valid || fairplay_decrypt(conn->fairplay, (const unsigned char *)ekey, aeskey)) {
            /* Never start clocks or media workers after a failed negotiation. */
            http_response_set_status(response, "RTSP/1.0", valid ? 455 : 400,
                                     valid ? "Method Not Valid in This State" : "Bad Request");
            fairplay_reset(conn->fairplay);
            plist_free(req_root_node);
            plist_free(res_root_node);
            return;
        }
        memcpy(aesiv, eiv, sizeof(aesiv));
        unsigned char ecdh_secret[X25519_KEY_SIZE];
        pairing_get_ecdh_secret_key(conn->pairing, ecdh_secret);

        // Time port
        uint64_t timing_rport;
        plist_t time_note = plist_dict_get_item(req_root_node, "timingPort");
        plist_get_uint_val(time_note, &timing_rport);
        logger_log(conn->raop->logger, LOGGER_DEBUG, "timing_rport = %llu", timing_rport);

        unsigned short timing_lport;
        conn->raop_ntp = raop_ntp_init(conn->raop->logger, conn->remote, conn->remotelen, timing_rport);
        raop_ntp_start(conn->raop_ntp, &timing_lport);

        conn->raop_rtp = raop_rtp_init(conn->raop->logger, &conn->raop->callbacks, conn->raop_ntp, conn->remote, conn->remotelen, aeskey, aesiv, ecdh_secret);
        conn->raop_rtp_mirror = raop_rtp_mirror_init(conn->raop->logger, &conn->raop->callbacks, conn->raop_ntp, conn->remote, conn->remotelen, aeskey, ecdh_secret);

        plist_t res_event_port_node = plist_new_uint(conn->raop->port);
        plist_t res_timing_port_node = plist_new_uint(timing_lport);
        plist_dict_set_item(res_root_node, "timingPort", res_timing_port_node);
        plist_dict_set_item(res_root_node, "eventPort", res_event_port_node);

        logger_log(conn->raop->logger, LOGGER_DEBUG, "eport = %d, tport = %d", conn->raop->port, timing_lport);
    } else if (hap_shared_len > 0) {
        /* The request can contain stream keys. Log only negotiated properties. */
        int buffered_ptp = setup_buffered_ptp(conn, req_root_node, res_root_node);
        if (buffered_enabled(conn) && !conn->raop_ntp) {
            plist_t protocol = plist_dict_get_item(req_root_node, "timingProtocol");
            const char *kind = !protocol ? "implicit" :
                !PLIST_IS_STRING(protocol) ? "invalid" :
                !plist_string_val_compare(protocol, "PTP") ? "PTP" :
                !plist_string_val_compare(protocol, "NTP") ? "NTP" : "other";
            logger_log(conn->raop->logger, LOGGER_INFO,
                       "[buffered] timing=%s peer=%d ptp=%d", kind,
                       !!plist_dict_get_item(req_root_node, "timingPeerInfo"), buffered_ptp);
        }
        /* AirPlay 2 (HAP): no FairPlay eiv/ekey. Initialize once per connection
         * from the HAP shared key; later SETUPs (streams) reuse it (re-creating
         * raop_ntp on a stream SETUP with no timingPort broke NTP sync). */
        if (!conn->raop_ntp) {
            unsigned char zerokey[16] = { 0 }, zeroiv[16] = { 0 }, ecdh32[X25519_KEY_SIZE];
            uint64_t timing_rport = 0;
            plist_t time_note = plist_dict_get_item(req_root_node, "timingPort");
            if (time_note)
                plist_get_uint_val(time_note, &timing_rport);

            conn->raop_ntp = raop_ntp_init(conn->raop->logger, conn->remote, conn->remotelen, (unsigned short) timing_rport);
            if (!buffered_ptp || timing_rport)
                raop_ntp_start(conn->raop_ntp, &conn->timing_lport);

            memset(ecdh32, 0, sizeof(ecdh32));
            memcpy(ecdh32, hap_shared, hap_shared_len < (int) sizeof(ecdh32) ? hap_shared_len : (int) sizeof(ecdh32));
            conn->raop_rtp = raop_rtp_init(conn->raop->logger, &conn->raop->callbacks, conn->raop_ntp,
                                           conn->remote, conn->remotelen, zerokey, zeroiv, ecdh32);
            conn->raop_rtp_mirror = raop_rtp_mirror_init(conn->raop->logger, &conn->raop->callbacks, conn->raop_ntp,
                                                         conn->remote, conn->remotelen, zerokey, ecdh32);
            if (conn->raop_rtp_mirror) {
                raop_rtp_mirror_set_secret(conn->raop_rtp_mirror, hap_shared, hap_shared_len);
                raop_rtp_mirror_set_remote(conn->raop_rtp_mirror, &conn->music_remote);
            }

            logger_log(conn->raop->logger, LOGGER_INFO,
                       "SETUP: AirPlay 2 HAP session, mirror initialized (timing_rport=%llu, %d-byte key)",
                       (unsigned long long) timing_rport, hap_shared_len);
        }
        if (hap_shared_len > 0 && conn->event_fd < 0) {
            int grouped = music_remote_group(&conn->music_remote, req_root_node);
            logger_log(conn->raop->logger, LOGGER_INFO, "[music] event destination present=%d", grouped);
            event_start(conn, (const unsigned char *) hap_shared, hap_shared_len);
        }
        {
            plist_t su = plist_dict_get_item(req_root_node, "sessionUUID");
            if (su && PLIST_IS_STRING(su)) {
                char *s = NULL;
                plist_get_string_val(su, &s);
                if (s && *s) {
                    snprintf(conn->session_id, sizeof(conn->session_id), "%s", s);
                    snprintf(conn->sender.owner.session, sizeof(conn->sender.owner.session), "%s", s);
                    logger_log(conn->raop->logger, LOGGER_INFO,
                               "SETUP: playback session %s", conn->session_id);
                }
                if (s) plist_mem_free(s);
            }
        }
        plist_dict_set_item(res_root_node, "timingPort", plist_new_uint(buffered_ptp ? 0 : conn->timing_lport));
        plist_dict_set_item(res_root_node, "eventPort",
                            plist_new_uint(conn->event_port ? conn->event_port : conn->raop->port));
    }

    // Process stream setup requests
    if (PLIST_IS_ARRAY(req_streams_node)) {
        plist_t res_streams_node = plist_new_array();

        int count = plist_array_get_size(req_streams_node);
        for (int i = 0; i < count; i++) {
            plist_t req_stream_node = plist_array_get_item(req_streams_node, i);
            plist_t req_stream_type_node = plist_dict_get_item(req_stream_node, "type");
            uint64_t type = 0;
            if (!req_stream_type_node || !PLIST_IS_UINT(req_stream_type_node)) continue;
            plist_get_uint_val(req_stream_type_node, &type);
            logger_log(conn->raop->logger, LOGGER_INFO, "SETUP stream type = %llu", type);

            switch (type) {
                case 110: {
#ifdef RPIPLAY_AUDIO_ONLY
                    /* The sender sees no picture stream. Any sound carries on. */
                    logger_log(conn->raop->logger, LOGGER_WARNING, "mirror stream refused: audio only");
                    break;
#endif
                    // Mirroring
                    unsigned short dport = 0;
                    plist_t stream_id_node = plist_dict_get_item(req_stream_node, "streamConnectionID");
                    uint64_t stream_connection_id;
                    plist_get_uint_val(stream_id_node, &stream_connection_id);
                    logger_log(conn->raop->logger, LOGGER_DEBUG, "streamConnectionID = %llu", stream_connection_id);

                    if (conn->raop_rtp_mirror) {
                        int mode = raop_get_mode(conn->raop);
                        int paired = 0;
                        unsigned char ecdh[X25519_KEY_SIZE];

                        if (mode != RAOP_MODE_AP1 && hap_shared_len > 0)
                            paired = 1;
                        if (!paired && mode != RAOP_MODE_AP1 &&
                            pairing_get_ecdh_secret_key(conn->pairing, ecdh) > 0)
                            paired = 1;
                        if (hap_shared_len > 0)
                            raop_rtp_mirror_set_secret(conn->raop_rtp_mirror, hap_shared, hap_shared_len);

                        if (paired) {
                            raop_rtp_init_mirror_chacha(conn->raop_rtp_mirror, stream_connection_id);
                            logger_log(conn->raop->logger, LOGGER_INFO,
                                       "mirror: AirPlay 2 paired session, ChaCha20-Poly1305");
                        } else if (mode == RAOP_MODE_AP2) {
                            logger_log(conn->raop->logger, LOGGER_ERR,
                                       "mirror: AirPlay 2 forced but the device did not pair; refusing "
                                       "(use hybrid to also accept AirPlay 1)");
                            http_response_set_disconnect(response, 1);
                            break;
                        } else {
                            raop_rtp_init_mirror_aes(conn->raop_rtp_mirror, stream_connection_id);
                            logger_log(conn->raop->logger, LOGGER_INFO,
                                       "mirror: AirPlay 1, AES-CTR (FairPlay)");
                        }
                        raop_rtp_start_mirror(conn->raop_rtp_mirror, use_udp, &dport);
                        /* No picture before the sender learns this port. */
                        if (dport) conn_takeover(conn);
                        conn->realtime_video = 1;
                        /* A phone that leaves the network says nothing. */
                        if (conn->control_fd >= 0) raop_rtp_mirror_keepalive(conn->control_fd);
                        update_volume_route(conn);
                        logger_log(conn->raop->logger, LOGGER_DEBUG, "Mirroring initialized successfully");
                    } else {
                        logger_log(conn->raop->logger, LOGGER_ERR, "Mirroring not initialized at SETUP, playing will fail!");
                        http_response_set_disconnect(response, 1);
                    }

                    plist_t res_stream_node = plist_new_dict();
                    plist_t res_stream_data_port_node = plist_new_uint(dport);
                    plist_t res_stream_type_node = plist_new_uint(110);
                    plist_dict_set_item(res_stream_node, "dataPort", res_stream_data_port_node);
                    plist_dict_set_item(res_stream_node, "type", res_stream_type_node);
                    plist_array_append_item(res_streams_node, res_stream_node);

                    break;
                } case 103: {
                    raop_callbacks_t *cb = &conn->raop->callbacks;
                    if (hap_shared_len <= 0 || !buffered_enabled(conn) ||
                        conn->locallen != conn->remotelen || !buffered_route_available(conn)) {
                        logger_log(conn->raop->logger, LOGGER_WARNING, "[buffered] unavailable or duplicate session");
                        break;
                    }
                    plist_t reply = NULL;
                    buffered_session_t *session = buffered_session_open(req_stream_node,
                        conn->local, conn->remote, conn->locallen, &reply);
                    if (!session) {
                        logger_log(conn->raop->logger, LOGGER_WARNING, "[buffered] stream parameters or listener rejected");
                        break;
                    }
                    /* The session parser requires a single format bit. A sender
                     * may have cached the offer from a previous receiver. */
                    if (!(buffered_session_format(session) & buffered_offer_mask(cb))) {
                        logger_log(conn->raop->logger, LOGGER_WARNING,
                                   "[buffered] unadvertised format=%llu",
                                   (unsigned long long)buffered_session_format(session));
                        buffered_session_close(session);
                        plist_free(reply);
                        break;
                    }
                    logger_log(conn->raop->logger, LOGGER_INFO,
                               "[buffered] format=%llu spf=%u ptp=%d",
                               (unsigned long long)buffered_session_format(session),
                               buffered_session_spf(session), !!conn->ptp);
                    conn_takeover(conn);
                    if (conn->group_volume) buffered_session_set_volume(session, conn->group_db);
                    buffered_session_bind_remote(session, &conn->music_remote);
                    void *handle = cb->buffered_start(cb->cls, session, conn->ptp);
                    if (!handle) {
                        buffered_session_close(session);
                        plist_free(reply);
                        break;
                    }
                    conn->buffered_session = session;
                    update_volume_route(conn);
                    conn->buffered_handle = handle;
                    plist_array_append_item(res_streams_node, reply);
                    break;
                } case 96: {
                    // Audio

                    unsigned short cport = 0, dport = 0;
                    unsigned offered_rate = 0, live_spf = 0;
                    const live_format_t *live = NULL;
                    if (!select_realtime_music(conn->raop, hap_shared_len, req_stream_node, &offered_rate) &&
                        !(live = realtime_audio_format(req_stream_node, &live_spf))) {
                        /* Decoding it as AAC-ELD would be noise. The sender
                         * sees no audio stream; any picture carries on. */
                        const char *k[] = {"ct", "audioFormat", "sr", "spf"};
                        uint64_t v[4] = {0};
                        for (int i = 0; i < 4; i++) {
                            plist_t n = plist_dict_get_item(req_stream_node, k[i]);
                            if (n && PLIST_IS_UINT(n)) plist_get_uint_val(n, &v[i]);
                        }
                        logger_log(conn->raop->logger, LOGGER_WARNING,
                                   "audio stream refused: ct=%llu format=0x%llx rate=%llu spf=%llu cannot be played",
                                   (unsigned long long) v[0], (unsigned long long) v[1],
                                   (unsigned long long) v[2], (unsigned long long) v[3]);
                        break;
                    }
                    {
                        plist_t n;
                        uint64_t v = 0;
                        if ((n = plist_dict_get_item(req_stream_node, "ct"))) { plist_get_uint_val(n, &v); logger_log(conn->raop->logger, LOGGER_INFO, "audio ct=%llu", v); }
                        if ((n = plist_dict_get_item(req_stream_node, "sr"))) { plist_get_uint_val(n, &v); logger_log(conn->raop->logger, LOGGER_INFO, "audio sr=%llu", v); }
                        if ((n = plist_dict_get_item(req_stream_node, "spf"))) { plist_get_uint_val(n, &v); logger_log(conn->raop->logger, LOGGER_INFO, "audio spf=%llu", v); }
                        if ((n = plist_dict_get_item(req_stream_node, "streamConnectionID"))) { plist_get_uint_val(n, &v); logger_log(conn->raop->logger, LOGGER_INFO, "audio streamConnectionID=%llu", v); }
                        if ((n = plist_dict_get_item(req_stream_node, "controlPort"))) { plist_get_uint_val(n, &v); logger_log(conn->raop->logger, LOGGER_INFO, "audio reqControlPort=%llu", v); remote_cport = (unsigned short) v; }
                        if ((n = plist_dict_get_item(req_stream_node, "redundantAudio")) && PLIST_IS_UINT(n)) { plist_get_uint_val(n, &v); logger_log(conn->raop->logger, LOGGER_INFO, "audio redundantAudio=%llu", (unsigned long long)v); }
                        if ((n = plist_dict_get_item(req_stream_node, "shk"))) { logger_log(conn->raop->logger, LOGGER_INFO, "audio has shk (shared key)"); }
                        if ((n = plist_dict_get_item(req_stream_node, "shiv"))) { logger_log(conn->raop->logger, LOGGER_INFO, "audio has shiv (iv)"); }
                    }
                    unsigned music_rate = 0, music_bits = 0;
                    if (hap_shared_len <= 0 && conn->raop_rtp) {
                        music_bits = select_realtime_music(conn->raop, hap_shared_len, req_stream_node, &music_rate);
                    } else if (conn->raop_rtp) {
                        plist_t scn = plist_dict_get_item(req_stream_node, "streamConnectionID");
                        uint64_t audio_scid = 0;
                        char asalt[40];
                        int asl;
                        unsigned char akey[32];
                        static const char ainfo[] = "DataStream-Output-Encryption-Key";
                        if (scn)
                            plist_get_uint_val(scn, &audio_scid);
                        asl = snprintf(asalt, sizeof(asalt), "DataStream-Salt%llu", (unsigned long long) audio_scid);
                        if (asl > 0 && hkdf_sha512(hap_shared, hap_shared_len,
                                                   (const unsigned char *) asalt, asl,
                                                   (const unsigned char *) ainfo, (int) strlen(ainfo),
                                                   akey, 32) == 0) {
                            music_bits = select_realtime_music(conn->raop, hap_shared_len, req_stream_node, &music_rate);
                            plist_t shk = music_bits ? plist_dict_get_item(req_stream_node, "shk") : NULL;
                            uint64_t size = 0;
                            const char *shared = shk && PLIST_IS_DATA(shk) ? plist_get_data_ptr(shk, &size) : NULL;
                            raop_rtp_set_audio_chacha_key(conn->raop_rtp, akey,
                                size == 32 ? (const unsigned char *) shared : NULL);
                        }
                    }

                    {
                        const char *k[] = {"ct", "audioFormat", "sr", "spf", "latencyMin", "latencyMax"};
                        uint64_t v[6] = {0};
                        for (int i = 0; i < 6; i++) {
                            plist_t n = plist_dict_get_item(req_stream_node, k[i]);
                            if (n && PLIST_IS_UINT(n)) plist_get_uint_val(n, &v[i]);
                        }
                        logger_log(conn->raop->logger, LOGGER_INFO,
                                   "audio stream ct=%llu format=0x%llx rate=%llu spf=%llu latency=%llu-%llu",
                                   (unsigned long long) v[0], (unsigned long long) v[1], (unsigned long long) v[2],
                                   (unsigned long long) v[3], (unsigned long long) v[4], (unsigned long long) v[5]);
                    }
                    if (conn->raop_rtp) {
                        if (music_bits)
                            logger_log(conn->raop->logger, LOGGER_INFO,
                                       "audio ALAC rate=%u bits=%u explicit=%d", music_rate, music_bits,
                                       !!(plist_dict_get_item(req_stream_node, "audioFormat") ||
                                          plist_dict_get_item(req_stream_node, "ss") ||
                                          plist_dict_get_item(req_stream_node, "bitDepth")));
                        music_remote_t *remote = hap_shared_len > 0 ? &conn->music_remote : NULL;
#ifdef RPIPLAY_DACP
                        if (music_bits && !remote && conn->remotelen == conn->locallen)
                            remote = music_dacp_start(&conn->dacp, conn->local, conn->remote, conn->locallen);
#endif
                        if (music_bits || !live) {
                            raop_rtp_set_music_format(conn->raop_rtp, music_rate, music_bits ? 352 : 0,
                                                      music_bits, remote);
                        } else {
#ifdef RPIPLAY_AUDIO_ONLY
                            int music = conn->raop->callbacks.music_open != NULL;
#else
                            /* AAC-ELD is the sound of a mirrored screen. */
                            int music = live->codec != LIVE_ELD && conn->raop->callbacks.music_open &&
                                        !has_picture(conn, req_streams_node);
#endif
                            raop_rtp_set_live_format(conn->raop_rtp, live->number, live_spf, remote, music);
                            logger_log(conn->raop->logger, LOGGER_INFO,
                                       "audio format %u: %u Hz, %u channels, %u bits, %s", live->number,
                                       live->rate, live->channels, live->bits, music ? "alone" : "with the picture");
                        }
                        conn_takeover(conn);
                        raop_rtp_start_audio(conn->raop_rtp, use_udp, remote_cport, &cport, &dport);
                        conn->realtime_audio = 1;
                        update_volume_route(conn);
                        logger_log(conn->raop->logger, LOGGER_DEBUG, "RAOP initialized success");
                    } else {
                        logger_log(conn->raop->logger, LOGGER_ERR, "RAOP not initialized at SETUP, playing will fail!");
                        http_response_set_disconnect(response, 1);
                    }

                    plist_t res_stream_node = plist_new_dict();
                    plist_t res_stream_data_port_node = plist_new_uint(dport);
                    plist_t res_stream_control_port_node = plist_new_uint(cport);
                    plist_t res_stream_type_node = plist_new_uint(96);
                    plist_dict_set_item(res_stream_node, "dataPort", res_stream_data_port_node);
                    plist_dict_set_item(res_stream_node, "controlPort", res_stream_control_port_node);
                    plist_dict_set_item(res_stream_node, "type", res_stream_type_node);
                    plist_array_append_item(res_streams_node, res_stream_node);

                    break;
                }

                case 130: {
#ifdef RPIPLAY_WEBOS
                    /* A video control session uses /command and the event
                     * connection. Separate successive queue owners, including
                     * when a new SETUP precedes the old item's TEARDOWN. */
                    plist_t control = plist_dict_get_item(req_stream_node,"controlType");
                    plist_t client = plist_dict_get_item(req_stream_node,"clientTypeUUID");
                    char *client_type = NULL;
                    if (client) plist_get_string_val(client,&client_type);
                    int remote_video = client_type && !strcmp(client_type,
                        "A6B27562-B43A-4F2D-B75F-82391E250194") && perch_number(control)==1;
                    if (client_type) plist_mem_free(client_type);
                    if (remote_video) {
                        if (conn->control_id < 2) conn->control_id = 2;
                        unsigned sid = ++conn->control_id;
                        plist_t stream = plist_new_dict();
                        plist_dict_set_item(stream,"type",plist_new_uint(130));
                        plist_dict_set_item(stream,"streamID",plist_new_uint(sid));
                        plist_array_append_item(res_streams_node,stream);
                        logger_log(conn->raop->logger,LOGGER_INFO,"Video control SETUP stream=%u",sid);
                        break;
                    }
#endif
                    /* AirPlay 2 MediaRemote/remote-control data stream.
                     * The sender does not proceed to POST /play until this
                     * SETUP returns a real dataPort it can connect to. */
                    uint64_t seed = 0;
                    plist_t seed_node = plist_dict_get_item(req_stream_node, "seed");
                    if (seed_node && PLIST_IS_UINT(seed_node)) plist_get_uint_val(seed_node, &seed);
                    if (rcs_start(conn, seed) != 0) {
                        logger_log(conn->raop->logger, LOGGER_ERR,
                                   "SETUP: type 130, could not open a data port");
                        break;
                    }
                    plist_t res_stream_node = plist_new_dict();
                    plist_dict_set_item(res_stream_node, "type", plist_new_uint(130));
                    plist_dict_set_item(res_stream_node, "streamID", plist_new_uint(1));
                    plist_dict_set_item(res_stream_node, "dataPort", plist_new_uint(conn->rcs_port));
                    plist_array_append_item(res_streams_node, res_stream_node);
                    logger_log(conn->raop->logger, LOGGER_INFO,
                               "SETUP: type 130 remote-control data port %u", conn->rcs_port);
                    break;
                }

                default: {
                    /* Types we do not implement (130 = MediaRemote/remote
                     * control) must not claim a dataPort: a zero port made
                     * senders tear the session down. Leave them out of the
                     * streams array instead. */
                    logger_log(conn->raop->logger, LOGGER_INFO,
                               "SETUP: unsupported stream type %llu, acknowledging without a stream", type);
                    break;
                }
            }
        }

        plist_dict_set_item(res_root_node, "streams", res_streams_node);
    }

    plist_to_bin(res_root_node, response_data, (uint32_t*) response_datalen);
    http_response_add_header(response, "Content-Type", "application/x-apple-binary-plist");
}

/* Software attenuation is the fallback for endpoints without device volume. */
static void
set_receiver_volume(raop_conn_t *conn, float db)
{
    if (conn->group_volume) {
        conn->group_db = db;
        if (conn->buffered_session) buffered_session_set_volume(conn->buffered_session, db);
    } else if (conn->raop->callbacks.audio_set_volume) {
        conn->raop->callbacks.audio_set_volume(conn->raop->callbacks.cls, db);
    }
}

static float
receiver_volume(raop_conn_t *conn)
{
    if (conn->group_volume) return conn->group_db;
    if (conn->raop->callbacks.audio_get_volume)
        return conn->raop->callbacks.audio_get_volume(conn->raop->callbacks.cls);
    return 0.0f;
}

static void
raop_handler_get_parameter(raop_conn_t *conn,
                           http_request_t *request, http_response_t *response,
                           char **response_data, int *response_datalen)
{
    const char *type = http_request_get_header(request, "Content-Type");
    if (!type || strcmp(type, "text/parameters")) return;
    int n = 0;
    const char *data = http_request_get_data(request, &n);
    if (n <= 0 || !audio_volume_query(data, (size_t)n)) return;
    char volume[32];
    snprintf(volume, sizeof(volume), "volume: %f\r\n", receiver_volume(conn));
    http_response_add_header(response, "Content-Type", "text/parameters");
    *response_data = strdup(volume);
    if (*response_data) *response_datalen = strlen(*response_data);
}

static void
raop_handler_set_parameter(raop_conn_t *conn,
                           http_request_t *request, http_response_t *response,
                           char **response_data, int *response_datalen)
{
    const char *content_type;
    const char *data;
    int datalen;

    content_type = http_request_get_header(request, "Content-Type");
    data = http_request_get_data(request, &datalen);
    logger_log(conn->raop->logger, LOGGER_DEBUG, "SET_PARAMETER %s, %d bytes: %.*s",
               content_type ? content_type : "(no content type)", datalen,
               (content_type && !strncmp(content_type, "text/", 5) && data) ? (datalen < 120 ? datalen : 120) : 0,
               data ? data : "");
    if (!content_type) return;
    if (!strcmp(content_type, "text/parameters")) {
        if (!data || datalen <= 0) return;
        uint32_t ticks[3];
        int progress = audio_progress_parse(data, (size_t)datalen, ticks);
        if (progress && conn->buffered_session)
            buffered_session_progress(conn->buffered_session, progress > 0 ? ticks : NULL);
        else if (progress > 0 && conn->raop_rtp)
            raop_rtp_set_progress(conn->raop_rtp, ticks[0], ticks[1], ticks[2]);
        float db;
        if (audio_volume_parse(data, (size_t)datalen, &db) == 1)
            set_receiver_volume(conn, db);
    } else if (!strcmp(content_type, "image/none")) {
        if (conn->buffered_session) buffered_session_coverart(conn->buffered_session, NULL, 0);
        else if (conn->raop_rtp) raop_rtp_set_coverart(conn->raop_rtp, NULL, 0);
    } else if (!strcmp(content_type, "image/jpeg") || !strcmp(content_type, "image/png")) {
        logger_log(conn->raop->logger, LOGGER_INFO, "Got image data of %d bytes", datalen);
        if (conn->buffered_session) {
            if (datalen > 0) buffered_session_coverart(conn->buffered_session, data, (size_t)datalen);
        } else if (conn->raop_rtp) {
            raop_rtp_set_coverart(conn->raop_rtp, data, datalen);
        } else {
            logger_log(conn->raop->logger, LOGGER_WARNING, "RAOP not initialized at SET_PARAMETER coverart");
        }
    } else if (!strcmp(content_type, "application/x-dmap-tagged")) {
        logger_log(conn->raop->logger, LOGGER_INFO, "Got metadata of %d bytes", datalen);
#ifdef RPIPLAY_MUSIC_TEST
        char tags[AUDIO_TAG_LIST_SIZE];
        if (datalen > 0 && audio_metadata_tags(data, datalen, tags))
            logger_log(conn->raop->logger, LOGGER_INFO, "[music] fields=%s", tags);
#endif
        if (conn->buffered_session) {
            if (datalen > 0) buffered_session_metadata(conn->buffered_session, data, datalen);
        } else if (conn->raop_rtp) {
            raop_rtp_set_metadata(conn->raop_rtp, data, datalen);
        } else {
            logger_log(conn->raop->logger, LOGGER_WARNING, "RAOP not initialized at SET_PARAMETER metadata");
        }
    }
}


static void
raop_handler_feedback(raop_conn_t *conn,
                      http_request_t *request, http_response_t *response,
                      char **response_data, int *response_datalen)
{
    logger_log(conn->raop->logger, LOGGER_DEBUG, "raop_handler_feedback");
}

/* AirPlay 2 media-session command times use CMTime dictionaries. */
static plist_t
command_cmtime(double seconds)
{
    plist_t t = plist_new_dict();
    plist_dict_set_item(t, "flags", plist_new_uint(1));
    plist_dict_set_item(t, "value", plist_new_uint((uint64_t) (seconds * 1000000.0)));
    plist_dict_set_item(t, "timescale", plist_new_uint(1000000));
    plist_dict_set_item(t, "epoch", plist_new_uint(0));
    return t;
}

static void
fcup_accept_response(raop_conn_t *conn, plist_t resp, const char *source)
{
    (void)source;
#ifdef RPIPLAY_WEBOS
    fcup_receive(conn,resp);
#else
    (void)conn;
    (void)resp;
#endif
}

/* Show a queue item now. A public URL goes straight to the player, a
 * loopback one through the sender (FCUP). */
static void
play_item(raop_conn_t *conn, plist_t item, uint64_t sid, int is_perch)
{
#ifdef RPIPLAY_AUDIO_ONLY
    logger_log(conn->raop->logger, LOGGER_INFO, "PLAYQUEUE: item ignored, audio only");
    return;
#endif
    plist_t loc = plist_dict_get_item(item, "Content-Location");
    plist_t uuid = plist_dict_get_item(item, "uuid");
    char *loc_s = NULL, *uuid_s = NULL;
    if (loc) plist_get_string_val(loc, &loc_s);
#ifdef RPIPLAY_WEBOS
    if (conn->direct_item) direct_queue(conn, VIDEO_STOP, NULL, 0);
    fcup_reset(conn);
#endif
    conn->play_url[0]=0;
    if (uuid) plist_get_string_val(uuid, &uuid_s);
    if (loc_s)
        snprintf(conn->play_url, sizeof(conn->play_url), "%s", loc_s);
    queue_set_identity(conn, uuid_s);
    logger_log(conn->raop->logger, LOGGER_INFO,
               "PLAYQUEUE: item received");
    conn->fcup_tries = 0;
    conn->fcup_done = 0;
#ifdef RPIPLAY_WEBOS
    if (!perch_insert(conn,item,loc_s,is_perch,sid)) {
#endif
    /* A public URL can go straight to the TV player;
     * loopback URLs must be fetched through FCUP. */
#ifdef RPIPLAY_WEBOS
    if (loc_s && sid && strlen(loc_s)<sizeof(conn->play_url) &&
        !strpbrk(loc_s," \r\n\t") &&
        (!strncmp(loc_s,"http://127.0.0.1:",17) ||
         !strncmp(loc_s,"http://localhost:",17) ||
         !strncmp(loc_s,"https://localhost:",18) ||
         !strncmp(loc_s,"https://127.0.0.1:",18) ||
         !strncmp(loc_s,"mlhls://localhost/",18))) {
        conn->perch_stream=sid;
        MUTEX_LOCK(conn->event_mutex);
        conn->relay_stream=sid;
        MUTEX_UNLOCK(conn->event_mutex);
        conn->relay_start = queue_start_seconds(item, 1);
        snprintf(conn->relay_session,sizeof(conn->relay_session),"%s",
                 conn->session_id[0]?conn->session_id:conn->item_uuid);
    } else
#endif
    if (loc_s && conn->raop->callbacks.video_play_url &&
        (strncmp(loc_s, "http://127.0.0.1", 16) != 0) &&
        (strncmp(loc_s, "https://127.0.0.1", 17) != 0) &&
        (strncmp(loc_s, "http://localhost", 16) != 0) &&
        (!strncmp(loc_s, "http://", 7) || !strncmp(loc_s, "https://", 8))) {
        logger_log(conn->raop->logger, LOGGER_INFO,
                   "PLAYQUEUE: direct URL to TV player");
#ifdef RPIPLAY_WEBOS
        double start = queue_start_seconds(item, 0);
        conn->direct_item = direct_queue(conn, VIDEO_OPEN, loc_s, start);
        if (conn->direct_item) {
            conn->perch_stream = sid;
            conn->fcup_done = 1;
        }
#else
        conn->raop->callbacks.video_play_url(conn->raop->callbacks.cls,
                                             loc_s, 0.0);
#endif
    }
#ifdef RPIPLAY_WEBOS
    }
#endif
    if (loc_s) plist_mem_free(loc_s);
    if (uuid_s) plist_mem_free(uuid_s);
    event_send_fcup_retry(conn);
}

static void
raop_handler_command(raop_conn_t *conn,
                     http_request_t *request, http_response_t *response,
                     char **response_data, int *response_datalen)
{
    const char *ctype = http_request_get_header(request, "Content-Type");
    const char *asid = http_request_get_header(request, "X-Apple-Session-ID");
    int dlen = 0;
    const char *data = http_request_get_data(request, &dlen);

    if (asid && *asid && strcmp(asid, conn->session_id) != 0) {
        snprintf(conn->fcup_session, sizeof(conn->fcup_session), "%s", asid);
    }

    logger_log(conn->raop->logger, LOGGER_INFO, "POST /command: type=%s len=%d",
               ctype ? ctype : "(none)", dlen);
    if (data && dlen > 0 && ctype && strstr(ctype, "plist")) {
        plist_t outer = NULL;
        plist_from_bin(data, dlen, &outer);
        if (outer) {
            plist_t params = plist_dict_get_item(outer, "params");
            plist_t payload = params ? plist_dict_get_item(params, "data") : NULL;
            char *inner = NULL;
            uint64_t inner_len = 0;
            if (payload && PLIST_IS_DATA(payload))
                plist_get_data_val(payload, &inner, &inner_len);
            if (!inner && (conn->raop->access==RAOP_ACCESS_OPEN || conn->authenticated)) {
                plist_t result=plist_dict_get_item(outer,"response");
                if (result && PLIST_IS_DICT(result)) fcup_accept_response(conn,result,"command");
            }
            if (inner && inner_len > 0) {
                plist_t root = NULL;
                plist_from_bin(inner, (uint32_t) inner_len, &root);
                if (root) {
                    plist_t type_node = plist_dict_get_item(root, "type");
                    plist_t kind_node = plist_dict_get_item(root, "kind");
                    char *type = NULL, *kind = NULL;
                    if (type_node) plist_get_string_val(type_node, &type);
                    if (kind_node) plist_get_string_val(kind_node, &kind);

#ifdef RPIPLAY_WEBOS
                    if (conn->raop->access != RAOP_ACCESS_OPEN && !conn->authenticated) {
                        http_response_set_status(response,"RTSP/1.0",470,"Connection Authorization Required");
                        goto command_complete;
                    }
                    uint64_t sid = perch_stream_id(request);
                    int other_stream = (conn->perch_pid > 0 || conn->direct_item || conn->relay_stream) && sid && conn->perch_stream &&
                                       sid != conn->perch_stream;
                    if (other_stream && type && strcmp(type,"insertPlayQueueItem")) {
                        if (!strcmp(type,"stop") || !strcmp(type,"setRate") || !strcmp(type,"seek"))
                            logger_log(conn->raop->logger,LOGGER_INFO,
                                       "Perch ignored %s stream=%llu owner=%llu",type,
                                       (unsigned long long)sid,(unsigned long long)conn->perch_stream);
                        goto command_complete;
                    }
#endif
#ifdef RPIPLAY_WEBOS
                    if (type) queue_tick(conn);
                    if (type && queue_command(conn, type, root, sid)) goto command_complete;
#endif
                    if (type && !strcmp(type, "insertPlayQueueItem")) {
                        plist_t item = plist_dict_get_item(root, "item");
                        if (item) {
                            plist_t loc = plist_dict_get_item(item, "Content-Location");
                            char *loc_s = NULL;
                            if (loc) plist_get_string_val(loc, &loc_s);
#ifdef RPIPLAY_WEBOS
                            /* The local and Wi-Fi AVPlayers can enqueue in either order.
                             * Preserve the playable item and its UUID before mutating state. */
                            int is_perch = perch_bundle(item);
                            if (conn->perch_pid > 0 && is_perch &&
                                (!perch_sender_url(conn,loc_s) ||
                                 (other_stream && sid < conn->perch_stream))) {
                                logger_log(conn->raop->logger,LOGGER_INFO,
                                           "Perch ignored queue stream=%llu owner=%llu",
                                           (unsigned long long)sid,(unsigned long long)conn->perch_stream);
                                if (loc_s) plist_mem_free(loc_s);
                                goto command_complete;
                            }
                            play_queue_clear(&conn->queue);
#else
                            uint64_t sid = 0;
                            int is_perch = 0;
#endif
                            if (loc_s) plist_mem_free(loc_s);
                            play_item(conn, item, sid, is_perch);
                        }
                    }

#ifdef RPIPLAY_WEBOS
                    if (type && conn->perch_pid>0) {
                        perch_status(conn);
                        if (!strcmp(type,"setRate"))
                            perch_control(conn,'r',perch_number(plist_dict_get_item(root,"rate")));
                        if (!strcmp(type,"seek") || !strcmp(type,"seekToTime")) {
                            plist_t target=plist_dict_get_item(root,"position");
                            if (!target) target=plist_dict_get_item(root,"time");
                            perch_control(conn,'s',perch_number(target));
                        }
                        if (!strcmp(type,"stop")) perch_close(conn,1);
                    }
                    if (type && !strcmp(type,"stop") && conn->relay_stream) fcup_reset(conn);
                    if (type && conn->direct_item) direct_command(conn,type,root);
                    if ((conn->perch_item || conn->direct_item) && type && kind && !strcmp(kind,"request") &&
                        (!strcmp(type,"playbackInfo") || !strcmp(type,"property") ||
                         !strcmp(type,"seek") || !strcmp(type,"seekToTime"))) {
                        perch_reply(conn,request,response,root,type,response_data,response_datalen);
                        goto command_complete;
                    }
#endif
                    if (type && !strcmp(type, "setRate"))
                        event_send_fcup_retry(conn);

                    if (type && (!strcmp(type, "unhandledURL") || !strcmp(type,"unhandledURLResponse")) && kind &&
                        !strcmp(kind, "response")) {
                        plist_t resp = plist_dict_get_item(root, "response");
                        if (resp && PLIST_IS_DICT(resp))
                            fcup_accept_response(conn, resp, "command");
                    }

                    if (type && kind && !strcmp(type, "playbackInfo") &&
                        !strcmp(kind, "request")) {
                        event_send_fcup_retry(conn);
                        uint64_t message_id = 0;
                        plist_t mid = plist_dict_get_item(root, "messageID");
                        if (mid) plist_get_uint_val(mid, &message_id);

                        plist_t res = plist_new_dict();
                        plist_t info = plist_new_dict();
                        plist_dict_set_item(info, "rate", plist_new_real(1.0));
                        plist_dict_set_item(info, "playbackState", plist_new_string("playing"));
                        plist_dict_set_item(info, "position", command_cmtime(0));
                        plist_dict_set_item(info, "duration", command_cmtime(0));
                        plist_dict_set_item(res, "type", plist_new_string("playbackInfo"));
                        plist_dict_set_item(res, "kind", plist_new_string("response"));
                        plist_dict_set_item(res, "messageID", plist_new_uint(message_id));
                        plist_dict_set_item(res, "info", info);

                        char *res_bin = NULL;
                        uint32_t res_len = 0;
                        plist_to_bin(res, &res_bin, &res_len);
                        if (res_bin && res_len > 0) {
                            plist_t out_outer = plist_new_dict();
                            plist_t out_params = plist_new_dict();
                            plist_dict_set_item(out_params, "data",
                                                plist_new_data(res_bin, res_len));
                            plist_dict_set_item(out_outer, "params", out_params);
                            plist_to_bin(out_outer, response_data, (uint32_t *) response_datalen);
                            plist_free(out_outer);
                            http_response_add_header(response, "Content-Type",
                                                     "application/x-apple-binary-plist");
                            plist_mem_free(res_bin);
                        }
                        plist_free(res);
                    }
#ifdef RPIPLAY_WEBOS
command_complete:
#endif
                    if (type) plist_mem_free(type);
                    if (kind) plist_mem_free(kind);
                    plist_free(root);
                }
            }
            if (inner) plist_mem_free(inner);
            plist_free(outer);
        }
    }
}

#include "video_http.h"

/* Some senders return FCUP data via /action instead of /command. */
static void
raop_handler_action(raop_conn_t *conn,
                    http_request_t *request, http_response_t *response,
                    char **response_data, int *response_datalen)
{
    int dlen = 0;
    const char *data = http_request_get_data(request, &dlen);
    logger_log(conn->raop->logger, LOGGER_INFO, "POST /action (%d bytes)", dlen);
    if (!data || dlen <= 0)
        return;

    plist_t root = NULL;
    plist_from_bin(data, dlen, &root);
    if (!root)
        return;

    plist_t params = plist_dict_get_item(root, "params");
    if (!params)
        params = root;
    if (conn->raop->access==RAOP_ACCESS_OPEN || conn->authenticated)
        fcup_accept_response(conn,params,"action");
    plist_free(root);
}

static void
raop_handler_record(raop_conn_t *conn,
                    http_request_t *request, http_response_t *response,
                    char **response_data, int *response_datalen)
{
    logger_log(conn->raop->logger, LOGGER_DEBUG, "raop_handler_record");
    char latency[16];
    snprintf(latency, sizeof(latency), "%d", RAOP_CLASSIC_LATENCY);
    http_response_add_header(response, "Audio-Latency", latency);
    http_response_add_header(response, "Audio-Jack-Status", "connected; type=analog");
}
