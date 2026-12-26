/**
 * RPiPlay - An open-source AirPlay mirroring server for Raspberry Pi
 * Copyright (C) 2019 Florian Draschbacher
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301  USA
 */

#include <stddef.h>
#include <cstring>
#include <cstdlib>
#include <signal.h>
#include <unistd.h>
#include <string>
#include <vector>
#include <fstream>

#include <sys/socket.h>
#include <ifaddrs.h>
#ifdef __linux__
#include <netpacket/packet.h>
#else
#include <net/if_dl.h>   /* macOS and *BSD */
#endif

#include "log.h"
#ifdef RPIPLAY_CLASSIC
#include "webos-build/classic_music.h"
#endif
#include "lib/live_format.h"
#include "lib/raop.h"
#include "lib/mfi_sap.h"
extern "C" {
#include "lib/hap_pairing.h"
}
#ifdef RPIPLAY_WEBOS
#include "lib/mirror_test.h"
#include "webos-build/buffered_worker.h"
#include "webos-build/volume_watch.h"
#ifdef RPIPLAY_WITH_ALAC
#include "webos-build/realtime_view.h"
#endif
#endif
#include "lib/stream.h"
#include "lib/logger.h"
#include "lib/dnssd.h"
#include "renderers/video_renderer.h"
#include "renderers/audio_renderer.h"

#define VERSION "1.2"

#define DEFAULT_NAME "RPiPlay"
#define DEFAULT_BACKGROUND_MODE BACKGROUND_MODE_ON
#define DEFAULT_AUDIO_DEVICE AUDIO_DEVICE_HDMI
#define DEFAULT_LOW_LATENCY false
#define DEFAULT_DEBUG_LOG false
#define DEFAULT_ROTATE 0
#define DEFAULT_FLIP FLIP_NONE
#define DEFAULT_HW_ADDRESS { (char) 0x48, (char) 0x5d, (char) 0x60, (char) 0x7c, (char) 0xee, (char) 0x22 }

int start_server(std::vector<char> hw_addr, std::string name, bool debug_log,
                 video_renderer_config_t const *video_config, audio_renderer_config_t const *audio_config);

int stop_server();

typedef video_renderer_t *(*video_init_func_t)(logger_t *logger, video_renderer_config_t const *config);
typedef audio_renderer_t *(*audio_init_func_t)(logger_t *logger, video_renderer_t *video_renderer, audio_renderer_config_t const *config);

typedef struct video_renderer_list_entry_s {
    const char *name;
    const char *description;
    video_init_func_t init_func;
} video_renderer_list_entry_t;

typedef struct audio_renderer_list_entry_s {
    const char *name;
    const char *description;
    audio_init_func_t init_func;
} audio_renderer_list_entry_t;

static volatile sig_atomic_t running = 1;
static dnssd_t *dnssd = NULL;
static raop_t *raop = NULL;
static video_init_func_t video_init_func = NULL;
static audio_init_func_t audio_init_func = NULL;
static video_renderer_t *video_renderer = NULL;
static audio_renderer_t *audio_renderer = NULL;
static logger_t *render_logger = NULL;

static const video_renderer_list_entry_t video_renderers[] = {
#if defined(HAS_RPI_RENDERER)
    {"rpi", "Raspberry Pi OpenMAX accelerated H.264 renderer", video_renderer_rpi_init},
#endif
#if defined(HAS_GSTREAMER_RENDERER)
    {"gstreamer", "GStreamer H.264 renderer", video_renderer_gstreamer_init},
#endif
#if defined(HAS_DUMMY_RENDERER)
    {"dummy", "Dummy renderer; does not actually display video", video_renderer_dummy_init},
#endif
};

static const audio_renderer_list_entry_t audio_renderers[] = {
#if defined(HAS_RPI_RENDERER)
    {"rpi", "AAC renderer using fdk-aac for decoding and OpenMAX for rendering", audio_renderer_rpi_init},
#endif
#if defined(HAS_GSTREAMER_RENDERER)
    {"gstreamer", "GStreamer audio renderer", audio_renderer_gstreamer_init},
#endif
#if defined(HAS_DUMMY_RENDERER)
    {"dummy", "Dummy renderer; does not actually play audio", audio_renderer_dummy_init},
#endif
};

static void signal_handler(int sig) {
    switch (sig) {
        case SIGINT:
        case SIGTERM:
            running = 0;
            break;
    }
}

static void init_signals(void) {
    struct sigaction sigact;

    sigact.sa_handler = signal_handler;
    sigemptyset(&sigact.sa_mask);
    sigact.sa_flags = 0;
    sigaction(SIGINT, &sigact, NULL);
    sigaction(SIGTERM, &sigact, NULL);
}

static int parse_hw_addr(std::string str, std::vector<char> &hw_addr) {
    for (int i = 0; i < str.length(); i += 3) {
        hw_addr.push_back((char) stol(str.substr(i), NULL, 16));
    }
    return 0;
}

static std::string find_mac () {
/*  finds the MAC address of the first active network interface *
 *  in a Linux, *BSD or macOS system.                           */
    std::string mac_address = "";
    struct ifaddrs *ifap, *ifaptr;
    int non_null_octets = 0;
    unsigned char octet[6], *ptr;
    if (getifaddrs(&ifap) == 0) {
        for(ifaptr = ifap; ifaptr != NULL; ifaptr = ifaptr->ifa_next) {
            if(ifaptr->ifa_addr == NULL) continue;
#ifdef __linux__
            if (ifaptr->ifa_addr->sa_family != AF_PACKET) continue;
            struct sockaddr_ll *s = (struct sockaddr_ll*) ifaptr->ifa_addr;
            for (int i = 0; i < 6; i++) {
                if ((octet[i] = s->sll_addr[i]) != 0) non_null_octets++;
            }
#else    /* macOS and *BSD */
            if (ifaptr->ifa_addr->sa_family != AF_LINK) continue;
            ptr = (unsigned char *) LLADDR((struct sockaddr_dl *) ifaptr->ifa_addr);
            for (int i= 0; i < 6 ; i++) {
                if ((octet[i] = *ptr) != 0) non_null_octets++;
                ptr++;
            }
#endif
            if (non_null_octets) {
                mac_address.erase();
                char str[3];
                for (int i = 0; i < 6 ; i++) {
                    sprintf(str,"%02x", octet[i]);
                    mac_address = mac_address + str;
                    if (i < 5) mac_address = mac_address + ":";
                }
                break;
            }
        }
    }
    freeifaddrs(ifap);
    return mac_address;
}

static video_init_func_t find_video_init_func(const char *name) {
    for (int i = 0; i < sizeof(video_renderers)/sizeof(video_renderers[0]); i++) {
        if (!strcmp(name, video_renderers[i].name)) {
            return video_renderers[i].init_func;
        }
    }
    return NULL;
}

static audio_init_func_t find_audio_init_func(const char *name) {
    for (int i = 0; i < sizeof(audio_renderers)/sizeof(audio_renderers[0]); i++) {
        if (!strcmp(name, audio_renderers[i].name)) {
            return audio_renderers[i].init_func;
        }
    }
    return NULL;
}

void print_info(char *name) {
    printf("RPiPlay %s: An open-source AirPlay mirroring server for Raspberry Pi\n", VERSION);
    printf("Usage: %s [-n name] [-b (on|auto|off)] [-r (90|180|270)] [-l] [-a (hdmi|analog|off)] [-vr renderer] [-ar renderer]\n", name);
    printf("Options:\n");
    printf("-n name               Specify the network name of the AirPlay server\n");
    printf("-b (on|auto|off)      Show black background always, only during active connection, or never\n");
    printf("-r (90|180|270)       Specify image rotation in multiples of 90 degrees\n");
    printf("-f (horiz|vert|both)  Specify image flipping (horiz = horizontal, vert = vertical, both = both)\n");
    printf("-l                    Enable low-latency mode (disables render clock)\n");
    printf("-a (hdmi|analog|off)  Set audio output device\n");
    printf("-vr renderer          Set video renderer to use. Available renderers:\n");
    for (int i = 0; i < sizeof(video_renderers)/sizeof(video_renderers[0]); i++) {
        printf("    %s: %s%s\n", video_renderers[i].name, video_renderers[i].description, i == 0 ? " [Default]" : "");
    }
    printf("-ar renderer          Set audio renderer to use. Available renderers:\n");
    for (int i = 0; i < sizeof(audio_renderers)/sizeof(audio_renderers[0]); i++) {
        printf("    %s: %s%s\n", audio_renderers[i].name, audio_renderers[i].description, i == 0 ? " [Default]" : "");
    }
    printf("-d                    Enable debug logging\n");
    printf("-v/-h                 Displays this help and version information\n");
}

int main(int argc, char *argv[]) {
#ifdef RPIPLAY_INTEGRATED
    // Preserve explicit choices from the supervisor or the app's service.
    setenv("RPIPLAY_MODE", "hybrid", 0);
    if (geteuid() == 0) {
        setenv("RPIPLAY_RELOCK_TEST", "1", 0);
        setenv("RPIPLAY_PEERSX_TEST", "1", 0);
    } else {
        // AirPlay 2 group timing needs ports 319 and 320, refused without root.
        setenv("RPIPLAY_REALTIME_ONLY", "1", 0);
    }
#endif
    init_signals();

    /* Redirected stdout is block-buffered; keep the RTSP log readable while
     * a session is being diagnosed. */
    setvbuf(stdout, NULL, _IOLBF, 0);
    
    std::string server_name = DEFAULT_NAME;
    std::vector<char> server_hw_addr = DEFAULT_HW_ADDRESS;
    bool debug_log = DEFAULT_DEBUG_LOG;

    video_renderer_config_t video_config;
    video_config.background_mode = DEFAULT_BACKGROUND_MODE;
    video_config.low_latency = DEFAULT_LOW_LATENCY;
    video_config.rotation = DEFAULT_ROTATE;
    video_config.flip = DEFAULT_FLIP;
    
    audio_renderer_config_t audio_config;
    audio_config.device = DEFAULT_AUDIO_DEVICE;
    audio_config.low_latency = DEFAULT_LOW_LATENCY;
    
    // Default to the best available renderer
    video_init_func = video_renderers[0].init_func;
    audio_init_func = audio_renderers[0].init_func;

    // Parse arguments
    for (int i = 1; i < argc; i++) {
        std::string arg(argv[i]);
        if (arg == "-n") {
            if (i == argc - 1) continue;
            server_name = std::string(argv[++i]);
        } else if (arg == "-b") {
            // For backwards-compatibility, make just -b disable the background
            if (i == argc - 1 || argv[i + 1][0] == '-') {
                video_config.background_mode = BACKGROUND_MODE_OFF;
                continue;
            }

            std::string background_mode(argv[++i]);
            video_config.background_mode = background_mode == "off" ? BACKGROUND_MODE_OFF :
                                           background_mode == "auto" ? BACKGROUND_MODE_AUTO :
                                           BACKGROUND_MODE_ON;
        } else if (arg == "-a") {
            if (i == argc - 1) continue;
            std::string audio_device_name(argv[++i]);
            audio_config.device = audio_device_name == "hdmi" ? AUDIO_DEVICE_HDMI :
                                  audio_device_name == "analog" ? AUDIO_DEVICE_ANALOG :
                                  AUDIO_DEVICE_NONE;
        } else if (arg == "-l") {
            video_config.low_latency = !video_config.low_latency;
            audio_config.low_latency = !audio_config.low_latency;
        } else if (arg == "-r") {
            video_config.rotation = atoi(argv[++i]);
        } else if (arg == "-f") {
            if (i == argc - 1) continue;
            std::string flip_type(argv[++i]);
            video_config.flip = flip_type == "horiz" ? FLIP_HORIZONTAL :
                                flip_type == "vert" ? FLIP_VERTICAL :
                                flip_type == "both" ? FLIP_BOTH :
                                FLIP_NONE;
        } else if (arg == "-d") {
            debug_log = !debug_log;
        } else if (arg == "-vr") {
            if (i == argc - 1) {
                fprintf(stderr, "Error: You must supply the name of a video renderer after the -vr argument.\n");
                exit(1);
            }
            video_init_func = find_video_init_func(argv[++i]);
            if (!video_init_func) {
                fprintf(stderr, "Error: Unable to locate video renderer \"%s\".\n", argv[i]);
                exit(1);
            }
        } else if (arg == "-ar") {
            if (i == argc - 1) {
                fprintf(stderr, "Error: You must supply the name of an audio renderer after the -ar argument.\n");
                exit(1);
            }
            audio_init_func = find_audio_init_func(argv[++i]);
            if (!audio_init_func) {
                fprintf(stderr, "Error: Unable to locate audio renderer \"%s\".\n", argv[i]);
                exit(1);
            }
        } else if (arg == "-h" || arg == "-v") {
            print_info(argv[0]);
            exit(0);
        }
    }

    std::string mac_address = find_mac();
    if (!mac_address.empty()) {
        server_hw_addr.clear();
        parse_hw_addr(mac_address, server_hw_addr);
    }

#ifdef RPIPLAY_CLASSIC
    // Spawn before creating threads or opening any of the main receiver's sockets.
    if (audio_config.device != AUDIO_DEVICE_NONE) classic_start(server_name);
#endif
    if (start_server(server_hw_addr, server_name, debug_log, &video_config, &audio_config) != 0) {
#ifdef RPIPLAY_CLASSIC
        classic_stop();
#endif
        return 1;
    }

    while (running) {
        sleep(1);
#ifdef RPIPLAY_CLASSIC
        classic_check();
#endif
    }

#ifdef RPIPLAY_CLASSIC
    classic_stop();
#endif
#ifdef RPIPLAY_WEBOS
    // Withdraw services on the main thread. Keep the renderer's fast exit
    // so shutdown never waits for an active webOS playback pipeline.
    dnssd_unregister_raop(dnssd);
    dnssd_unregister_airplay(dnssd);
    dnssd_unregister_hap(dnssd);
    _exit(0);
#else
    LOGI("Stopping...");
    stop_server();
#endif
}

// Server callbacks
extern "C" void conn_init(void *cls) {
    if (video_renderer) video_renderer->funcs->update_background(video_renderer, 1);
}

extern "C" void conn_destroy(void *cls) {
    if (video_renderer) video_renderer->funcs->update_background(video_renderer, -1);
}

extern "C" void output_reset(void *cls) {
    if (video_renderer) video_renderer->funcs->update_background(video_renderer, 0);
}

extern "C" void audio_process(void *cls, raop_ntp_t *ntp, aac_decode_struct *data) {
    if (audio_renderer != NULL) {
        if (audio_renderer->funcs->set_format)
            audio_renderer->funcs->set_format(audio_renderer, data->format, data->spf);
        audio_renderer->funcs->render_buffer(audio_renderer, ntp, data->data, data->data_len, data->pts);
    }
}

extern "C" void video_process(void *cls, raop_ntp_t *ntp, h264_decode_struct *data) {
    if (video_renderer != NULL) {
        video_renderer->funcs->render_buffer(video_renderer, ntp, data->data, data->data_len, data->pts, data->frame_type);
        data->want_key = (data->frame_type & 1) && video_renderer->funcs->wants_key &&
            video_renderer->funcs->wants_key(video_renderer);
    }
}

extern "C" void audio_flush(void *cls) {
    if (audio_renderer) audio_renderer->funcs->flush(audio_renderer);
}

extern "C" void video_end(void *cls) {
    if (video_renderer && video_renderer->funcs->mirror_end) video_renderer->funcs->mirror_end(video_renderer);
}

extern "C" void video_flush(void *cls) {
    if (video_renderer) video_renderer->funcs->flush(video_renderer);
}

static int video_control(void *, video_control_t *control) {
    return video_renderer && video_renderer->funcs->control &&
        video_renderer->funcs->control(video_renderer, control);
}

extern "C" void video_play_url(void *cls, const char *url, double start_position) {
    if (video_renderer && video_renderer->funcs->play_url)
        video_renderer->funcs->play_url(video_renderer, url, start_position);
}

extern "C" void audio_set_volume(void *cls, float volume) {
    if (audio_renderer != NULL) {
        audio_renderer->funcs->set_volume(audio_renderer, volume);
    }
}

extern "C" float audio_get_volume(void *cls) {
    if (audio_renderer != NULL && audio_renderer->funcs->get_volume) {
        return audio_renderer->funcs->get_volume(audio_renderer);
    }
    return 0.0f;
}

/* Provided by a renderer that can put the code on screen (webOS: the player
 * page); without one the code only goes to the log. */
extern "C" void webos_show_pin(const char *pin) __attribute__((weak));
/* Optional DIAL/SSDP responder (webos-build/dial.c, opt-in RPIPLAY_DIAL). */
extern "C" void webos_dial_start(const char *name, const unsigned char *hw, int hwlen) __attribute__((weak));

extern "C" void display_pin(void *cls, const char *pin) {
    if (pin) LOGI("AirPlay code: %s", pin);
    if (webos_show_pin) webos_show_pin(pin);
}

extern "C" void log_callback(void *cls, int level, const char *msg) {
    switch (level) {
        case LOGGER_DEBUG: {
            LOGD("%s", msg);
            break;
        }
        case LOGGER_WARNING: {
            LOGW("%s", msg);
            break;
        }
        case LOGGER_INFO: {
            LOGI("%s", msg);
            break;
        }
        case LOGGER_ERR: {
            LOGE("%s", msg);
            break;
        }
        default:
            break;
    }

}

int start_server(std::vector<char> hw_addr, std::string name, bool debug_log,
                 video_renderer_config_t const *video_config, audio_renderer_config_t const *audio_config) {
    raop_callbacks_t raop_cbs;
    memset(&raop_cbs, 0, sizeof(raop_cbs));
    raop_cbs.conn_init = conn_init;
    raop_cbs.conn_destroy = conn_destroy;
    raop_cbs.output_reset = output_reset;
    raop_cbs.audio_process = audio_process;
    raop_cbs.video_process = video_process;
    raop_cbs.audio_flush = audio_flush;
    raop_cbs.video_flush = video_flush;
    raop_cbs.video_end = video_end;
    raop_cbs.video_play_url = video_play_url;
#ifdef RPIPLAY_WEBOS
    raop_cbs.video_control = video_control;
#endif
    raop_cbs.audio_set_volume = audio_set_volume;
    raop_cbs.audio_get_volume = audio_get_volume;
    raop_cbs.display_pin = display_pin;

    /* Access control, from the environment:
     *   RPIPLAY_ACCESS   open (default) | pin: a code on screen, once per
     *                    device | pin-always: a code every session |
     *                    password: RPIPLAY_PASSWORD, typed on the device
     *   RPIPLAY_PAIRED   file listing paired devices (pin and password modes)
     *   RPIPLAY_KEYFILE  file keeping the receiver's pairing key (read by
     *                    raop_init; without it, devices must pair again
     *                    after every restart)
     *   RPIPLAY_MFI_SAP_DIR  directory with identity.pk8 + certificate.p7b
     *                    (a licensed MFi key pair, DiPlay layout); answers
     *                    POST /auth-setup for protected audio and advertises
     *                    feature bit 26 only when a method=1 M4 signer is
     *                    also configured (below). Kept out of git like all keys.
     *   RPIPLAY_MFI_KEY / RPIPLAY_MFI_CERT  PEM private key and cert file for the
     *                    pair-setup MFi (method=1) M4 signature (mfi_m4_encrypt).
     *   RPIPLAY_MFI_ORACLE  external MFi signer for that same M4: a shell command
     *                    that takes one 64-hex SHA-256(challenge) argument and
     *                    prints the 64-byte raw r||s signature in hex (e.g.
     *                    "ssh <signer-host> <signer-command> sign"). This
     *                    oracle/proxy keeps the key off this host and was how
     *                    the MFi channel was tested. Paired with a Software
     *                    Authentication cert in RPIPLAY_MFI_CERT, it passes
     *                    AirPlaySender's MFAACertificateManager check, which a
     *                    DiPlay cert does not. */
    const char *mfi_dir = getenv("RPIPLAY_MFI_SAP_DIR");
    if (mfi_dir && *mfi_dir) {
        if (mfi_sap_load_dir(mfi_dir))
            LOGE("RPIPLAY_MFI_SAP_DIR=%s: no valid P-256 identity.pk8 + "
                 "certificate.p7b pair; DRM audio stays off", mfi_dir);
        else if (!hap_pairing_mfi_m4_available())
            LOGI("MFi-SAP identity loaded from %s: /auth-setup enabled, but no "
                 "pair-setup M4 signer (RPIPLAY_MFI_KEY/CERT or RPIPLAY_MFI_ORACLE): "
                 "MFi capability stays off", mfi_dir);
        else
            LOGI("MFi-SAP identity loaded from %s: /auth-setup and MFi pairing enabled", mfi_dir);
    }
    const char *access_env = getenv("RPIPLAY_ACCESS");
    const char *password = getenv("RPIPLAY_PASSWORD");
    std::string access_name = access_env ? access_env : "open";
    int access = RAOP_ACCESS_OPEN;
    if (access_name == "pin") access = RAOP_ACCESS_PIN;
    else if (access_name == "pin-always") access = RAOP_ACCESS_PIN_ALWAYS;
    else if (access_name == "password" && password && *password) access = RAOP_ACCESS_PASSWORD;
    else if (access_name != "open") {
        LOGE("RPIPLAY_ACCESS=%s not understood (or no RPIPLAY_PASSWORD): AirPlay is open", access_name.c_str());
    }

    /* AirPlay dialect, from RPIPLAY_MODE:
     *   ap1 (default)  plaintext RTSP + FairPlay AES-CTR mirror
     *   ap2            advertise AirPlay 2, ChaCha20-Poly1305 mirror when paired
     *   hybrid         advertise both; pick ChaCha when paired, else AES      */
    const char *mode_env = getenv("RPIPLAY_MODE");
    std::string mode_name = mode_env ? mode_env : "ap1";
    int mode = RAOP_MODE_AP1;
    if (mode_name == "ap2" || mode_name == "2") mode = RAOP_MODE_AP2;
    else if (mode_name == "hybrid" || mode_name == "both") mode = RAOP_MODE_HYBRID;
    else if (mode_name != "ap1" && mode_name != "1" && mode_name != "current")
        LOGE("RPIPLAY_MODE=%s not understood (use ap1, ap2 or hybrid): AirPlay 1", mode_name.c_str());

#ifdef RPIPLAY_WEBOS
    mirror_profile_init(mode != RAOP_MODE_AP1);
    const char *buffered = getenv("RPIPLAY_BUFFERED_AUDIO");
#ifdef RPIPLAY_MUSIC_TEST
    if (!buffered) buffered = "1";
#endif
    // Unprivileged receivers can try real-time ALAC without the PTP listener.
    bool realtime_only = false;
#ifdef RPIPLAY_WITH_ALAC
    const char *realtime = getenv("RPIPLAY_REALTIME_ONLY");
    realtime_only = mode != RAOP_MODE_AP1 && geteuid() != 0 &&
                    realtime && !strcmp(realtime, "1");
    if (realtime_only) LOGI("AirPlay 2 audio: real-time ALAC (NTP only)");
#endif
    if (!realtime_only && mode != RAOP_MODE_AP1 && buffered && !strcmp(buffered, "1")) {
        raop_cbs.buffered_start = [](void *, buffered_session_t *s, ptp_t *clock) -> void * {
            return buffered_worker_start(video_renderer, s, clock);
        };
        raop_cbs.buffered_stop = buffered_worker_stop;
        raop_cbs.buffered_device_volume = audio_config->device != AUDIO_DEVICE_NONE;
        raop_cbs.buffered_formats = 3ULL << 22; // AAC-LC at 44.1 and 48 kHz
#ifdef RPIPLAY_WITH_ALAC
        raop_cbs.buffered_formats |= buffered_format_mask();
#endif
    }
    if (audio_config->device != AUDIO_DEVICE_NONE) {
        raop_cbs.volume_watch_start = volume_watch_start;
        raop_cbs.volume_watch_stop = volume_watch_stop;
    }
#ifdef RPIPLAY_WITH_ALAC
    if (realtime_only || raop_cbs.buffered_start ||
        (mode == RAOP_MODE_AP1 && audio_config->device != AUDIO_DEVICE_NONE)) {
        raop_cbs.music_open = [](int codec, unsigned rate, unsigned spf, unsigned bits) -> void * {
            return realtime_view_open(video_renderer, codec, rate, spf, bits);
        };
        raop_cbs.music_coverart = realtime_view_coverart;
        raop_cbs.music_bind_remote = realtime_view_bind_remote;
        raop_cbs.music_reserve = realtime_view_reserve;
        raop_cbs.music_metadata = realtime_view_metadata;
        raop_cbs.music_progress = realtime_view_progress;
        raop_cbs.music_packet = realtime_view_packet;
        raop_cbs.music_packet_at = realtime_view_packet_at;
        raop_cbs.music_clock = realtime_view_clock;
        raop_cbs.music_tick = realtime_view_tick;
        raop_cbs.music_flush = realtime_view_flush;
        raop_cbs.music_close = realtime_view_close;
    }
#endif
#endif
    raop = raop_init(10, &raop_cbs);
    if (raop == NULL) {
        LOGE("Error initializing raop!");
        return -1;
    }

    raop_set_log_callback(raop, log_callback, NULL);
    raop_set_log_level(raop, debug_log ? RAOP_LOG_DEBUG : LOGGER_INFO);
    raop_set_access(raop, access, password, getenv("RPIPLAY_PAIRED"));
    raop_set_mode(raop, mode);
#ifdef RPIPLAY_WEBOS
    raop_set_tv_model(raop, mirror_profile_tv_model());
#endif
    /* Mac Music's classic audio route, beside video links and mirroring.
     * Open access only: the route is untested with a code or password.
     * RPIPLAY_AP1_MUSIC=0 turns it off. */
    const char *ap1_music = getenv("RPIPLAY_AP1_MUSIC");
    const int classic = access == RAOP_ACCESS_OPEN && !(ap1_music && !strcmp(ap1_music, "0")) &&
                        raop_set_classic_audio(raop, 1);
    if (classic) LOGI("AirPlay 1 music: on");
    switch (access) {
        case RAOP_ACCESS_PIN: LOGI("AirPlay access: a code on the TV, once per device"); break;
        case RAOP_ACCESS_PIN_ALWAYS: LOGI("AirPlay access: a code on the TV every session"); break;
        case RAOP_ACCESS_PASSWORD: LOGI("AirPlay access: password"); break;
        default: break;
    }

    render_logger = logger_init();
    logger_set_callback(render_logger, log_callback, NULL);
    logger_set_level(render_logger, debug_log ? LOGGER_DEBUG : LOGGER_INFO);

    if (video_config->low_latency) logger_log(render_logger, LOGGER_INFO, "Using low-latency mode");

    if ((video_renderer = video_init_func(render_logger, video_config)) == NULL) {
        LOGE("Could not init video renderer");
        return -1;
    }

    if (audio_config->device == AUDIO_DEVICE_NONE) {
        LOGI("Audio disabled");
    } else if ((audio_renderer = audio_init_func(render_logger, video_renderer, audio_config)) ==
               NULL) {
        LOGE("Could not init audio renderer");
        return -1;
    }

    if (video_renderer) video_renderer->funcs->start(video_renderer);
    if (audio_renderer) audio_renderer->funcs->start(audio_renderer);

    /* Fixed ports keep iOS's mDNS cache valid across receiver restarts;
     * 7000/7001 are the conventional AirPlay pair. Fall back to an ephemeral
     * port if 7000 is already taken. */
    unsigned short port = 7000;
    if (raop_start(raop, &port) <= 0) {
        LOGE("Port 7000 unavailable, using an ephemeral port");
        port = 0;
        raop_start(raop, &port);
    }
    raop_set_port(raop, port);

    /* Optional diagnostic suffix (RPIPLAY_ADVERT_SUFFIX). Normal operation
     * uses the receiver's real name and MAC so the TV shows up under its
     * proper identity. */
    const bool tv = getenv("RPIPLAY_PROFILE") &&
                    (!strcmp(getenv("RPIPLAY_PROFILE"), "tv") ||
                     !strcmp(getenv("RPIPLAY_PROFILE"), "video"));
    std::string svc_name = name;
    const char *sfx = getenv("RPIPLAY_ADVERT_SUFFIX");
    if (sfx && *sfx)
        svc_name += sfx;

    int error;
    dnssd = dnssd_init(svc_name.c_str(), strlen(svc_name.c_str()),
                       hw_addr.data(), hw_addr.size(), &error);
    if (error) {
        LOGE("Could not initialize dnssd library!");
        return -2;
    }

    raop_set_dnssd(raop, dnssd);
    dnssd_set_features(dnssd, raop_get_features_txt(raop));
    dnssd_set_classic(dnssd, classic);
    // Use matching AirPlay 2 features and source version on the RAOP record.
    dnssd_set_buffered(dnssd, raop_cbs.buffered_formats != 0 || raop_cbs.music_open);
    dnssd_set_profile(dnssd, tv, raop_get_model(raop),
                      tv ? "0x644" : "0x4", raop_get_srcvers(raop));
    dnssd_set_access(dnssd, access == RAOP_ACCESS_OPEN ? 0 : access == RAOP_ACCESS_PASSWORD ? 2 :
                     raop_get_mode(raop) == RAOP_MODE_AP1 ? 1 : access == RAOP_ACCESS_PIN ? 3 : 4);

    /* Both listeners belong to this receiver. Publish their actual bound
     * ports with the same device ID and name, including on port fallback. */
    if (!tv)
        dnssd_register_raop(dnssd, port);
    dnssd_register_airplay(dnssd, raop_get_airplay_port(raop));
    if (tv)
        dnssd_register_hap(dnssd, raop_get_airplay_port(raop));

    if (webos_dial_start)
        webos_dial_start(name.c_str(), (const unsigned char *) hw_addr.data(), (int) hw_addr.size());

    return 0;
}

int stop_server() {
    raop_destroy(raop);
    dnssd_unregister_raop(dnssd);
    dnssd_unregister_airplay(dnssd);
    dnssd_unregister_hap(dnssd);
    // If we don't destroy these two in the correct order, we get a deadlock from the ilclient library
    if (audio_renderer) audio_renderer->funcs->destroy(audio_renderer);
    if (video_renderer) video_renderer->funcs->destroy(video_renderer);
    logger_destroy(render_logger);
    return 0;
}
