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

#include "mirror_buffer.h"
#include "raop_rtp.h"
#include "raop_rtp.h"
#include <stdint.h>
#include "crypto.h"
#include "compat.h"
#include <math.h>
#include <stdlib.h>
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include <inttypes.h>

//#define DUMP_KEI_IV
struct mirror_buffer_s {
    logger_t *logger;
    aes_ctx_t *aes_ctx;
    int nextDecryptCount;
    uint8_t og[16];
    /* AES key and IV */
    // Need secondary processing to use
    unsigned char aeskey[RAOP_AESKEY_LEN];
    unsigned char ecdh_secret[32];
    /* AirPlay 2: 0 = AES-CTR (AirPlay 1), 1 = ChaCha20-Poly1305 (paired) */
    int mode;
    unsigned char chacha_key[32];
    uint64_t chacha_counter;
    /* Full HAP shared key for the DataStream key derivation (variable length) */
    unsigned char secret[64];
    int secret_len;
};

void
mirror_buffer_init_aes(mirror_buffer_t *mirror_buffer, uint64_t streamConnectionID)
{
    sha_ctx_t *ctx = sha_init();
    unsigned char eaeskey[64] = {};
    memcpy(eaeskey, mirror_buffer->aeskey, 16);
    sha_update(ctx, eaeskey, 16);
    sha_update(ctx, mirror_buffer->ecdh_secret, 32);
    sha_final(ctx, eaeskey, NULL);

    unsigned char hash1[64];
    unsigned char hash2[64];
    char* skey = "AirPlayStreamKey";
    char* siv = "AirPlayStreamIV";
    unsigned char skeyall[255];
    unsigned char sivall[255];
    sprintf((char*) skeyall, "%s%" PRIu64, skey, streamConnectionID);
    sprintf((char*) sivall, "%s%" PRIu64, siv, streamConnectionID);
    sha_reset(ctx);
    sha_update(ctx, skeyall, strlen((char*) skeyall));
    sha_update(ctx, eaeskey, 16);
    sha_final(ctx, hash1, NULL);

    sha_reset(ctx);
    sha_update(ctx, sivall, strlen((char*) sivall));
    sha_update(ctx, eaeskey, 16);
    sha_final(ctx, hash2, NULL);
    sha_destroy(ctx);

    unsigned char decrypt_aeskey[16];
    unsigned char decrypt_aesiv[16];
    memcpy(decrypt_aeskey, hash1, 16);
    memcpy(decrypt_aesiv, hash2, 16);
#ifdef DUMP_KEI_IV
    FILE* keyfile = fopen("/sdcard/111.keyiv", "wb");
    fwrite(decrypt_aeskey, 16, 1, keyfile);
    fwrite(decrypt_aesiv, 16, 1, keyfile);
    fclose(keyfile);
#endif
    // Need to be initialized externally
    mirror_buffer->aes_ctx = aes_ctr_init(decrypt_aeskey, decrypt_aesiv);
    mirror_buffer->nextDecryptCount = 0;
}

/* AirPlay 2 paired path. The receiver derives a 32-byte per-stream key from the
 * pair-verify ECDH secret with HKDF-SHA512 (HomeKit PairingSessionDeriveKey):
 *   salt = "DataStream-Salt<streamConnectionID>"
 *   info = "DataStream-Output-Encryption-Key"
 * and encrypts each mirror payload with ChaCha20-Poly1305. */
void
mirror_buffer_init_chacha(mirror_buffer_t *mirror_buffer, uint64_t streamConnectionID)
{
    char salt[40];
    static const char info[] = "DataStream-Output-Encryption-Key";
    int salt_len;

    salt_len = snprintf(salt, sizeof(salt), "DataStream-Salt%llu",
                        (unsigned long long) streamConnectionID);
    if (salt_len <= 0 || salt_len >= (int) sizeof(salt)) {
        mirror_buffer->mode = 0;
        return;
    }

    if (hkdf_sha512(mirror_buffer->secret_len > 0 ? mirror_buffer->secret : mirror_buffer->ecdh_secret,
                    mirror_buffer->secret_len > 0 ? mirror_buffer->secret_len : 32,
                    (const unsigned char *) salt, salt_len,
                    (const unsigned char *) info, (int) strlen(info),
                    mirror_buffer->chacha_key, 32) == 0) {
        mirror_buffer->mode = 1;
        mirror_buffer->chacha_counter = 0;
        mirror_buffer->nextDecryptCount = 0;
        logger_log(mirror_buffer->logger, LOGGER_INFO,
                   "mirror: AirPlay 2 mode, ChaCha20-Poly1305 (DataStream key)");
    } else {
        mirror_buffer->mode = 0;
        logger_log(mirror_buffer->logger, LOGGER_ERR,
                   "mirror: AirPlay 2 DataStream key derivation failed, AES-CTR");
    }
}

void
mirror_buffer_set_secret(mirror_buffer_t *mirror_buffer, const unsigned char *secret, int len)
{
    if (!mirror_buffer || !secret || len <= 0)
        return;
    if (len > (int) sizeof(mirror_buffer->secret))
        len = sizeof(mirror_buffer->secret);
    memcpy(mirror_buffer->secret, secret, len);
    mirror_buffer->secret_len = len;
}

mirror_buffer_t *
mirror_buffer_init(logger_t *logger,
                   const unsigned char *aeskey,
                   const unsigned char *ecdh_secret)
{
    mirror_buffer_t *mirror_buffer;
    assert(aeskey);
    assert(ecdh_secret);
    mirror_buffer = calloc(1, sizeof(mirror_buffer_t));
    if (!mirror_buffer) {
        return NULL;
    }
    memcpy(mirror_buffer->aeskey, aeskey, RAOP_AESKEY_LEN);
    memcpy(mirror_buffer->ecdh_secret, ecdh_secret, 32);
    mirror_buffer->logger = logger;
    mirror_buffer->nextDecryptCount = 0;
    //mirror_buffer_init_aes(mirror_buffer, aeskey, ecdh_secret, streamConnectionID);
    return mirror_buffer;
}

void mirror_buffer_decrypt(mirror_buffer_t *mirror_buffer, unsigned char* input, unsigned char* output, int inputLen) {
    // Start decrypting
    if (mirror_buffer->nextDecryptCount > 0) {//mirror_buffer->nextDecryptCount = 10
        for (int i = 0; i < mirror_buffer->nextDecryptCount; i++) {
            output[i] = (input[i] ^ mirror_buffer->og[(16 - mirror_buffer->nextDecryptCount) + i]);
        }
    }
    // Handling encrypted bytes
    int encryptlen = ((inputLen - mirror_buffer->nextDecryptCount) / 16) * 16;
    // Aes decryption
    aes_ctr_start_fresh_block(mirror_buffer->aes_ctx);
    aes_ctr_decrypt(mirror_buffer->aes_ctx, input + mirror_buffer->nextDecryptCount,
                    input + mirror_buffer->nextDecryptCount, encryptlen);
    // Copy to output
    memcpy(output + mirror_buffer->nextDecryptCount, input + mirror_buffer->nextDecryptCount, encryptlen);
    int outputlength = mirror_buffer->nextDecryptCount + encryptlen;
    // Processing remaining length
    int restlen = (inputLen - mirror_buffer->nextDecryptCount) % 16;
    int reststart = inputLen - restlen;
    mirror_buffer->nextDecryptCount = 0;
    if (restlen > 0) {
        memset(mirror_buffer->og, 0, 16);
        memcpy(mirror_buffer->og, input + reststart, restlen);
        aes_ctr_decrypt(mirror_buffer->aes_ctx, mirror_buffer->og, mirror_buffer->og, 16);
        for (int j = 0; j < restlen; j++) {
            output[reststart + j] = mirror_buffer->og[j];
        }
        outputlength += restlen;
        mirror_buffer->nextDecryptCount = 16 - restlen;// Difference 16-6=10 bytes
    }
}

int
mirror_buffer_decrypt_frame(mirror_buffer_t *mirror_buffer,
                            const unsigned char *input, int inputLen,
                            unsigned char *output, int *out_len,
                            const unsigned char *aad, int aadlen)
{
    *out_len = 0;

    if (mirror_buffer->mode == 1) {
        /* ChaCha20-Poly1305: ciphertext = input[0..len-16], tag = last 16 bytes.
         * Nonce = 64-bit little-endian frame counter in a 12-byte IETF nonce
         * (equivalent to the receiver's 64x64 nonce with block counter 0).
         * The 128-byte frame header is authenticated as AAD. */
        unsigned char nonce[12] = { 0 };
        uint64_t c = mirror_buffer->chacha_counter;
        int n, i;

        if (inputLen < 16)
            return -1;
        for (i = 0; i < 8; i++)
            nonce[4 + i] = (unsigned char) ((c >> (8 * i)) & 0xff);

        n = chacha20_poly1305_decrypt_aad(mirror_buffer->chacha_key, nonce,
                                          aad, aadlen,
                                          input, inputLen - 16,
                                          input + inputLen - 16, output);
        if (n < 0)
            return -1;
        mirror_buffer->chacha_counter++;
        *out_len = n;
        return 0;
    }

    mirror_buffer_decrypt(mirror_buffer, (unsigned char *) input, output, inputLen);
    *out_len = inputLen;
    return 0;
}

void
mirror_buffer_destroy(mirror_buffer_t *mirror_buffer)
{
    if (mirror_buffer) {
        aes_ctr_destroy(mirror_buffer->aes_ctx);
        free(mirror_buffer);
    }
}
