/*
 * Minimal TLV8 codec for HomeKit Accessory Protocol (HAP) pairing messages.
 * HAP encodes pairing data as (type:u8, length:u8, value[length]) records;
 * values longer than 255 bytes are split into consecutive records of the same
 * type (a 255-byte record means "continued"). This is what /pair-setup and
 * /pair-verify use on AirPlay 2.
 */
#ifndef TLV8_H
#define TLV8_H

#include <stddef.h>
#include <stdint.h>

/* Read the logical value of `type` from buf, concatenating fragments, into
 * out[cap]. Returns the value length (>=0) and sets *found=1, or -1 if the
 * type is absent (found stays 0). If the value does not fit, returns -1. */
int tlv8_get(const uint8_t *buf, size_t len, uint8_t type,
             uint8_t *out, size_t cap, int *found);

/* Append the logical value `val[val_len]` as one or more TLV8 records to
 * buf[cap] starting at offset `off`. Returns the new offset, or -1 if it does
 * not fit. Handles fragmentation and the zero-length terminator. */
int tlv8_add(uint8_t *buf, size_t cap, size_t off,
             uint8_t type, const uint8_t *val, size_t val_len);

/* Append a one-byte value. */
int tlv8_add_u8(uint8_t *buf, size_t cap, size_t off, uint8_t type, uint8_t v);

#endif /* TLV8_H */
