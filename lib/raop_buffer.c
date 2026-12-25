/**
 *  Copyright (C) 2011-2012  Juho Vähä-Herttua
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation; either
 *  version 2.1 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Lesser General Public License for more details.
 */

#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>

#include "raop_buffer.h"
#include "raop_rtp.h"

#include "crypto.h"
#include "compat.h"
#include "stream.h"
#include <time.h>

/* Room for the two seconds or so that classic senders deliver ahead (344
 * packets). A power of two: sequence numbers wrap at 65536, and with any
 * other size two packets share a slot around the wrap. */
#define RAOP_BUFFER_LENGTH 512
#define RAOP_RESEND_WAIT_MS 800     /* then play on without the packet */
#define RAOP_RESEND_AGAIN_MS 60     /* between two requests for one packet */
#define RAOP_RESEND_RUNS 16         /* requests sent at one time */

typedef struct {
    /* Data available */
    int filled;

    /* RTP header */
    unsigned short seqnum;
    uint64_t timestamp;

    /* Payload data */
    unsigned int payload_size;
    void *payload_data;

    /* Last resend request for this slot */
    int asked;
    unsigned short asked_seqnum;
    uint64_t asked_at;
} raop_buffer_entry_t;

struct raop_buffer_s {
    logger_t *logger;
    /* Key and IV used for decryption */
    unsigned char aeskey[RAOP_AESKEY_LEN];
    unsigned char aesiv[RAOP_AESIV_LEN];

    /* AirPlay 2 audio: ChaCha20-Poly1305 with a per-stream DataStream key */
    int clear;                  /* the sender uses no encryption */
    int chacha;
    unsigned char chacha_key[32];
    unsigned char shared_key[32];
    int try_shared;

    /* First and last seqnum */
    int is_empty;
    unsigned short first_seqnum;
    unsigned short last_seqnum;

    /* The first packet is missing, and since when */
    int waiting, giving_up;
    uint64_t waiting_since;
    unsigned lost;              /* never arrived in time */

    /* RTP buffer entries */
    raop_buffer_entry_t entries[RAOP_BUFFER_LENGTH];
};

void
raop_buffer_init_key_iv(raop_buffer_t *raop_buffer,
                        const unsigned char *aeskey,
                        const unsigned char *aesiv,
                        const unsigned char *ecdh_secret)
{

    // Initialization key
    unsigned char eaeskey[64];
    memcpy(eaeskey, aeskey, 16);

    /* Classic RAOP (ANNOUNCE) uses the unwrapped key as it is. The plist
     * SETUP route mixes in the pairing secret. */
    if (ecdh_secret) {
        sha_ctx_t *ctx = sha_init();
        sha_update(ctx, eaeskey, 16);
        sha_update(ctx, ecdh_secret, 32);
        sha_final(ctx, eaeskey, NULL);
        sha_destroy(ctx);
    }

    memcpy(raop_buffer->aeskey, eaeskey, 16);
    memcpy(raop_buffer->aesiv, aesiv, RAOP_AESIV_LEN);

#ifdef DUMP_AUDIO
    if (file_keyiv != NULL) {
        fwrite(raop_buffer->aeskey, 16, 1, file_keyiv);
        fwrite(raop_buffer->aesiv, 16, 1, file_keyiv);
        fclose(file_keyiv);
    }
#endif
}

raop_buffer_t *
raop_buffer_init(logger_t *logger,
                 const unsigned char *aeskey,
                 const unsigned char *aesiv,
                 const unsigned char *ecdh_secret)
{
    raop_buffer_t *raop_buffer;
    assert(aeskey);
    assert(aesiv);
    raop_buffer = calloc(1, sizeof(raop_buffer_t));
    if (!raop_buffer) {
        return NULL;
    }
    raop_buffer->logger = logger;
    raop_buffer_init_key_iv(raop_buffer, aeskey, aesiv, ecdh_secret);

    for (int i = 0; i < RAOP_BUFFER_LENGTH; i++) {
        raop_buffer_entry_t *entry = &raop_buffer->entries[i];
        entry->payload_data = NULL;
        entry->payload_size = 0;
    }

    raop_buffer->is_empty = 1;

    return raop_buffer;
}

void
raop_buffer_destroy(raop_buffer_t *raop_buffer)
{
    for (int i = 0; i < RAOP_BUFFER_LENGTH; i++) {
        raop_buffer_entry_t *entry = &raop_buffer->entries[i];
        if (entry->payload_data != NULL) {
            free(entry->payload_data);
        }
    }

    if (raop_buffer) {
        free(raop_buffer);
    }

#ifdef DUMP_AUDIO
    if (file_aac != NULL) {
        fclose(file_aac);
    }
    if (file_source != NULL) {
        fclose(file_source);
    }
#endif

}

static short
seqnum_cmp(unsigned short s1, unsigned short s2)
{
    return (s1 - s2);
}

//#define DUMP_AUDIO

#ifdef DUMP_AUDIO
static FILE* file_aac = NULL;
static FILE* file_source = NULL;
static FILE* file_keyiv = NULL;
#endif


void
raop_buffer_set_chacha(raop_buffer_t *raop_buffer, const unsigned char key[32], const unsigned char *shared)
{
    assert(raop_buffer);
    memcpy(raop_buffer->chacha_key, key, 32);
    raop_buffer->try_shared = shared != NULL;
    if (shared) memcpy(raop_buffer->shared_key, shared, 32);
    else memset(raop_buffer->shared_key, 0, 32);
    raop_buffer->chacha = 1;
}

void
raop_buffer_set_clear(raop_buffer_t *raop_buffer)
{
    assert(raop_buffer);
    raop_buffer->clear = 1;
}

int
raop_buffer_decrypt(raop_buffer_t *raop_buffer, unsigned char *data, unsigned char* output, unsigned int payload_size, unsigned int *outputlen)
{
    assert(raop_buffer);
    int encryptedlen;

    if (raop_buffer->clear) {
        memcpy(output, data + 12, payload_size);
        *outputlen = payload_size;
        return 1;
    }
    if (raop_buffer->chacha) {
        /* AirPlay 2 realtime audio: RTP header [0:12], ciphertext, tag[16],
         * nonce[8]. AAD = RTP timestamp+SSRC (data[4:12]). */
        unsigned int datalen = payload_size + 12;
        unsigned char nonce[12] = { 0 };
        int ctlen = (int) datalen - 24 - 12;
        int n;
        if (ctlen < 0)
            return -1;
        memcpy(nonce + 4, data + datalen - 8, 8);
        n = chacha20_poly1305_decrypt_aad(raop_buffer->chacha_key, nonce,
                                          data + 4, 8,
                                          data + 12, ctlen,
                                          data + datalen - 24, output);
        /* Some paired ALAC senders supply a separate stream key. Pin the
         * first authenticated choice for this SETUP, including across FLUSH. */
        if (raop_buffer->try_shared) {
            int derived = n >= 0;
            if (!derived) {
                n = chacha20_poly1305_decrypt_aad(raop_buffer->shared_key, nonce,
                                                  data + 4, 8, data + 12, ctlen,
                                                  data + datalen - 24, output);
                if (n < 0) return -1;
                memcpy(raop_buffer->chacha_key, raop_buffer->shared_key, 32);
            }
            memset(raop_buffer->shared_key, 0, 32);
            raop_buffer->try_shared = 0;
            logger_log(raop_buffer->logger, LOGGER_INFO,
                       "audio: authenticated real-time ALAC (%s)", derived ? "derived" : "shared");
        }
        if (n < 0)
            return -1;
        *outputlen = (unsigned int) n;
        return 1;
    }

    encryptedlen = payload_size / 16*16;
#ifdef DUMP_AUDIO
    if (file_aac == NULL) {
        file_aac = fopen("/home/pi/Airplay.aac", "wb");
        file_source = fopen("/home/pi/Airplay.source", "wb");
        file_keyiv = fopen("/home/pi/Airplay.keyiv", "wb");
    }
    // Undecrypted file
    if (file_source != NULL) {
        fwrite(&data[12], payloadsize, 1, file_source);
    }
#endif

    encryptedlen = payload_size / 16*16;
    memset(output, 0, payload_size);
    // Need to be initialized internally
    aes_ctx_t *aes_ctx_audio = aes_cbc_init(raop_buffer->aeskey, raop_buffer->aesiv, AES_DECRYPT);
    aes_cbc_decrypt(aes_ctx_audio, &data[12], output, encryptedlen);
    aes_cbc_destroy(aes_ctx_audio);

    memcpy(output + encryptedlen, &data[12 + encryptedlen], payload_size - encryptedlen);
    *outputlen = payload_size;

#ifdef DUMP_AUDIO
    // Decrypted file
    if (file_aac != NULL) {
        fwrite(output, payloadsize, 1, file_aac);
    }
#endif

    return 1;
}

int
raop_buffer_enqueue(raop_buffer_t *raop_buffer, unsigned char *data, unsigned short datalen, uint64_t timestamp, int use_seqnum) {
    assert(raop_buffer);

    /* Check packet data length is valid */
    if (datalen < 12 || datalen > RAOP_PACKET_LEN) {
        return -1;
    }
    /* Silence: a bare header or this mark. It uses up a sequence number, so it
     * takes its place in the queue, or it would look like a lost packet. With
     * an authenticated stream anyone could have sent it. */
    int silent = datalen == 12 || (datalen == 16 && !memcmp(data + 12, "\x00\x68\x34\x00", 4));
    if (silent && raop_buffer->chacha) return datalen == 12 ? -1 : 0;
    int payload_size = datalen - 12;

    /* Get correct seqnum for the packet */
    unsigned short seqnum;
    if (use_seqnum) {
        seqnum = (data[2] << 8) | data[3];
    } else {
        seqnum = raop_buffer->first_seqnum;
    }

    /* If this packet is too late, just skip it */
    if (!raop_buffer->is_empty && seqnum_cmp(seqnum, raop_buffer->first_seqnum) < 0) {
        return 0;
    }

    /* Check that there is always space in the buffer, otherwise flush */
    if (seqnum_cmp(seqnum, raop_buffer->first_seqnum + RAOP_BUFFER_LENGTH) >= 0) {
        raop_buffer_flush(raop_buffer, seqnum);
    }

    /* Get entry corresponding our seqnum */
    raop_buffer_entry_t *entry = &raop_buffer->entries[seqnum % RAOP_BUFFER_LENGTH];
    if (entry->filled && seqnum_cmp(entry->seqnum, seqnum) == 0) {
        /* Packet resend, we can safely ignore */
        return 0;
    }

    /* Update the raop_buffer entry header */
    entry->seqnum = seqnum;
    entry->timestamp = timestamp;
    entry->filled = 1;

    entry->payload_data = malloc(payload_size ? payload_size : 1);
    if (!entry->payload_data) {
        entry->filled = 0;
        return -1;
    }
    int decrypt_ret = 1;
    entry->payload_size = 0;
    if (!silent) decrypt_ret = raop_buffer_decrypt(raop_buffer, data, entry->payload_data, payload_size, &entry->payload_size);
    if (decrypt_ret < 0) {
        /* Undecryptable packet (e.g. redundancy/format variant): skip it. */
        free(entry->payload_data);
        entry->payload_data = NULL;
        entry->payload_size = 0;
        entry->filled = 0;
        return -1;
    }
    assert(entry->payload_size <= payload_size);

    /* Update the raop_buffer seqnums */
    if (raop_buffer->is_empty) {
        raop_buffer->first_seqnum = seqnum;
        raop_buffer->last_seqnum = seqnum;
        raop_buffer->is_empty = 0;
    }
    if (seqnum_cmp(seqnum, raop_buffer->last_seqnum) > 0) {
        raop_buffer->last_seqnum = seqnum;
    }
    return 1;
}

static uint64_t
now_ms(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return 0;
    return (uint64_t) t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

void *
raop_buffer_dequeue(raop_buffer_t *raop_buffer, unsigned int *length, uint64_t *timestamp, int no_resend) {
    assert(raop_buffer);
    if (raop_buffer->is_empty) return NULL;

    /* A missing packet holds back the ones after it while a resend may still
     * come. A sender can deliver seconds of sound at once, so go by time as
     * well as by space. Then step over everything that is missing. */
    raop_buffer_entry_t *entry;
    for (;;) {
        int entry_count = seqnum_cmp(raop_buffer->last_seqnum, raop_buffer->first_seqnum) + 1;
        if (entry_count <= 0) return NULL;
        entry = &raop_buffer->entries[raop_buffer->first_seqnum % RAOP_BUFFER_LENGTH];
        if (entry->filled) break;
        if (!no_resend && !raop_buffer->giving_up && entry_count < RAOP_BUFFER_LENGTH) {
            uint64_t now = now_ms();
            if (!raop_buffer->waiting) {
                raop_buffer->waiting = 1;
                raop_buffer->waiting_since = now;
            }
            if (now - raop_buffer->waiting_since < RAOP_RESEND_WAIT_MS) return NULL;
        }
        raop_buffer->giving_up = 1;
        raop_buffer->lost++;
        raop_buffer->first_seqnum += 1;
    }
    raop_buffer->waiting = raop_buffer->giving_up = 0;
    raop_buffer->first_seqnum += 1;
    entry->filled = 0;

    /* Return entry payload buffer */
    *timestamp = entry->timestamp;
    *length = entry->payload_size;
    entry->payload_size = 0;
    void* data = entry->payload_data;
    entry->payload_data = NULL;
    return data;
}

/* Ask for every gap, not only the first, but give each an answer's time
 * before asking again. */
void raop_buffer_handle_resends(raop_buffer_t *raop_buffer, raop_resend_cb_t resend_cb, void *opaque) {
    assert(raop_buffer);
    assert(resend_cb);
    if (raop_buffer->is_empty) return;

    uint64_t now = now_ms();
    int span = seqnum_cmp(raop_buffer->last_seqnum, raop_buffer->first_seqnum);
    unsigned short start = 0, count = 0;
    for (int i = 0, runs = 0; i <= span && runs < RAOP_RESEND_RUNS; i++) {
        unsigned short seqnum = raop_buffer->first_seqnum + i;
        raop_buffer_entry_t *entry = &raop_buffer->entries[seqnum % RAOP_BUFFER_LENGTH];
        if (!entry->filled && (entry->asked_seqnum != seqnum || !entry->asked ||
                               now - entry->asked_at >= RAOP_RESEND_AGAIN_MS)) {
            entry->asked = 1;
            entry->asked_seqnum = seqnum;
            entry->asked_at = now;
            if (!count++) start = seqnum;
        } else if (count) {
            resend_cb(opaque, start, count);
            count = 0;
            runs++;
        }
    }
}

unsigned raop_buffer_lost(const raop_buffer_t *raop_buffer) {
    return raop_buffer->lost;
}

void raop_buffer_flush(raop_buffer_t *raop_buffer, int next_seq) {
    assert(raop_buffer);

    for (int i = 0; i < RAOP_BUFFER_LENGTH; i++) {
        if (raop_buffer->entries[i].payload_data) {
            free(raop_buffer->entries[i].payload_data);
            raop_buffer->entries[i].payload_data = NULL;
            raop_buffer->entries[i].payload_size = 0;
        }
        raop_buffer->entries[i].filled = 0;
        raop_buffer->entries[i].asked = 0;
    }
    raop_buffer->waiting = raop_buffer->giving_up = 0;
    if (next_seq < 0 || next_seq > 0xffff) {
        raop_buffer->is_empty = 1;
    } else {
        raop_buffer->first_seqnum = next_seq;
        raop_buffer->last_seqnum = next_seq - 1;
    }
}
