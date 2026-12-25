#include "buffered_clock.h"

/* Conservative local playback policy. These are not protocol constants. */
#define SECOND UINT64_C(1000000000)
#define FRESH (3 * SECOND)
#define PAIR_LIMIT (SECOND / 4)
#define MAX_JITTER (SECOND / 50)
enum { SYNC = 1, FOLLOW = 2 };

static uint64_t read_be(const uint8_t *p, unsigned n) {
    uint64_t v = 0;
    while (n--) v = (v << 8) | *p++;
    return v;
}

static int same_source(const buffered_clock_source_t *a, const buffered_clock_source_t *b) {
    return a->id == b->id && a->port == b->port && a->domain == b->domain &&
           a->transport == b->transport && a->version == b->version && a->minor_sdo == b->minor_sdo;
}

static int parse(buffered_clock_pair_t *m, const uint8_t *p, size_t n) {
    if (!p || n < 44 || n != read_be(p+2, 2) || (p[1] != 2 && p[1] != 0x12)) return 0;
    unsigned type = p[0] & 15;
    if (type != 0 && type != 8) return 0;
    /* Only skip well-framed optional TLVs. */
    for (size_t i = 44; i < n; ) {
        if (n-i < 4) return 0;
        size_t len = read_be(p+i+2, 2);
        if ((len & 1) || len > n-i-4) return 0;
        i += 4+len;
    }
    m->source = (buffered_clock_source_t){read_be(p+20,8), (uint16_t)read_be(p+28,2),
        p[0] >> 4, p[1], p[4], p[5]};
    if (!m->source.id || m->source.id == UINT64_MAX ||
        !m->source.port || m->source.port == UINT16_MAX) return 0;
    m->sequence = (uint16_t)read_be(p+30,2);
    m->part = type == 8 ? FOLLOW : (p[6] & 2) ? SYNC : 0;
    /* Mac AirPlay sends Follow_Up clock offsets larger than one second.
     * Only apply these to a matching two-step Sync, never standalone. */
    uint64_t raw = read_be(p+8,8);
    uint64_t magnitude = raw >> 63 ? 0-raw : raw;
    if (magnitude >= INT64_MAX || (type != 8 && magnitude > SECOND * 65536)) return 0;
    m->correction = raw >> 63 ? -(int64_t)magnitude : (int64_t)magnitude;
    uint64_t seconds = read_be(p+34,6), ns = read_be(p+40,4);
    if (ns >= SECOND || seconds > (UINT64_MAX-ns)/SECOND) return 0;
    m->origin = seconds * SECOND + ns;
    return m->part == SYNC || m->origin != 0;
}

/* Cache either half, including when the general socket was serviced first.
 * Always timestamp a pair at Sync reception, irrespective of packet order. */
static int combine(buffered_clock_t *c, buffered_clock_pair_t *m) {
    buffered_clock_pair_t *slot = NULL;
    for (size_t i = 0; i < sizeof(c->pending)/sizeof(c->pending[0]); i++) {
        buffered_clock_pair_t *p = &c->pending[i];
        if (p->part && m->arrival >= p->arrival && m->arrival-p->arrival > PAIR_LIMIT)
            p->part = 0;
        if (p->part && p->sequence == m->sequence && same_source(&p->source,&m->source)) {
            if (p->part == m->part || m->arrival < p->arrival) return 0;
            if (p->part == SYNC) m->arrival = p->arrival;
            else m->origin = p->origin;
            if ((p->correction > 0 && m->correction > INT64_MAX - p->correction) ||
                (p->correction < 0 && m->correction < INT64_MIN - p->correction)) {
                p->part = 0;
                return 0;
            }
            m->correction += p->correction;
            p->part = 0;
            return 1;
        }
        if (!slot || !p->part || (slot->part && p->arrival < slot->arrival)) slot = p;
    }
    *slot = *m;
    return 0;
}

static uint64_t median(uint64_t a, uint64_t b, uint64_t c) {
    if (a > b) { uint64_t t = a; a = b; b = t; }
    return c < a ? a : c > b ? b : c;
}

/* Keep time continuous across updates. Slew toward the median at up to
 * 1000 ppm. This bound avoids a backwards jump when packet delay increases. */
static uint64_t project(uint64_t reference, int64_t step, uint64_t elapsed) {
    int64_t limit = (int64_t)(elapsed/1000);
    if (step > limit) step = limit;
    if (step < -limit) step = -limit;
    return reference + (uint64_t)((int64_t)elapsed + step);
}

int buffered_clock_now(const buffered_clock_t *c, uint64_t id, uint64_t now, uint64_t *network) {
    if (!c || !network || c->count != 3 || id != c->source.id ||
        now < c->received || now-c->local[0] > FRESH) return 0;
    *network = project(c->reference, c->adjustment, now-c->received);
    return 1;
}

int buffered_clock_original(const buffered_clock_t *c, uint64_t id, uint64_t now, uint64_t *network) {
    if (!buffered_clock_now(c, id, now, network)) return 0;
    *network = project(c->original_reference, c->original_adjustment, now-c->received);
    return 1;
}

static uint64_t apart(uint64_t a, uint64_t b) { return a > b ? a-b : b-a; }

static int follows(uint16_t sequence, uint16_t before) {
    uint16_t step = (uint16_t)(sequence - before);
    return step && step < 0x8000;
}

/* One step of more than a second, seen in three samples in a row that agree
 * within the usual jitter. Returns 1 with the first two as the new history. */
static int jumped(buffered_clock_t *c, const buffered_clock_pair_t *m, uint64_t origin) {
    if (c->jumps) {
        uint64_t dt = m->arrival-c->jump[0].local;
        if (m->arrival <= c->jump[0].local || dt > FRESH || origin <= c->jump[0].network ||
            !follows(m->sequence,c->jump[0].sequence) ||
            apart(dt,origin-c->jump[0].network) > MAX_JITTER) c->jumps = 0;
    }
    if (c->jumps == 2) {
        for (unsigned i = 0; i < 2; i++) {
            c->local[i] = c->jump[i].local;
            c->network[i] = c->jump[i].network;
            c->original[i] = c->jump[i].original;
        }
        return 1;
    }
    c->jump[1] = c->jump[0];
    c->jump[0].local = m->arrival;
    c->jump[0].network = origin;
    c->jump[0].original = m->origin;
    c->jump[0].sequence = m->sequence;
    c->jumps++;
    return 0;
}

int buffered_clock_feed(buffered_clock_t *c, const uint8_t *packet, size_t size, uint64_t now) {
    buffered_clock_pair_t m = {0};
    if (!c || !parse(&m, packet, size) || now < c->received) return 0;
    m.arrival = now;
    int active = c->count && now-c->local[0] <= FRESH;
    if (active && !same_source(&c->source, &m.source)) return 0;
    if (m.part && !combine(c, &m)) return 0;

    int64_t ns = m.correction / 65536;
    if (ns < 0 && m.origin <= (uint64_t)-ns) return 0;
    /* Reserve headroom for positive correction, projection and holdover. */
    if (m.origin > UINT64_MAX - 10 * SECOND - (ns > 0 ? (uint64_t)ns : 0)) return 0;
    uint64_t origin = ns < 0 ? m.origin - (uint64_t)-ns : m.origin + (uint64_t)ns;
    if (active) {
        if (!follows(m.sequence,c->sequence) || m.arrival <= c->local[0]) return 0;
        uint64_t dt = m.arrival-c->local[0];
        /* c->network[0] + dt cannot overflow: see the headroom above. */
        uint64_t error = apart(origin,c->network[0]+dt);
        if (c->count == 3 && error > SECOND) {
            if (!jumped(c,&m,origin)) return 0;
            c->count = 2;
        } else if (origin <= c->network[0] || error > MAX_JITTER) return 0;
    } else {
        c->source = m.source;
        c->count = 0;
    }
    c->jumps = 0;
    if (c->count < 3) {
        c->adjustment = 0;
        c->media_selected = 0;
        c->use_original = 0;
    }

    /* Require three samples within the acquisition window. */
    if (c->count == 2 && m.arrival-c->local[1] > FRESH) c->count = 1;
    int locked = c->count == 3;
    if (locked) {
        c->reference = project(c->reference, c->adjustment, now-c->received);
        c->original_reference = project(c->original_reference, c->original_adjustment, now-c->received);
    }
    for (unsigned i = 2; i > 0; i--) {
        c->local[i] = c->local[i-1];
        c->network[i] = c->network[i-1];
        c->original[i] = c->original[i-1];
    }
    c->original[0] = m.origin;
    c->sequence = m.sequence;
    c->received = now;
    c->local[0] = m.arrival;
    c->network[0] = origin;
    if (c->count < 3) c->count++;
    if (c->count == 3) {
        uint64_t target = median(origin, c->network[1] + (m.arrival-c->local[1]),
                                 c->network[2] + (m.arrival-c->local[2]));
        /* A two-step correction cannot take effect before Follow_Up.
         * Rebase at completion to keep intervening clock reads monotonic. */
        target += now-m.arrival;
        if (!locked) c->reference = target;
        c->adjustment = target < c->reference ? -(int64_t)(c->reference-target)
                                             : (int64_t)(target-c->reference);
        /* Filter original timestamps separately. A changing correction
         * must not introduce drift into an original-epoch media stream. */
        target = median(m.origin, c->original[1] + (m.arrival-c->local[1]),
                        c->original[2] + (m.arrival-c->local[2])) + (now-m.arrival);
        if (!locked) c->original_reference = target;
        c->original_adjustment = target < c->original_reference
            ? -(int64_t)(c->original_reference-target) : (int64_t)(target-c->original_reference);
    }
    return 1;
}
