#ifndef RAOP_H
#define RAOP_H

#include <stddef.h>
#include "dnssd.h"
#include "stream.h"
#include "raop_ntp.h"

#if defined (WIN32) && defined(DLL_EXPORT)
# define RAOP_API __declspec(dllexport)
#else
# define RAOP_API
#endif

#ifdef __cplusplus
extern "C" {
#endif


/* Define syslog style log levels */
#define RAOP_LOG_EMERG       0       /* system is unusable */
#define RAOP_LOG_ALERT       1       /* action must be taken immediately */
#define RAOP_LOG_CRIT        2       /* critical conditions */
#define RAOP_LOG_ERR         3       /* error conditions */
#define RAOP_LOG_WARNING     4       /* warning conditions */
#define RAOP_LOG_NOTICE      5       /* normal but significant condition */
#define RAOP_LOG_INFO        6       /* informational */
#define RAOP_LOG_DEBUG       7       /* debug-level messages */


#include "video_control.h"

typedef struct raop_s raop_t;

typedef void (*raop_log_callback_t)(void *cls, int level, const char *msg);

struct buffered_session;
struct music_remote;
struct ptp_s;

struct raop_callbacks_s {
    void* cls;

    void  (*audio_process)(void *cls, raop_ntp_t *ntp, aac_decode_struct *data);
    void  (*video_process)(void *cls, raop_ntp_t *ntp, h264_decode_struct *data);

    /* Optional but recommended callback functions */
    void  (*conn_init)(void *cls);
    void  (*conn_destroy)(void *cls);
    void  (*audio_flush)(void *cls);
    void  (*video_flush)(void *cls);
    /* Optional. The mirrored picture is over, though the sender may stay. */
    void  (*video_end)(void *cls);
    /* Another sender takes over: close whatever the last one left on screen. */
    void  (*output_reset)(void *cls);
    void  (*audio_set_volume)(void *cls, float volume);
    float (*audio_get_volume)(void *cls);     /* reported to the sender; 0 dB if unset */
    void  (*audio_set_metadata)(void *cls, const void *buffer, int buflen);
    void  (*audio_set_coverart)(void *cls, const void *buffer, int buflen);
    void  (*audio_remote_control_id)(void *cls, const char *dacp_id, const char *active_remote_header);
    void  (*audio_set_progress)(void *cls, unsigned int start, unsigned int curr, unsigned int end);
    /* AirPlay video (/play): hand a Content-Location URL to the platform
     * player. Optional; the core still accepts the request. */
    void  (*video_play_url)(void *cls, const char *url, double start_position);
    /* Code modes: show this code on screen, or hide it (NULL) */
    void  (*display_pin)(void *cls, const char *pin);
    int (*video_control)(void *cls, video_control_t *control);

    /* Optional type 103 backend. Return a per-stream handle after accepting
     * the negotiated format, or NULL to decline it. The core owns the TCP
     * session. Stop must join any worker before returning. */
    void *(*buffered_start)(void *cls, struct buffered_session *session, struct ptp_s *clock);
    void (*buffered_stop)(void *handle);
    /* Optional real-time music path. The RTP thread owns these callbacks.
     * codec is RAOP_MUSIC_* from raop_classic.h; 0 is ALAC. */
    void *(*music_open)(int codec, unsigned rate, unsigned spf, unsigned bits);
    void (*music_packet)(void *ctx, const uint8_t *data, size_t size);
    void (*music_tick)(void *ctx);
    void (*music_flush)(void *ctx);
    /* Borrowed until the callback returns. NULL, 0 clears the current artwork. */
    void (*music_coverart)(void *ctx, const void *data, size_t size);
    void (*music_metadata)(void *ctx, const void *data, size_t size);
    void (*music_progress)(void *ctx, const uint32_t ticks[3]);
    void (*music_close)(void *ctx);
    uint64_t buffered_formats; /* negotiated stereo output mask for /info */
    int buffered_device_volume; /* Keep endpoint volume on platform callbacks when grouped. */
    void (*music_bind_remote)(void *ctx, struct music_remote *remote);
    /* Optional. Report this device's volume changes to the mailbox until
     * stopped. Stop returns only when the mailbox is no longer used. */
    void *(*volume_watch_start)(struct music_remote *remote);
    void (*volume_watch_stop)(void *watch);
    /* Classic audio arrives this many frames ahead. Before the first packet. */
    void (*music_reserve)(void *ctx, unsigned frames);
    /* Optional, both or neither. Classic audio with its RTP time, and when
     * (CLOCK_MONOTONIC) the sender wants a frame heard. */
    void (*music_packet_at)(void *ctx, const uint8_t *data, size_t size, uint32_t rtp);
    void (*music_clock)(void *ctx, uint32_t rtp, int64_t due_ns);
};
typedef struct raop_callbacks_s raop_callbacks_t;

RAOP_API raop_t *raop_init(int max_clients, raop_callbacks_t *callbacks);

RAOP_API void raop_set_log_level(raop_t *raop, int level);
RAOP_API void raop_set_log_callback(raop_t *raop, raop_log_callback_t callback, void *cls);
RAOP_API void raop_set_port(raop_t *raop, unsigned short port);
/* Who may mirror. RAOP_ACCESS_PIN: a device pairs once with a 4-digit code
 * shown through display_pin, and is listed in the registry file;
 * RAOP_ACCESS_PIN_ALWAYS: a code every session (no registry);
 * RAOP_ACCESS_PASSWORD: a fixed password typed on the device (paired devices
 * are listed too). Advertise it with dnssd_set_access(): 1 for the code
 * modes, 2 for password. RPIPLAY_KEYFILE (read by raop_init) keeps the
 * pairing key across restarts. */
#define RAOP_ACCESS_OPEN 0
#define RAOP_ACCESS_PIN 1
#define RAOP_ACCESS_PIN_ALWAYS 2
#define RAOP_ACCESS_PASSWORD 3
RAOP_API void raop_set_access(raop_t *raop, int access, const char *password, const char *registry);
RAOP_API int raop_get_access(raop_t *raop);

/* Which AirPlay dialect to speak. AP1 keeps the original RPiPlay behaviour:
 * plaintext RTSP and a FairPlay AES-CTR mirror. AP2 advertises the AirPlay 2
 * feature set and, when a device has paired, uses the ChaCha20-Poly1305
 * DataStream key for the mirror. HYBRID advertises both and picks per session
 * (paired device -> ChaCha, else AES), as LG's own receiver does. */
#define RAOP_MODE_AP1 0
#define RAOP_MODE_AP2 1
#define RAOP_MODE_HYBRID 2
RAOP_API void raop_set_mode(raop_t *raop, int mode);
RAOP_API int raop_get_mode(raop_t *raop);
/* Experimental: accept Mac Music's classic audio (FairPlay version 2,
 * ANNOUNCE, text SETUP). AirPlay 1 mode with a music output only. It drops
 * the URL-video feature bits, which make macOS avoid this route. Set it
 * after the mode and before starting. Returns whether it took effect. */
RAOP_API int raop_set_classic_audio(raop_t *raop, int enabled);
/* The 64-bit feature bitmap advertised in /info, and the two-32-bit form used
 * in the mDNS TXT record, both selected by the mode. */
RAOP_API unsigned long long raop_get_features(raop_t *raop);
RAOP_API const char *raop_get_features_txt(raop_t *raop);
/* Identity values selected by the mode: AirPlay 1 keeps the AppleTV2,1 /
 * 220.68 pair that macOS and iOS accept for LAN mirroring; AirPlay 2 uses an
 * TV profile that matches the real TV's TXT (377.25.06). */
/* The TV's own model, for the profile that shows it. Set before discovery.
 * "LG TV" without one, or if it holds anything but letters, digits and '-'. */
RAOP_API void raop_set_tv_model(raop_t *raop, const char *model);
RAOP_API const char *raop_get_model(raop_t *raop);
RAOP_API const char *raop_get_srcvers(raop_t *raop);
RAOP_API unsigned short raop_get_port(raop_t *raop);
/* The live _airplay HTTP listener (normally RTSP port + 1). */
RAOP_API unsigned short raop_get_airplay_port(raop_t *raop);
RAOP_API void *raop_get_callback_cls(raop_t *raop);
RAOP_API int raop_start(raop_t *raop, unsigned short *port);
RAOP_API int raop_is_running(raop_t *raop);
RAOP_API void raop_stop(raop_t *raop);
RAOP_API void raop_set_dnssd(raop_t *raop, dnssd_t *dnssd);
RAOP_API void raop_destroy(raop_t *raop);

#ifdef __cplusplus
}
#endif
#endif
