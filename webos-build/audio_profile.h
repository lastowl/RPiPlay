#ifndef RPIPLAY_AUDIO_PROFILE_H
#define RPIPLAY_AUDIO_PROFILE_H
#include <stddef.h>
#include <string.h>

/* TVs where Auto should start music on OpenMAX, with PulseAudio as the
 * fallback. Named without the screen size, and matched as a prefix. */
static inline int audio_profile_prefers_omx(const char *model) {
    static const char *const families[] = {
        /* Measured on a 49UF850V-ZB, webOS 2.2.3. PulseAudio gives the sound
         * hardware one 93 ms buffer: after a single late refill the hardware
         * runs past the end and PulseAudio stays stuck, whatever buffer we ask
         * it for. Other sizes are assumed to match and are not tested. */
        "UF850",
    };
    if (!model) return 0;
    model += strspn(model, "0123456789");
    for (size_t i = 0; i < sizeof(families)/sizeof(*families); i++)
        if (!strncmp(model, families[i], strlen(families[i]))) return 1;
    return 0;
}

/* The same for the TV we run on. Set once, before any stream starts. */
int webos_audio_prefers_omx(void);
#endif
