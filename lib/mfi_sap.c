/**
 * MFi-SAP responder for AirPlay 2 "POST /auth-setup" — see mfi_sap.h.
 *
 * Wire contract (verified against the DiPlay 0.2.22 shipped code via the
 * MockMFI libmfi reference, and the openairplay auth-setup spec):
 *
 *   request  33 bytes: 0x01 | sender X25519 public key (32)
 *   response 32 + 4 + certlen + 4 + siglen bytes:
 *              our X25519 public key
 *              u32be length | MFi certificate container (PKCS#7, verbatim)
 *              u32be length | AES-128-CTR encrypted ECDSA signature
 *
 *   key  = SHA-1("AES-KEY" || shared)[0..16)
 *   iv   = SHA-1("AES-IV"  || shared)[0..16)
 *   sig  = 64-byte raw r||s ECDSA P-256 over SHA-256(our_pub || sender_pub)
 *          (the "major 3" software-identity flavour; a "major 2" accessory
 *          signs SHA-1 of the same input instead)
 */

#include "mfi_sap.h"
#include "crypto.h"

#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/obj_mac.h>
#include <openssl/rand.h>
#include <openssl/x509.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SAP_VERSION 1
#define SAP_BODY_BYTES 33

/* A licensed MFi pack is 607-658 bytes; keep a generous but bounded copy. */
#define SAP_MAX_CERT 2048

static EVP_PKEY *sap_key = NULL;
static unsigned char sap_cert[SAP_MAX_CERT];
static size_t sap_cert_len = 0;

static unsigned char *read_file(const char *path, size_t *len, size_t max_len) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    unsigned char *buf = malloc(max_len);
    size_t n = buf ? fread(buf, 1, max_len, f) : 0;
    fclose(f);
    if (!buf || n == 0 || n >= max_len) {
        free(buf);
        return NULL;
    }
    *len = n;
    return buf;
}

static int is_p256(EVP_PKEY *pkey) {
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
    if (EVP_PKEY_base_id(pkey) != EVP_PKEY_EC)
        return 0;
#else
    if (EVP_PKEY_type(pkey->type) != EVP_PKEY_EC)
        return 0;
#endif
    EC_KEY *ec = EVP_PKEY_get1_EC_KEY(pkey);
    if (!ec)
        return 0;
    int ok = EC_GROUP_get_curve_name(EC_KEY_get0_group(ec)) == NID_X9_62_prime256v1;
    EC_KEY_free(ec);
    return ok;
}

/* True when the certificate container embeds the public key point of the
 * private key (it is stored as an uncompressed 65-byte octet string). This
 * avoids full PKCS#7 chain parsing across OpenSSL versions; the functional
 * proof of matching is the sender verifying our signature with this cert. */
static int cert_matches_key(const unsigned char *cert, size_t cert_len, EVP_PKEY *pkey) {
    EC_KEY *ec = EVP_PKEY_get1_EC_KEY(pkey);
    if (!ec)
        return 0;
    const EC_GROUP *group = EC_KEY_get0_group(ec);
    unsigned char point[65];
    size_t plen = EC_POINT_point2oct(group, EC_KEY_get0_public_key(ec),
                                     POINT_CONVERSION_UNCOMPRESSED, point,
                                     sizeof(point), NULL);
    EC_KEY_free(ec);
    if (plen != sizeof(point))
        return 0;
    if (cert_len < plen)
        return 0;
    for (size_t i = 0; i + plen <= cert_len; i++)
        if (!memcmp(cert + i, point, plen))
            return 1;
    return 0;
}

int mfi_sap_load_dir(const char *dir) {
    char path[512];
    size_t key_len = 0, cert_len = 0;
    unsigned char *key_der = NULL, *cert_der = NULL;
    const unsigned char *p;
    EVP_PKEY *pkey = NULL;

    if (!dir) {
        /* Release the previous identity (if any). */
        if (sap_key) {
            EVP_PKEY_free(sap_key);
            sap_key = NULL;
        }
        sap_cert_len = 0;
        return 0;
    }
    if (!*dir || strlen(dir) > sizeof(path) - 32)
        return -1;
    snprintf(path, sizeof(path), "%s/identity.pk8", dir);
    key_der = read_file(path, &key_len, 512);
    snprintf(path, sizeof(path), "%s/certificate.p7b", dir);
    cert_der = read_file(path, &cert_len, SAP_MAX_CERT);
    if (!key_der || !cert_der)
        goto failed;

    p = key_der;
    pkey = d2i_AutoPrivateKey(NULL, &p, (long)key_len);
    if (!pkey || !is_p256(pkey))
        goto failed;
    if (!cert_matches_key(cert_der, cert_len, pkey))
        goto failed;

    mfi_sap_load_dir(NULL); /* release any previous identity */
    sap_key = pkey;
    memcpy(sap_cert, cert_der, cert_len);
    sap_cert_len = cert_len;
    free(key_der);
    free(cert_der);
    return 0;

failed:
    if (pkey)
        EVP_PKEY_free(pkey);
    free(key_der);
    free(cert_der);
    return -1;
}

int mfi_sap_enabled(void) { return sap_key != NULL; }

static int ecdsa_digest_raw(const unsigned char *digest, size_t digest_len,
                            unsigned char raw[64]) {
    EVP_PKEY_CTX *ctx = NULL;
    ECDSA_SIG *sig = NULL;
    unsigned char der[128];
    size_t der_len = sizeof(der);
    const BIGNUM *r, *s;
    int ok = 0;

    ctx = EVP_PKEY_CTX_new(sap_key, NULL);
    if (!ctx || EVP_PKEY_sign_init(ctx) <= 0 ||
        EVP_PKEY_CTX_set_signature_md(ctx, EVP_sha256()) <= 0 ||
        EVP_PKEY_sign(ctx, der, &der_len, digest, digest_len) <= 0)
        goto done;
    /* Wire format is fixed-width r||s, not DER. */
    const unsigned char *p = der;
    sig = d2i_ECDSA_SIG(NULL, &p, (long)der_len);
    if (!sig)
        goto done;
    ECDSA_SIG_get0(sig, &r, &s);
    memset(raw, 0, 64);
    if (BN_bn2bin(r, raw + 32 - BN_num_bytes(r)) > 0 &&
        BN_bn2bin(s, raw + 64 - BN_num_bytes(s)) > 0)
        ok = 1;
done:
    if (sig)
        ECDSA_SIG_free(sig);
    if (ctx)
        EVP_PKEY_CTX_free(ctx);
    return ok;
}

/* Our own X25519 step: fresh ephemeral key pair, shared secret with peer.
 * Returns 0 when the peer key is unusable (malformed or low-order point).
 * crypto.c's wrappers call handle_error() (which exits) on derivation
 * failure, which hostile /auth-setup input must not be able to trigger. */
static int sap_x25519(uint8_t ours_pub[32], const uint8_t peer_pub[32], uint8_t shared[32]) {
    EVP_PKEY *priv = NULL, *peer = NULL;
    EVP_PKEY_CTX *ctx = NULL;
    unsigned char priv_raw[32];
    size_t l;
    int ok = 0;

    memset(shared, 0, 32);
    if (RAND_bytes(priv_raw, sizeof(priv_raw)) != 1)
        return 0;
    priv = EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, NULL, priv_raw, 32);
    peer = EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, NULL, peer_pub, 32);
    if (!priv || !peer)
        goto done;
    ctx = EVP_PKEY_CTX_new(priv, NULL);
    l = 32;
    if (!ctx || EVP_PKEY_derive_init(ctx) <= 0 ||
        EVP_PKEY_derive_set_peer(ctx, peer) <= 0 ||
        EVP_PKEY_derive(ctx, shared, &l) <= 0 || l != 32)
        goto done;
    l = 32;
    if (EVP_PKEY_get_raw_public_key(priv, ours_pub, &l) != 1 || l != 32) {
        memset(shared, 0, 32);
        goto done;
    }
    ok = 1;
done:
    if (ctx)
        EVP_PKEY_CTX_free(ctx);
    if (priv)
        EVP_PKEY_free(priv);
    if (peer)
        EVP_PKEY_free(peer);
    return ok;
}

size_t mfi_sap_handle(const uint8_t *body, size_t len, uint8_t *resp, size_t cap) {
    uint8_t ours[32], digest[32], key[16], iv[16], sig[64], enc[64];
    uint8_t sha1_out[20];
    uint8_t shared[32];
    unsigned char acc;
    size_t n = 0;
    int i;

    if (!sap_key || !body || len != SAP_BODY_BYTES || body[0] != SAP_VERSION ||
        !resp || cap < 32 + 4 + sap_cert_len + 4 + 64)
        return 0;

    if (!sap_x25519(ours, body + 1, shared))
        return 0;

    /* A zero shared secret (low-order peer point) is rejected, matching the
     * reference implementation's behaviour against hostile senders. */
    acc = 0;
    for (i = 0; i < 32; i++)
        acc |= shared[i];
    if (acc == 0)
        return 0;

    /* key = SHA1("AES-KEY"||shared), iv = SHA1("AES-IV"||shared) */
    {
        const EVP_MD *sha1 = EVP_sha1();
        EVP_MD_CTX *md = EVP_MD_CTX_create();
        if (!md)
            return 0;
        if (EVP_DigestInit_ex(md, sha1, NULL) != 1 ||
            EVP_DigestUpdate(md, "AES-KEY", 7) != 1 ||
            EVP_DigestUpdate(md, shared, 32) != 1 ||
            EVP_DigestFinal_ex(md, sha1_out, NULL) != 1) {
            EVP_MD_CTX_destroy(md);
            return 0;
        }
        memcpy(key, sha1_out, 16);
        if (EVP_DigestInit_ex(md, sha1, NULL) != 1 ||
            EVP_DigestUpdate(md, "AES-IV", 6) != 1 ||
            EVP_DigestUpdate(md, shared, 32) != 1 ||
            EVP_DigestFinal_ex(md, sha1_out, NULL) != 1) {
            EVP_MD_CTX_destroy(md);
            return 0;
        }
        memcpy(iv, sha1_out, 16);
        EVP_MD_CTX_destroy(md);
    }

    /* digest = SHA256(our_pub || sender_pub) */
    {
        EVP_MD_CTX *md = EVP_MD_CTX_create();
        if (!md)
            return 0;
        if (EVP_DigestInit_ex(md, EVP_sha256(), NULL) != 1 ||
            EVP_DigestUpdate(md, ours, 32) != 1 ||
            EVP_DigestUpdate(md, body + 1, 32) != 1 ||
            EVP_DigestFinal_ex(md, digest, NULL) != 1) {
            EVP_MD_CTX_destroy(md);
            return 0;
        }
        EVP_MD_CTX_destroy(md);
    }

    if (!ecdsa_digest_raw(digest, sizeof(digest), sig))
        return 0;

    {
        aes_ctx_t *aes = aes_ctr_init(key, iv);
        if (!aes)
            return 0;
        aes_ctr_encrypt(aes, sig, enc, sizeof(sig));
        aes_ctr_destroy(aes);
    }

    n = 0;
    memcpy(resp + n, ours, 32);
    n += 32;
    resp[n++] = (unsigned char)(sap_cert_len >> 24);
    resp[n++] = (unsigned char)(sap_cert_len >> 16);
    resp[n++] = (unsigned char)(sap_cert_len >> 8);
    resp[n++] = (unsigned char)sap_cert_len;
    memcpy(resp + n, sap_cert, sap_cert_len);
    n += sap_cert_len;
    resp[n++] = 0;
    resp[n++] = 0;
    resp[n++] = 0;
    resp[n++] = 64;
    memcpy(resp + n, enc, 64);
    n += 64;
    return n;
}
