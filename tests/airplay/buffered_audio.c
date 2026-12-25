#include "buffered_audio.h"
#include "crypto.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

/* Independently generated with Node crypto, key 07 repeated 32 times. */
static const uint8_t record[] = {
    0,43,0x80,0xff,0xff,0xfe,0xfe,0xdc,0xba,0x98,0x12,0x34,0x56,0x78,
    0xbe,0xb2,0x3e,0x39,0x00,0x26,0x82,0xe1,0x99,0x35,0x26,0x92,0xa8,
    0xfb,0xaf,0x89,0x82,0xc5,0xc9,0x74,0x17,1,2,3,4,5,6,7,8
};
static uint8_t key[32];

static void check(buffered_audio_t *s) {
    const buffered_frame_t *f = buffered_audio_front(s);
    assert(f && f->sequence == 0xfffffe && f->timestamp == 0xfedcba98 &&
           f->ssrc == 0x12345678 && f->size == 5 && !memcmp(f->payload, "music", 5));
}

static void invalid(const uint8_t *data, size_t n, enum buffered_result error) {
    buffered_audio_t *s = buffered_audio_new(key, 65535, 2);
    size_t used;
    assert(buffered_audio_feed(s, data, n, &used) == error);
    assert(!buffered_audio_complete(s) && !buffered_audio_front(s));
    assert(buffered_audio_feed(s, record, sizeof(record), &used) == error && !used);
    buffered_audio_free(s);
}

static void boundaries(void) {
    size_t used, len = sizeof(record);
    uint8_t pair[2*sizeof(record)];
    memcpy(pair, record, len);
    memcpy(pair+len, record, len);
    for (size_t i=0; i<=len; i++) {
        buffered_audio_t *s = buffered_audio_new(key, 65535, 1);
        assert(buffered_audio_feed(s, pair, i, &used) == BUFFERED_OK && used == i);
        assert(buffered_audio_complete(s) == (!i || i == len));
        assert(buffered_audio_feed(s, pair+i, 2*len-i, &used) == BUFFERED_FULL && used == len-i);
        check(s);
        buffered_audio_pop(s);
        for (size_t j=0; j<len; j++)
            assert(buffered_audio_feed(s, record+j, 1, &used) == BUFFERED_OK && used == 1);
        check(s);
        buffered_audio_free(s);
    }
    for (unsigned i=0; i<38; i++) {
        if (i == 14) continue;
        uint8_t short_record[] = {0,i};
        invalid(short_record, 2, BUFFERED_FORMAT);
    }
    for (size_t i=6; i<len; i++) {
        uint8_t bad[sizeof(record)];
        memcpy(bad, record, len);
        bad[i] ^= 1;
        invalid(bad, len, BUFFERED_AUTH);
    }
}

static void seek_boundaries(void) {
    uint8_t wire[14 + 38 + sizeof(record)] = {0,14,0x80,0x80};
    uint8_t *empty = wire + 14;
    empty[1] = 38;
    empty[2] = 0x80;
    uint8_t nonce[12] = {0}, scratch[16] = {0};
    assert(chacha20_poly1305_encrypt_aad(key, nonce, empty+6, 8, scratch, 0,
                                        scratch, empty+14) == 0);
    memcpy(empty+38, record, sizeof(record));
    for (size_t split=0; split<=sizeof(wire); ++split) {
        size_t n;
        buffered_audio_t *s = buffered_audio_new(key,65535,1);
        assert(buffered_audio_feed(s,wire,split,&n) == BUFFERED_OK && n==split);
        assert(buffered_audio_feed(s,wire+split,sizeof(wire)-split,&n) == BUFFERED_OK);
        assert(n == sizeof(wire)-split && buffered_audio_complete(s));
        check(s);
        buffered_audio_free(s);
    }
    wire[13] = 1;
    invalid(wire,14,BUFFERED_FORMAT);
    empty[14] ^= 1;
    invalid(empty,38,BUFFERED_AUTH);
}

static void capacity(void) {
    static uint8_t wire[65535] = {255,255}, clear[65535-38];
    uint8_t nonce[12] = {0};
    size_t used;
    memset(clear, 0x53, sizeof(clear));
    assert(chacha20_poly1305_encrypt_aad(key, nonce, wire+6, 8, clear, sizeof(clear),
                                         wire+14, wire+14+sizeof(clear)) == sizeof(clear));
    assert(!buffered_audio_new(key, 1024, 1));
    assert(!buffered_audio_new(key, 65535, 0));
    buffered_audio_t *s = buffered_audio_new(key, sizeof(clear), 2);
    assert(buffered_audio_feed(s, wire, sizeof(wire), &used) == BUFFERED_OK && used == sizeof(wire));
    const buffered_frame_t *f = buffered_audio_front(s);
    assert(f && f->size == sizeof(clear) && !memcmp(f->payload, clear, f->size));
    assert(buffered_audio_feed(s, record, sizeof(record), &used) == BUFFERED_FULL && used == 2);
    buffered_audio_clear(s);
    assert(!buffered_audio_complete(s));
    assert(buffered_audio_feed(s, record+2, sizeof(record)-2, &used) == BUFFERED_OK);
    check(s);
    buffered_audio_free(s);
}

int main(void) {
    memset(key, 7, sizeof(key));
    boundaries();
    seek_boundaries();
    capacity();
    /* Exercise arbitrary TCP read boundaries with independent media fixtures. */
    buffered_audio_t *s = buffered_audio_new(key, 65535, 3);
    uint8_t buf[997];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), stdin))) {
        size_t pos = 0;
        while (pos < n) {
            size_t used;
            enum buffered_result r = buffered_audio_feed(s,buf+pos,n-pos,&used);
            assert(r == BUFFERED_OK || r == BUFFERED_FULL);
            pos += used;
            const buffered_frame_t *f;
            while ((f = buffered_audio_front(s))) {
                assert(fwrite(f->payload, 1, f->size, stdout) == f->size);
                buffered_audio_pop(s);
            }
        }
    }
    assert(buffered_audio_complete(s));
    buffered_audio_free(s);
}
