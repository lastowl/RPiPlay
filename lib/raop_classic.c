#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <openssl/crypto.h>

#include "crypto.h"
#include "raop_classic.h"

#define MAX_SDP 4096

/* Senders omit base64 padding. Accept it either way, at one exact size. */
static int
decode(char *in, unsigned char *out, int size)
{
    size_t n = strcspn(in, "="), pad = strspn(in + n, "=");
    if (pad > 2 || in[n + pad]) return -1;
    in[n] = 0;
    return airplay_b64_decode(in, out, size) == size ? 0 : -1;
}

/* Unsigned decimal fields separated by blanks. Returns the count, or -1. */
static int
numbers(const char *p, unsigned long *out, int max)
{
    int n = 0;
    for (;;) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) return n;
        if (*p < '0' || *p > '9' || n == max) return -1;
        char *end;
        out[n++] = strtoul(p, &end, 10);
        if (*end && *end != ' ' && *end != '\t') return -1;
        p = end;
    }
}

/* Only AAC-LC with 1024-sample frames. AAC-ELD belongs to mirroring. iOS 5
 * named no mode at all for AAC-LC. */
static int
aac_lc(const char *fmtp)
{
    static const char duration[] = "constantDuration=";
    for (const char *p = fmtp; *p; p++) {
        if (!strncasecmp(p, "AAC-eld", 7)) return 0;
        if (!strncasecmp(p, duration, sizeof(duration) - 1) &&
            strtoul(p + sizeof(duration) - 1, NULL, 10) != 1024) return 0;
    }
    return 1;
}

int
raop_classic_parse_sdp(const char *data, int length, raop_classic_audio_t *audio)
{
    static const char *const names[] = {
        "a=rtpmap:", "a=fmtp:", "a=fpaeskey:", "a=aesiv:", "a=rsaaeskey:"
    };
    enum { FIELDS = sizeof(names) / sizeof(*names) };
    char *field[FIELDS] = {0}, *copy, *line, *save = NULL;
    int result = RAOP_CLASSIC_INVALID;

    memset(audio, 0, sizeof(*audio));
    if (!data || length <= 0 || length > MAX_SDP || memchr(data, 0, length)) return result;
    copy = malloc(length + 1);
    if (!copy) return result;
    memcpy(copy, data, length);
    copy[length] = 0;
    for (line = strtok_r(copy, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        for (int i = 0; i < FIELDS; i++) {
            size_t n = strlen(names[i]);
            if (strncmp(line, names[i], n)) continue;
            if (field[i]) goto done;    /* ambiguous */
            field[i] = line + n;
        }
    }
    if (!field[0]) goto done;
    if (field[4]) {
        result = RAOP_CLASSIC_UNSUPPORTED;      /* RSA-wrapped key */
        goto done;
    }
    if (!field[2] != !field[3]) goto done;      /* half a key is a mistake, not clear audio */
    if (field[2] && (decode(field[2], audio->ekey, sizeof(audio->ekey)) ||
                     decode(field[3], audio->iv, sizeof(audio->iv))))
        goto done;
    audio->encrypted = field[2] != NULL;

    char *codec;
    unsigned long payload = strtoul(field[0], &codec, 10), f[12];
    if (codec == field[0] || *codec != ' ') goto done;
    codec += strspn(codec, " ");
    audio->bits = 16;
    audio->rate = 44100;
    if (!strcasecmp(codec, "L16/44100/2")) {
        audio->codec = RAOP_MUSIC_PCM;          /* big-endian, as RTP defines L16 */
        audio->spf = 352;
        result = RAOP_CLASSIC_OK;
        goto done;
    }
    if (!strcasecmp(codec, "mpeg4-generic/44100/2")) {
        audio->codec = RAOP_MUSIC_AAC;
        audio->spf = 1024;
        result = !field[1] || aac_lc(field[1]) ? RAOP_CLASSIC_OK : RAOP_CLASSIC_UNSUPPORTED;
        goto done;
    }
    if (strcmp(codec, "AppleLossless")) {
        result = RAOP_CLASSIC_UNSUPPORTED;
        goto done;
    }
    if (!field[1]) goto done;
    /* payload, frames, version, bits, pb, mb, kb, channels, run, max, rate, sample rate */
    if (numbers(field[1], f, 12) != 12 || f[0] != payload) goto done;
    if (f[1] != 352 || f[2] || f[3] != 16 || f[4] != 40 || f[5] != 10 || f[6] != 14 ||
        f[7] != 2 || f[11] != 44100) {
        result = RAOP_CLASSIC_UNSUPPORTED;
        goto done;
    }
    audio->codec = RAOP_MUSIC_ALAC;
    audio->spf = 352;
    result = RAOP_CLASSIC_OK;
done:
    if (result) OPENSSL_cleanse(audio, sizeof(*audio));
    OPENSSL_cleanse(copy, length);
    free(copy);
    return result;
}

static int
port(const char *transport, const char *name, unsigned short *out)
{
    size_t n = strlen(name);
    int found = 0;
    for (const char *p = strchr(transport, ';'); p; p = strchr(p, ';')) {
        p++;
        p += strspn(p, " \t");
        if (strncasecmp(p, name, n)) continue;
        char *end;
        if (found || p[n] < '0' || p[n] > '9') return -1;
        unsigned long value = strtoul(p + n, &end, 10);
        if (!value || value > 65535 || (*end && *end != ';')) return -1;
        *out = (unsigned short)value;
        found = 1;
    }
    return found ? 0 : -1;
}

int
raop_classic_parse_transport(const char *transport, unsigned short *control,
                             unsigned short *timing)
{
    if (!transport) return RAOP_CLASSIC_INVALID;
    if (strncasecmp(transport, "RTP/AVP/UDP;", 12)) return RAOP_CLASSIC_UNSUPPORTED;
    if (port(transport, "control_port=", control) || port(transport, "timing_port=", timing))
        return RAOP_CLASSIC_INVALID;
    return RAOP_CLASSIC_OK;
}
