#ifndef RAOP_H
#define RAOP_H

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


typedef struct raop_s raop_t;

typedef void (*raop_log_callback_t)(void *cls, int level, const char *msg);

struct raop_callbacks_s {
    void* cls;

    void  (*audio_process)(void *cls, raop_ntp_t *ntp, aac_decode_struct *data);
    void  (*video_process)(void *cls, raop_ntp_t *ntp, h264_decode_struct *data);

    /* Optional but recommended callback functions */
    void  (*conn_init)(void *cls);
    void  (*conn_destroy)(void *cls);
    /* When set, begin video on mirroring SETUP and end it after that stream. */
    void  (*video_setup)(void *cls);
    void  (*audio_flush)(void *cls);
    void  (*video_flush)(void *cls);
    void  (*audio_set_volume)(void *cls, float volume);
    float (*audio_get_volume)(void *cls);     /* reported to the sender; 0 dB if unset */
    void  (*audio_set_metadata)(void *cls, const void *buffer, int buflen);
    void  (*audio_set_coverart)(void *cls, const void *buffer, int buflen);
    void  (*audio_remote_control_id)(void *cls, const char *dacp_id, const char *active_remote_header);
    void  (*audio_set_progress)(void *cls, unsigned int start, unsigned int curr, unsigned int end);
    /* Code modes: show this code on screen, or hide it (NULL) */
    void  (*display_pin)(void *cls, const char *pin);
    /* Optional standalone ALAC renderer. Its handle belongs to one RTP stream. */
    void *(*alac_start)(void);
    void  (*alac_process)(void *stream, const unsigned char *data, unsigned int size);
    void  (*alac_metadata)(void *stream, const unsigned char *data, unsigned int size, uint64_t timestamp);
    void  (*alac_artwork)(void *stream, const unsigned char *data, unsigned int size, uint64_t timestamp);
    void  (*alac_flush)(void *stream);
    void  (*alac_stop)(void *stream);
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
RAOP_API unsigned short raop_get_port(raop_t *raop);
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
