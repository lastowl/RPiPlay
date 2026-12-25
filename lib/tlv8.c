/*
 * Minimal TLV8 codec for HAP pairing. See tlv8.h.
 */
#include "tlv8.h"
#include <string.h>

int
tlv8_get(const uint8_t *buf, size_t len, uint8_t type,
         uint8_t *out, size_t cap, int *found)
{
    size_t i = 0;
    size_t out_len = 0;
    int active = 0;

    if (found) *found = 0;

    while (i + 2 <= len) {
        uint8_t t = buf[i];
        uint8_t l = buf[i + 1];

        if (i + 2 + l > len)
            return -1;

        if (t == 0 && l == 0) {
            /* zero-length padding only; type 0 with data is kTLVType_Method */
            i += 2;
            continue;
        }

        if (t == type) {
            if (out_len + l > cap)
                return -1;
            if (l > 0)
                memcpy(out + out_len, buf + i + 2, l);
            out_len += l;
            if (found) *found = 1;
            active = 1;
        } else if (active && l != 255) {
            /* a different type after our value: done */
            return (int) out_len;
        }

        i += 2 + l;
    }

    if (found && *found)
        return (int) out_len;
    return -1;
}

int
tlv8_add(uint8_t *buf, size_t cap, size_t off,
         uint8_t type, const uint8_t *val, size_t val_len)
{
    size_t pos = off;
    size_t done = 0;

    if (val_len == 0) {
        if (pos + 2 > cap) return -1;
        buf[pos++] = type;
        buf[pos++] = 0;
        return (int) pos;
    }

    while (done < val_len) {
        size_t chunk = val_len - done;
        if (chunk > 255) chunk = 255;
        if (pos + 2 + chunk > cap) return -1;
        buf[pos++] = type;
        buf[pos++] = (uint8_t) chunk;
        memcpy(buf + pos, val + done, chunk);
        pos += chunk;
        done += chunk;
    }

    /* If the value length is an exact multiple of 255, terminate with a
     * zero-length record so the reader knows the value ended. */
    if (val_len % 255 == 0) {
        if (pos + 2 > cap) return -1;
        buf[pos++] = type;
        buf[pos++] = 0;
    }

    return (int) pos;
}

int
tlv8_add_u8(uint8_t *buf, size_t cap, size_t off, uint8_t type, uint8_t v)
{
    return tlv8_add(buf, cap, off, type, &v, 1);
}
