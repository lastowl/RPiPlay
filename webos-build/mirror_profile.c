/* Selected before discovery, then again when the quality file changes. Device model is the TV's Luna property,
 * never the AirPlay identity or the DIAL model string. */
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include "mirror_test.h"
#include "webos_av.h"
#include "audio_profile.h"

static enum mirror_probe profile_selected = MIRROR_HD60;
static int multicodec;
static int automatic;
static int profile_width, profile_timing, profile_fps = 60;
enum lg_model { LG_UNKNOWN, LG_49UF850V, LG_49UF850V_ZB };
static enum lg_model known;
static pthread_mutex_t choosing = PTHREAD_MUTEX_INITIALIZER;
static char current[8];     /* the file's choice in use, empty without one */

static int prefers_omx;
static char tv_model[64];

const char *mirror_profile_tv_model(void) {
    return tv_model;
}

int webos_audio_prefers_omx(void) {
    return prefers_omx;
}

/* The model name from Luna's reply, empty if missing or too long. */
static void model_name(const char *reply, char *out, size_t size) {
    *out = 0;
    const char *key = strstr(reply, "\"modelName\"");
    if (!key) return;
    key += strlen("\"modelName\"");
    key += strspn(key, " \t");
    if (*key++ != ':') return;
    key += strspn(key, " \t");
    if (*key++ != '"') return;
    size_t n = strcspn(key, "\"");
    if (key[n] != '"' || n >= size) return;
    memcpy(out, key, n);
    out[n] = 0;
}

/* Mirroring sizes and timing were measured on these exact models. */
static enum lg_model tested_model(const char *model) {
    if (!strcmp(model, "49UF850V-ZB")) return LG_49UF850V_ZB;
    if (!strcmp(model, "49UF850V")) return LG_49UF850V;
    return LG_UNKNOWN;
}

/* The setting, from a file of ours so that it can change while we run. */
static int quality_file(char out[8]) {
    const char *path = getenv("RPIPLAY_MIRROR_QUALITY_FILE");
    int fd = path && *path ? open(path, O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK) : -1;
    if (fd < 0) return 0;
    struct stat st;
    char text[10];
    ssize_t n = -1;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 022))
        n = read(fd, text, sizeof(text));
    close(fd);
    if (n > 0 && text[n-1] == '\n') n--;
    if (n < 1 || n > 8) return 0;
    static const char *const names[] = {"auto", "hd60", "qhd60", "fit60", "uhd30", "hevc60",
                                        "wide59", "hevc51", "full42", "adaptive", "hevc30"};
    for (size_t i = 0; i < sizeof(names)/sizeof(*names); i++)
        if (strlen(names[i]) == (size_t)n && !memcmp(names[i], text, n)) {
            memcpy(out, text, n);
            if (n < 8) out[n] = 0;
            return 1;
        }
    return 0;
}

static void choose(const char *choice, int ap2) {
    enum mirror_probe selected = MIRROR_HD60;
    int saved_width = 0, saved_timing = 0, saved_fps = 60;
    int adaptive = choice && !strcmp(choice,"adaptive");
    automatic = !choice || !strcmp(choice,"auto") ||
                (adaptive && (!ap2 || known != LG_49UF850V_ZB));
    if (automatic) {
        if (known && ap2) selected = MIRROR_QHD60;
    } else if (adaptive) {
        /* Same overscanned UHD offer as hevc60. Choose on each new SPS. */
        selected = MIRROR_HEVC60;
        saved_timing = MIRROR_TIMING_ADAPTIVE;
    } else if (!strcmp(choice,"uhd30")) selected = MIRROR_UHD30;
    else if (ap2 && !strcmp(choice,"qhd60")) selected = MIRROR_QHD60;
    else if (ap2 && !strcmp(choice,"hevc60")) selected = MIRROR_HEVC60;
    else if (ap2 && !strcmp(choice,"hevc30")) {
        /* 4K within the decoder's rate. Large sizes labelled 60 fps still
         * need the timing hint on the model it was tested on. */
        selected = MIRROR_HEVC60;
        saved_fps = 30;
        if (known == LG_49UF850V_ZB) saved_timing = MIRROR_TIMING_ADAPTIVE;
    } else if (ap2 && !strcmp(choice,"fit60")) {
        selected = MIRROR_HEVC60;
        saved_width = 3168;
    } else if (ap2 && !strcmp(choice,"wide59")) {
        selected = MIRROR_HEVC60;
        saved_width = 3200;
        saved_timing = 59;
    } else if (ap2 && !strcmp(choice,"hevc51")) {
        selected = MIRROR_HEVC60;
        /* Overscan on the UHD offer produces 3456-wide landscape on iPhone. */
        saved_timing = 51;
    } else if (ap2 && !strcmp(choice,"full42")) {
        selected = MIRROR_HEVC60;
        saved_width = 3840;
        saved_timing = 42;
    }
    printf("[mirror-profile] model=%s mode=%s quality=%s\n",
           known ? "49UF850V" : "unverified", ap2 ? "ap2-capable" : "ap1",
           (saved_timing || saved_width || saved_fps != 60) ? choice : selected==MIRROR_QHD60 ? "1440p60 HEVC" :
           selected==MIRROR_HEVC60 ? "2160p60 HEVC experimental" :
           selected==MIRROR_UHD30 ? "2160p30 AVC" : "1080p60 AVC");
    fflush(stdout);
    __atomic_store_n(&profile_width, saved_width, __ATOMIC_RELAXED);
    __atomic_store_n(&profile_timing, saved_timing, __ATOMIC_RELAXED);
    __atomic_store_n(&profile_fps, saved_fps, __ATOMIC_RELAXED);
    __atomic_store_n(&profile_selected, selected, __ATOMIC_RELAXED);
}

static void choose_file(const char file[8], int ap2) {
    char choice[9] = {0};
    memcpy(choice, file, 8);
    memcpy(current, file, 8);
    choose(choice, ap2);
}

void mirror_profile_init(int ap2) {
    char reply[256] = {0}, file[8] = {0}, *model = tv_model;
    *model = 0;
    if (webos_bus_call("luna://com.webos.service.tv.systemproperty/getSystemInfo",
                           "{\"keys\":[\"modelName\"]}", reply, sizeof(reply), 2500))
        model_name(reply, model, sizeof(tv_model));
    known = tested_model(model);
    prefers_omx = audio_profile_prefers_omx(model);
    multicodec = ap2;
    memset(current, 0, sizeof(current));
    if (quality_file(file)) choose_file(file, ap2);
    else choose(getenv("RPIPLAY_MIRROR_QUALITY"), ap2);
}

/* Called for every /info and a few times a second while mirroring. An
 * unchanged file keeps what mirror_profile_fallback() decided. */
void mirror_profile_refresh(void) {
    char file[8] = {0};
    if (!quality_file(file)) return;
    pthread_mutex_lock(&choosing);
    if (memcmp(file, current, sizeof(file))) choose_file(file, multicodec);
    pthread_mutex_unlock(&choosing);
}

/* An active diagnostic replaces all saved overrides, including a zero
 * width (overscan on) or rate (use the original HEVC timing). */
int mirror_profile_width(void) {
    int width;
    if (!multicodec) return 0;
    return mirror_read_test_profile(&width, NULL) ? width : __atomic_load_n(&profile_width, __ATOMIC_RELAXED);
}

int mirror_profile_timing(void) {
    int timing;
    if (!multicodec) return 0;
    return mirror_read_test_profile(NULL, &timing) ? timing : __atomic_load_n(&profile_timing, __ATOMIC_RELAXED);
}

/* The rate to offer with an HEVC profile. A diagnostic keeps 60. */
int mirror_profile_fps(void) {
    return !multicodec || mirror_test_profile() ? 60 : __atomic_load_n(&profile_fps, __ATOMIC_RELAXED);
}

enum mirror_probe mirror_profile(void) {
    enum mirror_probe test = mirror_test_profile();
    if (!multicodec && (test==MIRROR_HEVC60 || test==MIRROR_QHD60))
        return MIRROR_HD60;
    return test ? test : __atomic_load_n(&profile_selected, __ATOMIC_RELAXED);
}

/* The event bridge reports one LG JSON object, possibly with whitespace.
 * Ignore generic HTML media errors, stalls and unrelated UMS messages. */
static int event_field(const char *event, const char *key, const char *value) {
    const char *p = strstr(event, key);
    if (!p) return 0;
    p += strlen(key);
    p += strspn(p, " \t\r\n");
    if (*p++ != ':') return 0;
    p += strspn(p, " \t\r\n");
    if (strncmp(p, value, strlen(value))) return 0;
    p += strlen(value);
    p += strspn(p, " \t\r\n");
    return *p == ',' || *p == '}';
}

int mirror_playback_error(const char *message) {
    return !strncmp(message, "umsmediainfo ", sizeof("umsmediainfo ")-1)
        && event_field(message, "\"type\"", "\"error\"")
        && event_field(message, "\"errorCode\"", "100")
        && event_field(message, "\"errorText\"", "\"Playing error\"");
}

/* Published after teardown. Discovery and /info read this concurrently.
 * A receiver restart re-evaluates Auto without editing saved preferences. */
int mirror_profile_fallback(void) {
    enum mirror_probe expected = MIRROR_QHD60;
    if (!automatic || mirror_test_profile()) return 0;
    return __atomic_compare_exchange_n(&profile_selected, &expected, MIRROR_HD60,
                                       0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}
