/* Passive AirPlay 2 PTP follower. Never adjusts the system clock. */
#ifndef PTP_H
#define PTP_H

#include "logger.h"
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct ptp_s ptp_t;

enum { PTP_MAX_PEERS = 48 };   /* an IPv6 sender lists several for each speaker */
/* As in netaddr.h: 4 or 16 bytes. All zero is no address. */
typedef struct {
    uint8_t bytes[16];
    int length;
} ptp_address_t;
/* Replace approved extra sources. No traffic is sent to them. The control
 * sender stays eligible until ptp_stop. */
void ptp_set_peers(ptp_t *ptp, const ptp_address_t *addresses, size_t count);
/* Optional one-way estimate applies only to this control sender's
 * address. Zero preserves raw passive timing. peer_ip is text from
 * netaddr_text. IPv6 is only listened to for an IPv6 sender. */
ptp_t *ptp_start(logger_t *logger, const char *peer_ip, unsigned delay_ns);
/* Estimate peer network time. Fails closed on stale or mismatched time. */
int ptp_now(ptp_t *ptp, uint64_t timeline_id, uint64_t *network_ns);
/* Choose a time base for the current audio session using its rate anchor. */
int ptp_media_now(ptp_t *ptp, uint64_t timeline_id, uint64_t anchor_seconds,
                  uint64_t *network_ns);
void ptp_stop(ptp_t *ptp);

#ifdef __cplusplus
}
#endif
#endif /* PTP_H */
