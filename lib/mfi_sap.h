/**
 * MFi-SAP responder for AirPlay 2 "POST /auth-setup" (MFi session
 * authentication protocol, v1).
 *
 * The sender sends version byte 0x01 plus its 32-byte X25519 public key.
 * We answer with our X25519 public key, our MFi certificate container
 * (the PKCS#7 blob byte-for-byte), and our ECDSA P-256 signature over
 * SHA-256(our_pub || sender_pub), encrypted with AES-128-CTR under keys
 * derived from the X25519 shared secret (SHA-1("AES-KEY"||shared),
 * SHA-1("AES-IV"||shared)). See openairplay.github.io airplay-spec,
 * "POST /auth-setup", and the DiPlay/MockMFI reference implementation.
 *
 * The identity is a licensed MFi key pair (PKCS#8 unencrypted P-256 +
 * matching PKCS#7 certificate issued by an Apple Accessories CA). It is
 * a user-supplied credential, never shipped with the source.
 */

#ifndef MFI_SAP_H
#define MFI_SAP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Load identity.pk8 + certificate.p7b from a directory (DiPlay layout).
 * Returns 0 on success, -1 on any failure (missing file, non-P-256 key,
 * key/certificate mismatch). Calling again replaces the previous identity. */
int mfi_sap_load_dir(const char *dir);

/* True once a valid /auth-setup identity is loaded. raop_get_features()
 * advertises feature bit 26 (HasUnifiedAdvertiserInfo) only when this is
 * true AND hap_pairing_mfi_m4_available() (lib/hap_pairing.h) supplies a
 * method=1 M4 signer; otherwise macOS would pick method=1, fail M4 and fall
 * back to an impossible PIN dialog. */
int mfi_sap_enabled(void);

/* Handle one /auth-setup request body. Writes the response body into
 * resp (suggest cap >= 4096) and returns its length, or 0 to reject the
 * request (malformed body, zero shared secret, or signature failure). */
size_t mfi_sap_handle(const uint8_t *body, size_t len, uint8_t *resp, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* MFI_SAP_H */
