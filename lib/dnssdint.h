#ifndef DNSSDINT_H
#define DNSSDINT_H
#include <stdio.h>

#define RAOP_TXTVERS "1"
#define RAOP_CH "2"             /* Audio channels: 2 */
#define RAOP_CN "0,1,2,3"           /* Audio codec: PCM, ALAC, AAC, AAC ELD */
#define RAOP_ET "0,3"             /* Encryption type: None, FairPlay */
#define RAOP_VV "2"
#ifndef RPIPLAY_AUDIO_ONLY
#define AP1_VIDEO_FEATURES "0x5A7FEEF7"   /* without bit 12, FairPlay SAPv2.5 */
#define RAOP_FT "0x5A7FEEE6"
#else
#define RAOP_FT "0x5A7FCE40,0x1C"   /* the AirPlay 1 mask without AIRPLAY_VIDEO_BITS */
#endif
#define RAOP_RHD "5.6.0.0"
#define RAOP_SF "0x4"
#define RAOP_SV "false"
#define RAOP_DA "true"
#define RAOP_SR "44100"         /* Sample rate: 44100 */
#define RAOP_SS "16"            /* Sample size: 16 */
#define RAOP_VS "220.68"
#define RAOP_TP "UDP"           /* Transport protocol. Possible values: UDP or TCP or TCP,UDP */
#define RAOP_MD "0,1,2"         /* Metadata: text, artwork, progress */
#define RAOP_VN "65537"
#define RAOP_PK "b07727d6f6cd6e08b58ede525ec3cdeaa252ad9f683feb212ef8a205246554e7"

#define AIRPLAY_FEATURES RAOP_FT
#define AIRPLAY_SRCVERS "220.68"
#define AIRPLAY_FLAGS "0x4"
#define AIRPLAY_VV "2"
#define AIRPLAY_PK "b07727d6f6cd6e08b58ede525ec3cdeaa252ad9f683feb212ef8a205246554e7"
#define AIRPLAY_PI "2e388006-13ba-4041-9a67-25dd4a43d536"

#ifndef RPIPLAY_AUDIO_ONLY
/* Values the LG receiver's AirPlay server exposes (from the native binary:
 * sdk/build/sourceVersion/firmwareBuildDate and the Bonjour TXT fields). */
#define AIRPLAY_MODEL "AppleTV2,1"
#define AIRPLAY_MANUFACTURER "LG Electronics"
#define AIRPLAY_SDK "AirPlay;2.3.1-f.1"
#define AIRPLAY_BUILD "25.06"
#define AIRPLAY_FW_DATE "Apr 15 2026"
#define AIRPLAY_OSVERS "2.2.3"
#define AIRPLAY_OSNAME "webOS"
#define AIRPLAY_OSBUILD "12B435"
#define AIRPLAY_HAP_MODEL "WEBOS"
#else
/* A speaker that claims to be nobody's product. The SDK version is
 * Apple's and belongs to the 377.25.06 source version. */
#define AIRPLAY_MODEL "Speaker1,1"
#define AIRPLAY_MANUFACTURER "RPiPlay"
#define AIRPLAY_SDK "AirPlay;2.3.1-f.1"
#define AIRPLAY_BUILD "1.0"
#define AIRPLAY_FW_DATE "Dec 25 2026"
#define AIRPLAY_OSVERS "1.0"
#define AIRPLAY_OSNAME "Linux"
#define AIRPLAY_OSBUILD AIRPLAY_BUILD
#define AIRPLAY_HAP_MODEL AIRPLAY_MODEL

/* What a speaker must not offer. Bits 0 to 5: URL video, photos, FairPlay
 * video, video volume, HLS and slideshow. 7 and 8: mirroring and its rotation.
 * 13: photo caching. 33: video play queue. 42: HEVC mirroring. 49: video v2. */
#define AIRPLAY_VIDEO_BITS (0x21BFULL | 1ULL << 33 | 1ULL << 42 | 1ULL << 49)
#endif

/* The pairing identity. Speakers share a network, so each gets its own. */
static inline const char *airplay_pi(char out[37], const char *hw_addr, int length) {
#ifdef RPIPLAY_AUDIO_ONLY
    if (hw_addr && length == 6) {
        const unsigned char *a = (const unsigned char *)hw_addr;
        snprintf(out, 37, "%.24s%02x%02x%02x%02x%02x%02x", AIRPLAY_PI,
                 a[0], a[1], a[2], a[3], a[4], a[5]);
        return out;
    }
#endif
    (void)out; (void)hw_addr; (void)length;
    return AIRPLAY_PI;
}

/* dnssd_set_access: 0 open, 1 code (AirPlay 1), 2 password, 3 code once per
 * device, 4 code every time. The bits match statusFlags in /info: bit3 a code
 * every time, bit9 pair once, bit7 a password. With bit3 iOS asks for a new
 * code without checking whether it is already paired. */
static inline int access_is_code(int access) { return access == 1 || access > 2; }
static inline unsigned long access_flags(int access) {
    return access == 4 ? 0x208 : access == 3 ? 0x200 : access == 2 ? 0x80 : 0;
}

#endif
