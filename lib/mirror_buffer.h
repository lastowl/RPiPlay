/*
 * Copyright (c) 2019 dsafa22, All Rights Reserved.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 */

#ifndef MIRROR_BUFFER_H
#define MIRROR_BUFFER_H

#include <stdint.h>
#include "logger.h"

typedef struct mirror_buffer_s mirror_buffer_t;


mirror_buffer_t *mirror_buffer_init( logger_t *logger,
        const unsigned char *aeskey,
        const unsigned char *ecdh_secret);
void mirror_buffer_init_aes(mirror_buffer_t *mirror_buffer, uint64_t streamConnectionID);
/* AirPlay 2 paired path: key = HKDF-SHA512(ecdh_secret, "DataStream-Salt<id>",
 * "DataStream-Output-Encryption-Key"); payloads are ChaCha20-Poly1305. */
void mirror_buffer_init_chacha(mirror_buffer_t *mirror_buffer, uint64_t streamConnectionID);
/* AirPlay 2: the DataStream key is HKDF over the full HAP shared key (which can
 * be > 32 bytes for transient pairing). Set it here before init_chacha. */
void mirror_buffer_set_secret(mirror_buffer_t *mirror_buffer, const unsigned char *secret, int len);
void mirror_buffer_decrypt(mirror_buffer_t *raop_mirror, unsigned char* input, unsigned char* output, int datalen);
/* Decrypt one mirror payload with whichever cipher was selected.
 * On success returns 0 and writes the plaintext length to *out_len.
 * AirPlay 2 authenticates the 128-byte frame header as AAD. */
int mirror_buffer_decrypt_frame(mirror_buffer_t *raop_mirror,
        const unsigned char *input, int inputLen,
        unsigned char *output, int *out_len,
        const unsigned char *aad, int aadlen);
void mirror_buffer_destroy(mirror_buffer_t *mirror_buffer);
#endif //MIRROR_BUFFER_H
