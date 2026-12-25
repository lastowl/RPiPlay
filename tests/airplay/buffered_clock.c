#include "buffered_clock.h"
#include <assert.h>
#include <string.h>

#define NS UINT64_C(1000000000)
#define MS UINT64_C(1000000)
#define ID UINT64_C(0x8877665544332211)
#define BASE (UINT64_C(1710000000) * NS)

static void store(uint8_t *p, unsigned n, uint64_t value) {
    while (n) { p[--n] = (uint8_t)value; value >>= 8; }
}

static void packet(uint8_t *p, unsigned type, unsigned seq, uint64_t origin, int64_t correction) {
    memset(p, 0, 44);
    p[0] = 0x10 | type;
    p[1] = 2;
    p[3] = 44;
    store(p+8, 8, (uint64_t)correction);
    store(p+20, 8, ID);
    p[29] = 1;
    store(p+30, 2, seq);
    store(p+34, 6, origin / NS);
    store(p+40, 4, origin % NS);
}

static int sync_at(buffered_clock_t *c, unsigned seq, uint64_t local, uint64_t origin) {
    uint8_t p[44];
    packet(p, 0, seq, origin, 0);
    return buffered_clock_feed(c, p, sizeof(p), local);
}

static uint64_t read_at(buffered_clock_t *c, uint64_t t) {
    uint64_t network = 0;
    assert(buffered_clock_now(c, ID, t, &network));
    return network;
}

static void one_step(void) {
    buffered_clock_t c = {0};
    uint64_t n = 5;
    assert(!buffered_clock_now(&c, ID, 0, &n) && n == 5);
    assert(sync_at(&c, 65534, 0, BASE));
    assert(sync_at(&c, 65535, NS, BASE+NS));
    assert(!buffered_clock_now(&c, ID, NS, &n));
    assert(sync_at(&c, 0, 2*NS, BASE+2*NS));
    assert(read_at(&c, 2*NS+11) == BASE+2*NS+11);
    assert(!buffered_clock_now(&c, ID+1, 2*NS, &n));
    assert(!buffered_clock_now(&c, ID, NS, &n));
    assert(!sync_at(&c, 0, 3*NS, BASE+3*NS));
    assert(!sync_at(&c, 65535, 3*NS, BASE+3*NS));
    assert(!sync_at(&c, 32768, 3*NS, BASE+3*NS));
    assert(!sync_at(&c, 1, 3*NS, BASE+NS));
    assert(!sync_at(&c, 1, 3*NS, BASE+3*NS+21*MS));
    assert(read_at(&c, 5*NS) == BASE+5*NS);
    assert(!buffered_clock_now(&c, ID, 5*NS+1, &n));
    assert(sync_at(&c, 5, 6*NS, NS));
    assert(!buffered_clock_now(&c, ID, 6*NS, &n));
    assert(sync_at(&c, 6, 8*NS, 3*NS));
    assert(sync_at(&c, 7, 10*NS, 5*NS));
    assert(!buffered_clock_now(&c, ID, 10*NS, &n));
    assert(sync_at(&c, 8, 11*NS, 6*NS));
    assert(read_at(&c, 11*NS) == 6*NS);
}

static void two_step(void) {
    buffered_clock_t c = {0};
    uint8_t p[44], follow[44];
    for (unsigned i = 0; i < 3; i++) {
        packet(p, 0, i, 0, -65536 * 2 + 32768);
        p[6] = 2;
        packet(follow, 8, i, BASE+i*NS, 65536 * 7 + 32768);
        if (i == 1) {
            assert(!buffered_clock_feed(&c, follow, 44, NS-5*MS));
            assert(buffered_clock_feed(&c, p, 44, NS));
        } else {
            assert(!buffered_clock_feed(&c, p, 44, i*NS));
            assert(!buffered_clock_feed(&c, p, 44, i*NS+MS));
            assert(buffered_clock_feed(&c, follow, 44, i*NS+10*MS));
        }
    }
    assert(read_at(&c, 2*NS+11*MS) == BASE+2*NS+11*MS+6);
    packet(p, 0, 3, 0, 0);
    p[6] = 2;
    packet(follow, 8, 3, BASE+3*NS, 0);
    assert(!buffered_clock_feed(&c, p, 44, 3*NS));
    const unsigned fields[] = {0, 1, 4, 5, 20, 29, 31};
    for (unsigned i = 0; i < sizeof(fields)/sizeof(fields[0]); i++) {
        uint8_t bad[44];
        memcpy(bad, follow, 44);
        bad[fields[i]] ^= fields[i] < 2 ? 0x10 : 2;
        assert(!buffered_clock_feed(&c, bad, 44, 3*NS+MS));
    }
    assert(buffered_clock_feed(&c, follow, 44, 3*NS+2*MS));
    packet(p, 0, 4, 0, 0);
    p[6] = 2;
    packet(follow, 8, 4, BASE+4*NS, 0);
    assert(!buffered_clock_feed(&c, p, 44, 4*NS));
    assert(!buffered_clock_feed(&c, follow, 44, 4*NS+251*MS));
    assert(c.sequence == 3);
}

static void jitter(void) {
    buffered_clock_t c = {0};
    assert(sync_at(&c, 0, 0, BASE));
    assert(sync_at(&c, 1, NS+10*MS, BASE+NS));
    assert(sync_at(&c, 2, 2*NS, BASE+2*NS));
    assert(read_at(&c, 2*NS) == BASE+2*NS);
    assert(sync_at(&c, 3, 3*NS+5*MS, BASE+3*NS));
    assert(read_at(&c, 4*NS+5*MS) == BASE+4*NS+4*MS);
    uint8_t p[44];
    packet(p, 0, 4, 0, 0);
    p[6] = 2;
    assert(!buffered_clock_feed(&c, p, 44, 4*NS+6*MS));
    uint64_t before = read_at(&c, 4*NS+50*MS);
    packet(p, 8, 4, BASE+4*NS+10*MS, 0);
    assert(buffered_clock_feed(&c, p, 44, 4*NS+50*MS));
    assert(read_at(&c, 4*NS+50*MS) == before);
}

static void extended_follow(void) {
    buffered_clock_t c = {0};
    uint8_t sync[44], f[96] = {0};
    for (unsigned i=0; i<3; ++i) {
        packet(sync,0,i,0,0);
        sync[6] = 6;
        sync[7] = 8;
        packet(f,8,i,BASE+i*NS, (int64_t)(3600 * NS * 65536));
        f[3] = sizeof(f);
        f[6] = 4;
        f[7] = 8;
        f[45] = f[77] = 3;
        f[47] = 28;
        f[79] = 16;
        assert(!buffered_clock_feed(&c,sync,44,i*NS));
        assert(buffered_clock_feed(&c,f,sizeof(f),i*NS+MS));
    }
    assert(read_at(&c,3*NS) == BASE + 3603*NS);
    memset(&c,0,sizeof(c));
    packet(sync,0,5,0,65536);
    sync[6] = 2;
    packet(f,8,5,BASE,INT64_MAX-1);
    assert(!buffered_clock_feed(&c,sync,44,0));
    assert(!buffered_clock_feed(&c,f,44,MS));
    packet(sync,0,6,0,-65536);
    sync[6] = 2;
    packet(f,8,6,BASE,INT64_MIN+1);
    assert(!buffered_clock_feed(&c,f,44,2*MS));
    assert(!buffered_clock_feed(&c,sync,44,3*MS));
    packet(sync,0,7,0,0);
    sync[6] = 2;
    packet(f,8,7,UINT64_MAX - 100*NS,(int64_t)(3600*NS*65536));
    assert(!buffered_clock_feed(&c,sync,44,4*MS));
    assert(!buffered_clock_feed(&c,f,44,5*MS));
    assert(!c.count);
}

/* Mac 24 joining a second speaker: 1,697,506.5 s in one step,
 * eight samples a second, then steady to 2 ms. Later the same step back. */
static void group_epoch(void) {
    buffered_clock_t c = {0};
    const uint64_t jump = UINT64_C(1697506513700000), gap = 125*MS;
    uint64_t network = 0;
    for (unsigned i=0; i<120; i++) {
        uint64_t t = i*gap, far = i/40 == 1 ? jump : 0;
        int changing = i >= 40 && i%40 < 2;
        assert(sync_at(&c,i,t+(i%3)*MS,BASE+t+far) == !changing);
        if (i < 2) continue;
        network = read_at(&c,t+10*MS);
        uint64_t want = BASE+t+10*MS+(changing ? jump-far : far);
        assert(network+3*MS > want && network < want+3*MS);
    }
    /* Outliers that disagree, or come between good samples, change nothing. */
    for (unsigned i=120; i<160; i++) {
        uint64_t t = i*gap, off = i%2 ? 0 : i%4 ? jump : 2*NS;
        assert(sync_at(&c,i,t,BASE+t+off) == !off);
        assert(read_at(&c,t+MS) < BASE+t+4*MS);
    }
    for (unsigned i=160; i<166; i++)
        assert(!sync_at(&c,i,i*gap,BASE+i*gap+(i-150)*5*NS));
    /* A delay of less than a second is not a change of epoch. */
    for (unsigned i=166; i<170; i++)
        assert(!sync_at(&c,i,i*gap,BASE+i*gap+500*MS));
}

static void malformed(void) {
    uint8_t p[50];
    buffered_clock_t c = {0};
    packet(p, 0, 1, BASE, 0);
    assert(!buffered_clock_feed(&c, NULL, 44, 1));
    for (unsigned i=0; i<44; i++) assert(!buffered_clock_feed(&c, p, i, 1));
    p[1] = 1;
    assert(!buffered_clock_feed(&c, p, 44, 1));
    packet(p, 9, 1, BASE, 0);
    assert(!buffered_clock_feed(&c, p, 44, 1));
    packet(p, 0, 1, BASE, INT64_MIN);
    assert(!buffered_clock_feed(&c, p, 44, 1));
    packet(p, 0, 1, 1, -65536);
    assert(!buffered_clock_feed(&c, p, 44, 1));
    packet(p, 0, 1, UINT64_MAX, 0);
    assert(!buffered_clock_feed(&c, p, 44, 1));
    memset(p+34, 255, 6);
    assert(!buffered_clock_feed(&c, p, 44, 1));
    packet(p, 0, 1, BASE, 0);
    store(p+40, 4, NS);
    assert(!buffered_clock_feed(&c, p, 44, 1));
    packet(p, 0, 1, BASE, 0);
    p[3] = 50;
    memset(p+44, 0, 6);
    p[47] = 4;
    assert(!buffered_clock_feed(&c, p, 50, 1));
    p[47] = 2;
    assert(buffered_clock_feed(&c, p, 50, 1));
}

int main(void) {
    one_step();
    two_step();
    jitter();
    extended_follow();
    group_epoch();
    malformed();
    return 0;
}
