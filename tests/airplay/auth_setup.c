/* Exercise POST /auth-setup (MFi-SAP) through the real RTSP dispatcher,
 * in memory, and cryptographically replay the sender's checks: derive the
 * same AES-CTR keys from our own X25519 half, decrypt the signature and
 * verify it against the identity's certificate public key.
 *
 * RPIPLAY_MFI_SAP_DIR must point at identity.pk8 + certificate.p7b; the
 * python driver skips this test when the credential is not present. */
#include "raop.c"
#include "mfi_sap.h"

#include <openssl/ec.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>

static void flush_video(void *cls) { (void)cls; }

/* POST the body, expect a status, return a malloc'd copy of the reply body. */
static char *post_authsetup(raop_conn_t *conn, const void *body, int size, int status,
                            int *reply_size) {
    char header[256], expected[100], *out = NULL;
    int n = snprintf(header, sizeof(header), "POST /auth-setup\r\nCSeq: 7\r\nContent-Length: %d\r\n\r\n",
                     size);
    assert(n > 0 && n < (int)sizeof(header));
    http_request_t *request = http_request_init();
    assert(http_request_consume(request, header, n) == n);
    const char *p = body;
    for (int i = 0; i < size; i++)
        assert(http_request_consume(request, p + i, 1) == 1);
    assert(http_request_is_complete(request));
    http_response_t *response = NULL;
    conn_request(conn, request, &response);
    assert(response);
    const char *wire = http_response_get_data(response, &n);
    assert(n > 0);
    char *copy = malloc(n + 1);
    memcpy(copy, wire, n);
    copy[n] = 0;
    snprintf(expected, sizeof(expected), "RTSP/1.0 %d ", status);
    assert(!strncmp(copy, expected, strlen(expected)));
    assert(strstr(copy, "\r\nCSeq: 7\r\n"));
    char *end = strstr(copy, "\r\n\r\n");
    assert(end);
    *reply_size = n - (int)(end + 4 - copy);
    if (status == 200) {
        assert(strstr(copy, "Content-Type: application/octet-stream\r\n"));
        assert(*reply_size > 40);
    } else {
        assert(*reply_size == 0);
    }
    out = malloc(*reply_size + 1);
    memcpy(out, end + 4, *reply_size);
    out[*reply_size] = 0;
    free(copy);
    http_request_destroy(request);
    http_response_destroy(response);
    return out;
}

static unsigned long be32(const unsigned char *p) {
    return (unsigned long)p[0] << 24 | (unsigned long)p[1] << 16 |
           (unsigned long)p[2] << 8 | p[3];
}

/* ECDH helper mirroring crypto.c (OpenSSL clamps the private key itself). */
static void derive_shared(unsigned char shared[32], const unsigned char priv[32],
                          const unsigned char pub[32]) {
    EVP_PKEY *pk = EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, NULL, priv, 32);
    EVP_PKEY *ru = EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, NULL, pub, 32);
    EVP_PKEY_CTX *c = pk && ru ? EVP_PKEY_CTX_new(pk, NULL) : NULL;
    size_t l = 32;
    assert(c && EVP_PKEY_derive_init(c) > 0 && EVP_PKEY_derive_set_peer(c, ru) > 0 &&
           EVP_PKEY_derive(c, shared, &l) > 0 && l == 32);
    EVP_PKEY_CTX_free(c);
    EVP_PKEY_free(pk);
    EVP_PKEY_free(ru);
}

/* Full sender-side verification of one 200 response. sender_priv/pub are a
 * genuine X25519 pair; pub is what the request carried. */
static void verify_exchange(const unsigned char sender_priv[32], const unsigned char sender_pub[32],
                            const char *reply, int reply_size,
                            const unsigned char *key_der, size_t key_der_len) {
    const unsigned char *r = (const unsigned char *)reply;
    unsigned char shared[32];
    derive_shared(shared, sender_priv, r); /* r: receiver public key */

    unsigned char key[16], iv[16], md[20];
    EVP_MD_CTX *ctx = EVP_MD_CTX_create();
    assert(EVP_DigestInit_ex(ctx, EVP_sha1(), NULL) == 1 &&
           EVP_DigestUpdate(ctx, "AES-KEY", 7) == 1 &&
           EVP_DigestUpdate(ctx, shared, 32) == 1 &&
           EVP_DigestFinal_ex(ctx, md, NULL) == 1);
    memcpy(key, md, 16);
    assert(EVP_DigestInit_ex(ctx, EVP_sha1(), NULL) == 1 &&
           EVP_DigestUpdate(ctx, "AES-IV", 6) == 1 &&
           EVP_DigestUpdate(ctx, shared, 32) == 1 &&
           EVP_DigestFinal_ex(ctx, md, NULL) == 1);
    memcpy(iv, md, 16);
    EVP_MD_CTX_destroy(ctx);

    size_t off = 32;
    unsigned long clen = be32(r + off);
    off += 4;
    assert(off + clen + 4 + 64 == (size_t)reply_size);
    const unsigned char *cert = r + off;
    off += clen;
    assert(cert[0] == 0x30 && cert[1] == 0x82); /* PKCS#7 DER sequence */
    unsigned long slen = be32(r + off);
    off += 4;
    assert(slen == 64);

    unsigned char sig[64];
    aes_ctx_t *aes = aes_ctr_init(key, iv);
    assert(aes);
    aes_ctr_encrypt(aes, r + off, sig, 64);
    aes_ctr_destroy(aes);

    /* digest = SHA256(receiver_pub || sender_pub) */
    unsigned char digest[32];
    ctx = EVP_MD_CTX_create();
    assert(EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) == 1 &&
           EVP_DigestUpdate(ctx, r, 32) == 1 &&
           EVP_DigestUpdate(ctx, sender_pub, 32) == 1 &&
           EVP_DigestFinal_ex(ctx, digest, NULL) == 1);
    EVP_MD_CTX_destroy(ctx);

    /* raw r||s -> DER, then verify with the identity public key */
    ECDSA_SIG *es = ECDSA_SIG_new();
    BIGNUM *br = BN_bin2bn(sig, 32, NULL), *bs = BN_bin2bn(sig + 32, 32, NULL);
    assert(ECDSA_SIG_set0(es, br, bs) == 1);
    int derlen = i2d_ECDSA_SIG(es, NULL);
    assert(derlen > 0);
    unsigned char *der = malloc(derlen), *dp = der;
    assert(i2d_ECDSA_SIG(es, &dp) == derlen);
    ECDSA_SIG_free(es);

    const unsigned char *kp = key_der;
    EVP_PKEY *pkey = d2i_AutoPrivateKey(NULL, &kp, (long)key_der_len);
    assert(pkey);
    EVP_PKEY_CTX *pctx = EVP_PKEY_CTX_new(pkey, NULL);
    assert(pctx && EVP_PKEY_verify_init(pctx) > 0 &&
           EVP_PKEY_CTX_set_signature_md(pctx, EVP_sha256()) > 0 &&
           EVP_PKEY_verify(pctx, der, derlen, digest, sizeof(digest)) == 1);
    EVP_PKEY_CTX_free(pctx);
    EVP_PKEY_free(pkey);
    free(der);
}

int main(void) {
    int generated;
    unsigned char local[] = {127, 0, 0, 1};
    raop_t server = {0};
    server.logger = logger_init();
    logger_set_level(server.logger, LOGGER_INFO);
    server.pairing = pairing_init_generate("", "", &generated);
    server.callbacks.video_flush = flush_video;
    assert(server.pairing);
    raop_conn_t *a = conn_init(&server, local, 4, local, 4);
    assert(a);

    const char *dir = getenv("RPIPLAY_MFI_SAP_DIR");
    assert(dir && *dir);
    char path[512], p8[512];
    snprintf(path, sizeof(path), "%s/certificate.p7b", dir);
    snprintf(p8, sizeof(p8), "%s/identity.pk8", dir);

    /* Without an identity: MFi feature bit (26, advertised for /auth-setup)
     * clear, request refused 503. */
    mfi_sap_load_dir(NULL);
    assert(!mfi_sap_enabled());
    assert(!(raop_get_features(&server) & (1ULL << 26)));
    int reply_size;
    unsigned char body[34] = {1};
    for (int i = 1; i < 33; i++)
        body[i] = (unsigned char)(i * 7 + 1);
    free(post_authsetup(a, body, 33, 503, &reply_size));

    /* With the SAP identity but no M4 signer: bit 26 stays clear (so macOS
     * does not pick method=1 and fall back to a PIN dialog), while the
     * /auth-setup responder still answers. */
    assert(mfi_sap_load_dir(dir) == 0);
    assert(mfi_sap_enabled());
    server.mode = RAOP_MODE_AP2;
    assert(!(raop_get_features(&server) & (1ULL << 26)));

    /* With a readable cert + oracle configured: bit 26 advertised. */
    assert(setenv("RPIPLAY_MFI_CERT", path, 1) == 0);
    assert(setenv("RPIPLAY_MFI_ORACLE", "/bin/false", 1) == 0);
    assert(raop_get_features(&server) & (1ULL << 26));

    /* Read the key so we can verify the signature as the sender would. */
    size_t key_der_len = 0;
    FILE *f = fopen(p8, "rb");
    assert(f);
    unsigned char key_der[512];
    key_der_len = fread(key_der, 1, sizeof(key_der), f);
    fclose(f);
    assert(key_der_len > 0);

    /* Genuine sender X25519 key pair: the request carries the public half,
     * verification re-derives the secret from the private half. */
    EVP_PKEY *sender = NULL;
    {
        EVP_PKEY_CTX *kc = EVP_PKEY_CTX_new_id(EVP_PKEY_X25519, NULL);
        assert(kc && EVP_PKEY_keygen_init(kc) > 0 && EVP_PKEY_keygen(kc, &sender) > 0);
        EVP_PKEY_CTX_free(kc);
    }
    unsigned char sender_priv[32], sender_pub[32];
    size_t l32 = 32;
    assert(EVP_PKEY_get_raw_private_key(sender, sender_priv, &l32) == 1 && l32 == 32);
    l32 = 32;
    assert(EVP_PKEY_get_raw_public_key(sender, sender_pub, &l32) == 1 && l32 == 32);
    EVP_PKEY_free(sender);
    body[0] = 1;
    memcpy(body + 1, sender_pub, 32);

    /* Malformed frames are refused with 400. */
    free(post_authsetup(a, NULL, 0, 400, &reply_size));
    free(post_authsetup(a, body, 32, 400, &reply_size));
    free(post_authsetup(a, body, 34, 400, &reply_size));
    unsigned char bad_version[33];
    memcpy(bad_version, body, 33);
    bad_version[0] = 2;
    free(post_authsetup(a, bad_version, 33, 400, &reply_size));
    unsigned char zero_key[33] = {1}; /* low-order point: zero shared secret */
    free(post_authsetup(a, zero_key, 33, 400, &reply_size));

    /* Valid exchange, twice: fresh receiver keys must both verify. */
    unsigned char first_pub[32] = {0};
    for (int round = 0; round < 2; round++) {
        char *reply = post_authsetup(a, body, 33, 200, &reply_size);
        verify_exchange(sender_priv, sender_pub, reply, reply_size, key_der, key_der_len);
        if (round == 0) {
            /* The certificate must be the container byte-for-byte. */
            FILE *cf = fopen(path, "rb");
            assert(cf);
            unsigned char cert_file[2048];
            size_t clen = fread(cert_file, 1, sizeof(cert_file), cf);
            fclose(cf);
            unsigned long clen_w = be32((const unsigned char *)reply + 32);
            assert(clen_w == clen);
            assert(!memcmp(reply + 36, cert_file, clen));
            memcpy(first_pub, reply, 32);
        } else {
            /* The receiver must use a fresh X25519 key per request. */
            assert(memcmp(first_pub, reply, 32));
        }
        free(reply);
    }

    conn_destroy(a);
    pairing_destroy(server.pairing);
    logger_destroy(server.logger);
    return 0;
}
