/* The audio packet queue under loss: bursts, wrapping numbers, giving up. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "raop_buffer.h"

static int asked[65536], requests;
static int ask(void *ctx, unsigned short seq, unsigned short count) {
    (void)ctx;
    requests++;
    while (count--) asked[seq++]++;
    return 0;
}
static int put(raop_buffer_t *b, unsigned short seq) {
    unsigned char p[14] = {0x80, 0x60, seq >> 8, seq & 255};
    p[12] = seq >> 8; p[13] = seq & 255;
    return raop_buffer_enqueue(b, p, sizeof(p), seq, 1);
}
/* Silence: a bare header, or one with a four-byte mark. It uses up a number. */
static int silence(raop_buffer_t *b, unsigned short seq, int marked) {
    unsigned char p[16] = {0x80, 0x60, seq >> 8, seq & 255, [13] = 0x68, 0x34};
    return raop_buffer_enqueue(b, p, marked ? 16 : 12, seq, 1);
}
/* Take everything ready; each must be the expected next one. */
static int take(raop_buffer_t *b, unsigned short *next, int no_resend, int exact) {
    unsigned int size;
    uint64_t when;
    unsigned char *p;
    int n = 0;
    while ((p = raop_buffer_dequeue(b, &size, &when, no_resend))) {
        unsigned short seq = p[0] << 8 | p[1];
        assert(size == 2 && when == seq);
        if (exact) assert(seq == *next);
        *next = seq + 1;
        free(p);
        n++;
    }
    return n;
}
static raop_buffer_t *fresh(logger_t *l) {
    static const unsigned char key[16];
    raop_buffer_t *b = raop_buffer_init(l, key, key, NULL);
    raop_buffer_set_clear(b);
    memset(asked, 0, sizeof(asked));
    requests = 0;
    return b;
}
int main(void) {
    logger_t *l = logger_init();
    /* Two seconds at once across the wrap, one in 20 missing, answers late. */
    raop_buffer_t *b = fresh(l);
    unsigned short first = 65300, next = first;
    int got = 0, missing = 0;
    for (int i = 0; i < 344; i++) {
        if (i % 20 == 7) { missing++; continue; }
        assert(put(b, first + i) == 1);
        got += take(b, &next, 0, 1);
        raop_buffer_handle_resends(b, ask, NULL);
    }
    for (int i = 0; i < 344; i++)
        assert(asked[(unsigned short)(first + i)] == (i % 20 == 7));    /* once each */
    assert(requests == missing);
    for (int i = 0; i < 344; i++)
        if (i % 20 == 7) { assert(put(b, first + i) == 1); got += take(b, &next, 0, 1); }
    assert(got == 344 && !raop_buffer_lost(b));
    assert(put(b, first + 7) == 0);                                     /* too late now */
    raop_buffer_destroy(b);

    /* A lost answer: asked again, but not at once. Then play on without it. */
    b = fresh(l); next = 10;
    put(b, 10); put(b, 13); put(b, 15);
    assert(take(b, &next, 0, 1) == 1);
    raop_buffer_handle_resends(b, ask, NULL);
    raop_buffer_handle_resends(b, ask, NULL);
    assert(requests == 2 && asked[11] == 1 && asked[12] == 1 && asked[14] == 1);
    usleep(70000);
    raop_buffer_handle_resends(b, ask, NULL);
    assert(asked[11] == 2 && asked[14] == 2);
    assert(!take(b, &next, 0, 1));
    put(b, 14);                                     /* one of them comes */
    usleep(760000);
    assert(take(b, &next, 0, 0) == 3 && next == 16 && raop_buffer_lost(b) == 2);
    /* The next gap gets its own time. */
    put(b, 17);
    assert(!take(b, &next, 0, 1));
    put(b, 16);
    assert(take(b, &next, 0, 1) == 2 && raop_buffer_lost(b) == 2);
    /* A full window does not wait. */
    for (int i = 0; i < 511; i++) put(b, 19 + i);
    assert(take(b, &next, 0, 0) == 511 && raop_buffer_lost(b) == 3);
    /* Without a control port nobody can be asked. */
    put(b, next + 2);
    assert(take(b, &next, 1, 0) == 1 && raop_buffer_lost(b) == 5);
    raop_buffer_flush(b, -1);
    put(b, 40000);
    next = 40000;
    assert(take(b, &next, 0, 1) == 1);
    raop_buffer_destroy(b);

    /* Silence inside a stream is not loss: nothing waits or is asked for. */
    for (int marked = 0; marked < 2; marked++) {
        b = fresh(l);
        put(b, 65534);
        assert(silence(b, 65535, marked) == 1 && silence(b, 0, marked) == 1);
        assert(!silence(b, 0, marked));             /* a copy */
        put(b, 1);
        raop_buffer_handle_resends(b, ask, NULL);
        unsigned int size;
        uint64_t when;
        for (int i = 0; i < 4; i++) {
            unsigned char *p = raop_buffer_dequeue(b, &size, &when, 0);
            assert(p && size == (i == 1 || i == 2 ? 0 : 2));
            free(p);
        }
        assert(!requests && !raop_buffer_lost(b));
        raop_buffer_destroy(b);
        /* On an encrypted stream anyone could send it, so it counts for nothing. */
        static const unsigned char key[32];
        b = raop_buffer_init(l, key, key, NULL);
        raop_buffer_set_chacha(b, key, NULL);
        assert(silence(b, 5, marked) < 1);
        assert(!raop_buffer_dequeue(b, &size, &when, 1));
        raop_buffer_destroy(b);
    }
    logger_destroy(l);
    return 0;
}
