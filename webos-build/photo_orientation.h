#ifndef WEBOS_PHOTO_ORIENTATION_H
#define WEBOS_PHOTO_ORIENTATION_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static unsigned photo_u16(const unsigned char *p, int le) {
    return le ? p[0] + 256u*p[1] : 256u*p[0] + p[1];
}

static uint32_t photo_u32(const unsigned char *p, int le) {
    return ((uint32_t)photo_u16(p + (le ? 2 : 0), le) << 16) |
           photo_u16(p + (le ? 0 : 2), le);
}

/* Only IFD0 describes the main image. Normalize the private copy so image
 * decoders that honor EXIF won't apply the web player's transform twice. */
static unsigned photo_tiff(unsigned char *p, size_t n) {
    if (n < 8) return 1;
    int le = !memcmp(p, "II", 2);
    if ((!le && memcmp(p, "MM", 2)) || photo_u16(p+2, le) != 42) return 1;
    uint32_t off = photo_u32(p+4, le);
    if (off < 8 || off > n-2) return 1;
    unsigned count = photo_u16(p+off, le);
    if (count > (n-off-2)/12) return 1;
    unsigned char *entry = p+off+2;
    for (unsigned i = 0; i < count; i++, entry += 12) {
        if (photo_u16(entry, le) != 0x112 || photo_u16(entry+2, le) != 3 ||
            photo_u32(entry+4, le) != 1) continue;
        unsigned value = photo_u16(entry+8, le);
        entry[8] = le ? 1 : 0;
        entry[9] = le ? 0 : 1;
        return value >= 1 && value <= 8 ? value : 1;
    }
    return 1;
}

static unsigned photo_orientation(unsigned char *p, size_t n) {
    if (n < 2 || p[0] != 255 || p[1] != 216) return 1;
    size_t i = 2;
    while (i < n && p[i++] == 255) {
        while (i < n && p[i] == 255) i++;
        if (n-i < 3) break;
        unsigned marker = p[i++];
        if (marker == 218 || marker == 217) break;
        size_t len = photo_u16(p+i, 0);
        if (len < 2 || len > n-i) break;
        if (marker == 225 && len >= 8 && !memcmp(p+i+2, "Exif\0\0", 6))
            return photo_tiff(p+i+8, len-8);
        i += len;
    }
    return 1;
}
#endif
