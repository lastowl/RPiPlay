#ifndef RPIPLAY_BUFFERED_CLOCK_H
#define RPIPLAY_BUFFERED_CLOCK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Passive PTPv2 mapping for one sender. The caller zero-initializes state,
 * serializes access, filters peer IP and supplies monotonic nanoseconds.
 * Neither network propagation nor speaker latency is measured here. */
typedef struct {
    uint64_t id;
    uint16_t port;
    uint8_t transport, version, domain, minor_sdo;
} buffered_clock_source_t;

typedef struct {
    buffered_clock_source_t source;
    uint64_t arrival, origin;
    int64_t correction;
    uint16_t sequence;
    uint8_t part;
} buffered_clock_pair_t;

typedef struct {
    buffered_clock_pair_t pending[4];
    buffered_clock_source_t source;
    uint64_t local[3], network[3];
    uint64_t reference, received;
    int64_t adjustment;
    /* A large two-step offset may describe a different epoch than the
     * sender's media anchor. Select the epoch once for each clock lock. */
    uint64_t original[3], original_reference;
    int64_t original_adjustment;
    int media_selected, use_original;
    uint16_t sequence;
    unsigned count;
    /* A sender that joins a speaker group moves to the group's epoch in one
     * step and stays there. Samples that agree with each other but not with
     * the lock are kept here, newest first, until there are enough. */
    struct { uint64_t local, network, original; uint16_t sequence; } jump[2];
    unsigned jumps;
} buffered_clock_t;

/* Accept one datagram. Returns 1 for a completed sample, 0 for ignored
 * packets or a pending pair. The network anchor must name this PTP source. */
int buffered_clock_feed(buffered_clock_t *clock, const uint8_t *packet,
                        size_t size, uint64_t arrival_ns);

/* Same freshness and identity checks, before two-step correction. */
int buffered_clock_original(const buffered_clock_t *clock, uint64_t timeline_id,
                            uint64_t monotonic_ns, uint64_t *network_ns);

/* Returns 1 and writes an estimate only for a fresh, locked timeline. */
int buffered_clock_now(const buffered_clock_t *clock, uint64_t timeline_id,
                       uint64_t monotonic_ns, uint64_t *network_ns);

#ifdef __cplusplus
}
#endif
#endif
