/* Deterministic receive times. No system clock changes or network IO. */
#include <assert.h>
#include "../../lib/ptp.c"

#define SEC UINT64_C(1000000000)
/* These cases name IPv4 clocks by number. */
static ptp_address_t ipv4(uint32_t n) {
    ptp_address_t a = {{0}, 4};
    memcpy(a.bytes,&n,4);
    return a;
}
static void set_peers(ptp_t *p, const uint32_t *list, size_t n) {
    ptp_address_t a[PTP_MAX_PEERS+1];
    for (size_t i=0; list && i<n && i<=PTP_MAX_PEERS; i++) a[i] = ipv4(n > PTP_MAX_PEERS ? *list : list[i]);
    ptp_set_peers(p,list ? a : NULL,n);
}
static buffered_clock_t *source(ptp_t *p, uint32_t n) {
    ptp_address_t a = ipv4(n);
    return source_locked(p,&a);
}
static void init(ptp_t *p, uint32_t primary) {
    memset(p,0,sizeof(*p));
    p->peer = ipv4(primary);
    assert(!pthread_mutex_init(&p->lock,NULL));
}

static int sample(ptp_t *p, uint32_t addr, unsigned id, unsigned seq,
                  uint64_t local, uint64_t origin, int part) {
    uint8_t msg[44] = {0,2,0,44};
    if (part == 1) msg[6] = 2;
    if (part == 2) msg[0] = 8;
    msg[27] = id;
    msg[29] = 1;
    msg[30] = seq>>8;
    msg[31] = seq;
    uint32_t s = htonl(origin/SEC), ns = htonl(origin%SEC);
    memcpy(msg+36,&s,4);
    memcpy(msg+40,&ns,4);
    buffered_clock_t *clock = source(p,addr);
    return clock && buffered_clock_feed(clock,msg,sizeof(msg),local);
}

static void acquire(ptp_t *p,uint32_t addr,unsigned id,unsigned epoch) {
    for (unsigned i=0; i<3; ++i)
        assert(sample(p,addr,id,i,(i+1)*SEC,(epoch+i+1)*SEC,0));
}

static void membership(void) {
    uint32_t primary = htonl(0x0a000001), a = htonl(0x0a000002), b = htonl(0x0a000003);
    ptp_t p;
    init(&p,primary);
    uint64_t t;
    acquire(&p,primary,10,50);
    assert(!sample(&p,a,11,1,SEC,7*SEC,0));
    set_peers(&p,(uint32_t[]){a,b,a,primary},4);
    assert(!sample(&p,a,11,0,SEC/2,0,1));
    assert(!sample(&p,b,11,0,SEC/2,7*SEC,2));
    acquire(&p,a,11,80);
    assert(estimate_locked(&p,11,3*SEC,&t) && t==83*SEC);
    set_peers(&p,(uint32_t[]){b,a},2);
    assert(estimate_locked(&p,11,3*SEC,&t) && t==83*SEC);
    acquire(&p,b,11,99);
    assert(!estimate_locked(&p,11,3*SEC,&t));
    assert(estimate_locked(&p,10,3*SEC,&t) && t==53*SEC);
    set_peers(&p,&b,1);
    assert(!source(&p,a));
    assert(estimate_locked(&p,11,3*SEC,&t) && t==102*SEC);
    set_peers(&p,&a,PTP_MAX_PEERS+1);
    set_peers(&p,NULL,1);
    assert(estimate_locked(&p,11,3*SEC,&t));
    set_peers(&p,NULL,0);
    assert(!estimate_locked(&p,11,3*SEC,&t));
    assert(estimate_locked(&p,10,3*SEC,&t));
    set_peers(&p,&a,1);
    assert(!estimate_locked(&p,11,3*SEC,&t));
    acquire(&p,a,10,90);
    assert(estimate_locked(&p,10,3*SEC,&t) && t==53*SEC);
    assert(!estimate_locked(&p,10,7*SEC,&t));
    for (unsigned i=0; i<3; i++) {
        assert(sample(&p,a,12,i,(7+i)*SEC,(97+i)*SEC,0));
        assert(estimate_locked(&p,12,(7+i)*SEC,&t)==(i==2));
    }
    pthread_mutex_destroy(&p.lock);
}

/* Independent receiver oscillators run at +40 and -60 ppm. Evaluate both
 * at the same physical time, including the conversion of the read offset. */
static uint64_t local_time(unsigned receiver, uint64_t t) {
    uint64_t base = (10+receiver)*SEC + t;
    return receiver ? base-t*60/1000000 : base+t*40/1000000;
}

static void drift(void) {
    enum { HZ=10, FIRST=2, LAST=FIRST+3600*HZ, QUARTER=900*HZ, OUTAGE=5*HZ };
    ptp_t p[2];
    uint32_t peer = htonl(0x0a000003);
    for (int j=0;j<2;j++) {
        init(&p[j],htonl(0x0a000001+j));
        set_peers(&p[j],&peer,1);
    }
    uint64_t previous[2] = {0}, peak = 0, worst = 0;
    int64_t first_delta = 0, last_delta = 0;
    unsigned losses = 0, recovered = 0, last_pair[2] = {0};
    uint64_t resumed = 0;
    for (unsigned i=0; i<=LAST; ++i) {
        uint64_t elapsed = i*(SEC/HZ), estimates[2];
        uint64_t read_time = elapsed+SEC/20, truth = 100*SEC+read_time;
        unsigned quarter = i/QUARTER, phase = i%QUARTER;
        int outage_cycle = quarter && quarter < 4;
        int both = 1;
        for (unsigned j=0; j<2; ++j) {
            /* Every 15 minutes disconnect one receiver for five seconds.
             * On the second recovery, also lose the second Follow_Up. */
            int affected = outage_cycle && j == quarter%2;
            int offline = affected && phase < OUTAGE;
            int rejoining = affected && phase >= OUTAGE && phase < OUTAGE+4;
            int drop = rejoining ? (quarter == 2 && phase == OUTAGE+1)
                                 : (j && i%19 == 18 && !offline);
            uint64_t delay = 100000+((i*17+j*7)%31)*10000;
            if (!offline) {
                /* Alternate loss of Sync and Follow_Up. A surviving half
                 * must never attach to the wrong sample at sequence wrap. */
                int lose_sync = drop && !rejoining && (i/19)%2;
                if (!lose_sync)
                    assert(!sample(&p[j],peer,42,65520+i,local_time(j,elapsed+delay),0,1));
                if (!drop || lose_sync)
                    assert(sample(&p[j],peer,42,65520+i,local_time(j,elapsed+delay+500000),
                                  100*SEC+elapsed,2) == !drop);
                losses += drop;
                if (!drop) last_pair[j] = i;
                if (rejoining) {
                    /* Measure at Follow_Up completion, not the later
                     * playback poll. The second outage loses a pair. */
                    uint64_t completion = elapsed+delay+500000;
                    if (phase == OUTAGE) resumed = completion;
                    int ready = estimate_locked(&p[j],42,local_time(j,completion),&estimates[j]);
                    unsigned at = OUTAGE+2+(quarter==2);
                    assert(ready == (phase >= at));
                    if (phase == at) {
                        printf("receiver %u reacquired %llu ns after first fresh pair\n",
                               j,(unsigned long long)(completion-resumed));
                        recovered++;
                    }
                }
            }
            int locked = estimate_locked(&p[j],42,local_time(j,read_time),&estimates[j]);
            /* Polling 50 ms after each tick avoids ambiguity near
             * the three-second holdover boundary. */
            if (i < FIRST) assert(!locked);
            else if (offline) assert(locked == (i-last_pair[j] < 3*HZ));
            else if (rejoining) assert(locked == (phase >= OUTAGE+2+(quarter==2)));
            else assert(locked);
            if (!locked) { both = 0; continue; }
            assert(estimates[j] > previous[j]);
            previous[j] = estimates[j];
            uint64_t err = estimates[j] > truth ? estimates[j]-truth : truth-estimates[j];
            if (err>worst) worst=err;
        }
        if (!both) continue;
        last_delta = (int64_t)estimates[0] - (int64_t)estimates[1];
        if (i==FIRST) first_delta = last_delta;
        uint64_t delta = (uint64_t)llabs(last_delta);
        if (delta>peak) peak=delta;
    }
    int64_t drift_ns = last_delta-first_delta;
    printf("3600 simulated seconds, %u lost half-pairs outside outages, "
           "peak separation %llu ns, worst absolute error %llu ns, "
           "net relative drift %lld ns\n", losses, (unsigned long long)peak,
           (unsigned long long)worst, (long long)drift_ns);
    assert(recovered == 3 && losses > 1800);
    assert(peak < 1000000 && worst < 1000000 && llabs(drift_ns) < 1000000);
    for (int j=0;j<2;j++) pthread_mutex_destroy(&p[j].lock);
}

/* A fixed 1.25 ms transit time is exactly compensated by a symmetric
 * 2.5 ms RTT. With 2 ms outbound and 0.5 ms return the same RTT leaves
 * 0.75 ms bias. A secondary peer must never inherit the sender's RTT. */
static void path_delay(void) {
    ptp_t p;
    uint32_t sender = htonl(0x0a000001), other = htonl(0x0a000002);
    init(&p,sender);
    set_peers(&p,&other,1);
    uint64_t t;
    for (unsigned i=1;i<=3;i++) {
        assert(sample(&p,sender,10,i,i*SEC+1250000,(50+i)*SEC,0));
        assert(sample(&p,other,11,i,i*SEC+250000,(50+i)*SEC,0));
    }
    assert(estimate_locked(&p,10,4*SEC,&t) && t==54*SEC-1250000);
    p.delay_ns = 1250000;
    assert(estimate_locked(&p,10,4*SEC,&t) && t==54*SEC);
    assert(estimate_locked(&p,11,4*SEC,&t) && t==54*SEC-250000);
    assert(!estimate_locked(&p,10,7*SEC,&t));
    for (unsigned i=7;i<=9;i++)
        assert(sample(&p,sender,10,i,i*SEC+2000000,(50+i)*SEC,0));
    assert(estimate_locked(&p,10,10*SEC,&t) && t==60*SEC-750000);
    pthread_mutex_destroy(&p.lock);
}

static void media_epochs(void) {
    const uint32_t primary = htonl(0x0a000001);
    const int64_t offsets[] = {102927279031260LL,-102927279031260LL,314526};
    for (unsigned i=0;i<3;i++) {
        ptp_t p;
        init(&p,primary);
        uint64_t t, epoch = 1683707;
        int64_t offset = offsets[i];
        /* Change the correction by 20 us/s, including a 5 s outage.
         * Reacquire on the old track and then a corrected-epoch track. */
        for (unsigned j=1;j<=3618;j++) {
            if ((j>=1800 && j<1805) || (j>=3610 && j<3615)) continue;
            uint8_t follow[44] = {8,2,0,44};
            follow[27] = 13;
            follow[29] = 1;
            follow[30] = j >> 8;
            follow[31] = j;
            uint32_t seconds = htonl(epoch+j);
            memcpy(follow+36,&seconds,4);
            int64_t varying = offset + (i<2 && j>3 ? (int64_t)(j-3)*20000 : 0);
            uint64_t raw = (uint64_t)varying * 65536;
            for (int k=15;k>=8;k--) { follow[k] = raw; raw >>= 8; }
            assert(!sample(&p,primary,13,j,j*SEC,0,1));
            assert(buffered_clock_feed(&p.clock,follow,44,j*SEC+1000));
            if (j<3 || (j>=1805 && j<1807) || (j>=3615 && j<3617)) continue;
            uint64_t now = j*SEC + 1000000;
            uint64_t expected = epoch*SEC + now;
            uint64_t anchor = epoch+j;
            if (j==3 && i<2) {
                uint64_t unrelated = epoch+1000;
                assert(!estimate_media_locked(&p,13,now,&unrelated,&t));
                assert(!p.clock.media_selected);
            }
            if (j>=3617) anchor = (expected+(uint64_t)varying)/SEC;
            assert(estimate_media_locked(&p,13,now,&anchor,&t));
            if (j>=3617 || i==2) {
                uint64_t network;
                assert(estimate_locked(&p,13,now,&network) && t==network);
            } else assert(t == expected);
            if (j!=3) continue;
            uint64_t original = (epoch+4)*SEC;
            uint64_t corrected = original+(uint64_t)offset;
            anchor = epoch+4;
            assert(estimate_locked(&p,13,4*SEC,&t) && t == corrected);
            assert(!estimate_media_locked(&p,14,4*SEC,&anchor,&t));
            assert(estimate_media_locked(&p,13,4*SEC,&anchor,&t));
            assert(t == (i<2 ? original : corrected));
            assert(estimate_media_locked(&p,13,5*SEC,&anchor,&t));
            assert(t == (i<2 ? original : corrected)+SEC);
            assert(estimate_locked(&p,13,5*SEC,&t) && t == corrected+SEC);
            assert(!estimate_media_locked(&p,13,7*SEC,&anchor,&t));
        }
        pthread_mutex_destroy(&p.lock);
    }
}

static void group_handover(void) {
    uint32_t primary = htonl(0x0a000001), other = htonl(0x0a000002);
    for (int mode = 0; mode < 8; mode++) {
        ptp_t p;
        init(&p,primary);
        set_peers(&p,&other,1);
        p.bridge_enabled = mode != 1;
        acquire(&p,primary,10,50);
        acquire(&p,other,11,9000);
        timing_peer_t *peer = &p.extra[PTP_MAX_PEERS-1];
        p.trace.master = mode == 2 ? 12 : 11;
        peer->trace.master = 11;
        p.trace.announced = peer->trace.announced = 3*SEC;
        uint64_t t, anchor = 53;
        assert(estimate_media_locked(&p,10,3*SEC,&anchor,&t) && t == 53*SEC);
        for (unsigned i = 4; i <= 7; i++)
            assert(sample(&p,other,11,i,i*SEC,(9000+i)*SEC,0));
        if (mode != 3) p.trace.announced = 7*SEC;
        peer->trace.announced = 7*SEC;
        if (mode == 4) set_peers(&p,NULL,0);
        if (mode == 5) peer->clock.original_reference += SEC;
        if (mode == 6) peer->trace.master = 12;
        int ok = estimate_media_locked(&p,mode == 7 ? 13 : 10,7*SEC,&anchor,&t);
        assert(ok == (mode == 0));
        if (ok) assert(t == 57*SEC);
        pthread_mutex_destroy(&p.lock);
    }
}

int main(void) {
    group_handover();
    media_epochs();
    path_delay();
    membership();
    drift();
    return 0;
}
