/*
 * HomeKit Accessory Protocol (HAP) pairing for AirPlay 2.
 *
 * Implements Pair Setup (M1-M6, SRP-6a SHA-512 / 3072-bit group) and Pair
 * Verify (M1-M4, X25519/Ed25519 + ChaCha20-Poly1305), matching Apple's HAP as
 * used by the AirPlay 2 receiver. The SRP matches pyhomekit (padded k/u,
 * minimal-big-endian K/M1/M2). Derived controller long-term public keys are
 * stored so a later Pair Verify can authenticate the controller.
 */
#ifndef HAP_PAIRING_H
#define HAP_PAIRING_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "pairing.h"

typedef struct hap_pairing_s hap_pairing_t;

/* accessory is the receiver's long-term Ed25519 identity (same key advertised
 * as `pk`); accessory_id is the pairing identifier (advertised `pi`). */
hap_pairing_t *hap_pairing_init(pairing_t *accessory, const char *accessory_id);
/* Keep the controller only through verification on this connection. */
void hap_pairing_session_only(hap_pairing_t *h);
void hap_pairing_destroy(hap_pairing_t *h);

/* Feed the TLV8 request body; writes the TLV8 response body. `pin` is the
 * current setup code/password used for this Pair Setup attempt. `require_pin`
 * requires a nonempty secret and refuses transient pairing, so the sender performs
 * the full M1-M6 exchange before verifying the controller key. Returns 0 on success
 * (a response was produced), -1 on a fatal error. */
int hap_pairing_setup(hap_pairing_t *h, const char *pin, int pinlen, int require_pin,
                      int force_transient,
                      const uint8_t *in, size_t inlen,
                      uint8_t *out, size_t outcap, size_t *outlen);
/* The reply `state` (M4) for a guess made too early: Backoff + RetryDelay. */
void hap_pairing_backoff(int state, unsigned seconds, uint8_t *out, size_t cap, size_t *outlen);
int hap_pairing_verify(hap_pairing_t *h, const uint8_t *in, size_t inlen,
                       uint8_t *out, size_t outcap, size_t *outlen);

/* The shared key from a completed Pair Verify / transient Pair Setup (used to
 * derive the encrypted control-channel and DataStream keys). Returns its
 * length (>0) or -1 if not available. */
int hap_pairing_get_shared(hap_pairing_t *h, uint8_t *out, int cap);

/* Derive the HAP control-channel keys from the shared key. Our outgoing
 * (responses) uses read_key, incoming (requests) uses write_key. */
void hap_control_keys(const uint8_t *shared, int len, uint8_t read_key[32], uint8_t write_key[32]);

/* Event/reverse channel keys (Events-Salt), for the type-130 media stream. */
void hap_event_keys(const uint8_t *shared, int len, uint8_t read_key[32], uint8_t write_key[32]);

/* True when a pair-setup method=1 (MFi) M4 can actually be signed: the
 * certificate file exists and either RPIPLAY_MFI_ORACLE is set or the PEM
 * private key can be loaded. The MFi capability bit is advertised only when
 * this is true, so a missing signer does not send macOS into method=1 and its
 * PIN fallback dialog. */
int hap_pairing_mfi_m4_available(void);

/* Pairing management (HAP /pair-add, /pair-remove, /pair-list). */
int hap_pairing_add(hap_pairing_t *h, const uint8_t *id, int idlen, const uint8_t *ltpk);
int hap_pairing_is_transient(hap_pairing_t *h);
int hap_pairing_remove(hap_pairing_t *h, const uint8_t *id, int idlen);
int hap_pairing_list(hap_pairing_t *h, uint8_t *out, size_t cap, size_t *outlen);

#endif /* HAP_PAIRING_H */
