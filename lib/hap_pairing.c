/*
 * HAP pairing (Pair Setup + Pair Verify) for AirPlay 2. See hap_pairing.h.
 *
 * SRP-6a is the pyhomekit variant used by the AirPlay 2 receivers that
 * interoperate with iOS: k and u hash PAD(value), but K, M1 and M2 hash the
 * minimal big-endian form of their integer inputs.
 */
#include "hap_pairing.h"
#include "tlv8.h"
#include "crypto.h"

#include <stdio.h>
#include <errno.h>
#include <unistd.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <openssl/bn.h>
#include <openssl/pem.h>
#include <openssl/evp.h>
#include <openssl/x509.h>

/* HAP TLV types */
#define T_METHOD     0
#define T_IDENTIFIER 1
#define T_SALT       2
#define T_PUBLICKEY  3
#define T_PROOF      4
#define T_ENC        5
#define T_STATE      6
#define T_ERROR      7
#define T_RETRYDELAY 8
#define T_CERTIFICATE 9
#define T_SIGNATURE  10

#define HAP_ERR_AUTH 2
#define HAP_ERR_BACKOFF 3

static const char PS_ENC_SALT[] = "Pair-Setup-Encrypt-Salt";
static const char PS_ENC_INFO[] = "Pair-Setup-Encrypt-Info";
static const char PS_CTRL_SALT[] = "Pair-Setup-Controller-Sign-Salt";
static const char PS_CTRL_INFO[] = "Pair-Setup-Controller-Sign-Info";
static const char PS_ACC_SALT[] = "Pair-Setup-Accessory-Sign-Salt";
static const char PS_ACC_INFO[] = "Pair-Setup-Accessory-Sign-Info";
static const char PV_ENC_SALT[] = "Pair-Verify-Encrypt-Salt";
static const char PV_ENC_INFO[] = "Pair-Verify-Encrypt-Info";

/* 3072-bit MODP group used by HAP Pair Setup (g = 5) */
static const char *N3072_HEX =
    "FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74"
    "020BBEA63B139B22514A08798E3404DDEF9519B3CD3A431B302B0A6DF25F1437"
    "4FE1356D6D51C245E485B576625E7EC6F44C42E9A637ED6B0BFF5CB6F406B7ED"
    "EE386BFB5A899FA5AE9F24117C4B1FE649286651ECE45B3DC2007CB8A163BF05"
    "98DA48361C55D39A69163FA8FD24CF5F83655D23DCA3AD961C62F356208552BB"
    "9ED529077096966D670C354E4ABC9804F1746C08CA18217C32905E462E36CE3B"
    "E39E772C180E86039B2783A2EC07A28FB5C55DF06F4C52C9DE2BCBF695581718"
    "3995497CEA956AE515D2261898FA051015728E5A8AAAC42DAD33170D04507A33"
    "A85521ABDF1CBA64ECFB850458DBEF0A8AEA71575D060C7DB3970F85A6E1E4C7"
    "ABF5AE8CDB0933D71E8C94E04A25619DCEE3D2261AD2EE6BF12FFA06D98A0864"
    "D87602733EC86A64521F2B18177B200CBBE117577A615D6C770988C0BAD946E2"
    "08E24FA074E5AB3143DB5BFCE0FD108E4B82D120A93AD2CAFFFFFFFFFFFFFFFF";

#define NG_LEN 384

struct hap_pairing_s {
    pairing_t *acc;
    char acc_id[80];
    int acc_id_len;
    char store[256];
    int session_only, session_idlen;
    uint8_t session_id[128], session_key[32];

    int setup_phase;
    int verify_phase;

    BIGNUM *N, *g, *k, *s, *v, *b, *B, *A, *u, *S;
    uint8_t K[64];
    int K_len;

    x25519_key_t *vpriv;
    uint8_t vpub[32];
    uint8_t vshared[64];
    int vshared_len;
    uint8_t client_pub[32];
    int have_shared;
    int transient;
    int flags;
    int have_flags;
    int mfi_auth;
};

/* ---------- helpers ---------- */

static void
hash_parts(uint8_t out[64], const uint8_t *const *parts, const int *lens, int n)
{
    sha_ctx_t *c = sha_init();
    int i;
    for (i = 0; i < n; i++)
        if (lens[i] > 0)
            sha_update(c, parts[i], lens[i]);
    sha_final(c, out, NULL);
    sha_destroy(c);
}

static void
hash1(uint8_t out[64], const uint8_t *a, int al)
{
    const uint8_t *p[1] = { a };
    const int l[1] = { al };
    hash_parts(out, p, l, 1);
}

/* minimal big-endian encoding of a BIGNUM (no leading zeros) */
static int
bmin(const BIGNUM *x, uint8_t *out)
{
    int l = BN_num_bytes(x);
    if (l > 0)
        BN_bn2bin(x, out);
    return l;
}

/* left-pad a BIGNUM to 384 bytes */
static void
bpad(const BIGNUM *x, uint8_t out[NG_LEN])
{
    BN_bn2binpad(x, out, NG_LEN);
}

/* minimal big-endian encoding of a hash integer (strip leading zero bytes) */
static int
hmin(const uint8_t in[64], uint8_t *out)
{
    int i = 0, l;
    while (i < 64 && in[i] == 0)
        i++;
    l = 64 - i;
    memcpy(out, in + i, l);
    return l;
}

static int
tlv_state(const uint8_t *in, size_t inlen)
{
    uint8_t st = 0;
    int found = 0;
    if (tlv8_get(in, inlen, T_STATE, &st, 1, &found) < 0 || !found)
        return -1;
    return st;
}

static int
hap_error(uint8_t *out, size_t cap, size_t *outlen, int state)
{
    size_t off = tlv8_add_u8(out, cap, 0, T_STATE, (uint8_t) state);
    if (off != (size_t) -1)
        off = tlv8_add_u8(out, cap, off, T_ERROR, HAP_ERR_AUTH);
    *outlen = (off == (size_t) -1) ? 0 : off;
    return -1;
}

void
hap_pairing_backoff(int state, unsigned seconds, uint8_t *out, size_t cap, size_t *outlen)
{
    uint8_t delay[2] = { (uint8_t) seconds, (uint8_t) (seconds >> 8) };
    int off = tlv8_add_u8(out, cap, 0, T_STATE, (uint8_t) state);
    off = tlv8_add_u8(out, cap, off, T_ERROR, HAP_ERR_BACKOFF);
    off = tlv8_add(out, cap, off, T_RETRYDELAY, delay, delay[1] ? 2 : 1);
    *outlen = off < 0 ? 0 : (size_t) off;
}

/* ---------- controller pairing store ---------- */

static const char *
store_path(void)
{
    static char buf[256];
    const char *e = getenv("RPIPLAY_HAP_PAIRS");
    const char *kf;
    if (e && *e)
        return e;
    kf = getenv("RPIPLAY_KEYFILE");
    if (kf && *kf) {
        char *sl;
        snprintf(buf, sizeof(buf), "%s", kf);
        sl = strrchr(buf, '/');
        if (sl) {
            snprintf(sl + 1, sizeof(buf) - (sl + 1 - buf), "hap-pairs");
            return buf;
        }
    }
    return "/tmp/rpiplay-hap-pairs";
}

static void
hexenc(const uint8_t *b, int n, char *out)
{
    static const char hx[] = "0123456789abcdef";
    int i;
    for (i = 0; i < n; i++) {
        out[2 * i] = hx[b[i] >> 4];
        out[2 * i + 1] = hx[b[i] & 15];
    }
    out[2 * n] = 0;
}

static int
hexdec(const char *h, uint8_t *out, int cap)
{
    int n = 0;
    size_t length = strlen(h);
    if ((length & 1) || length > 2u * cap) return -1;
    while (h[0] && h[1] && n < cap) {
        if (!isxdigit((unsigned char)h[0]) || !isxdigit((unsigned char)h[1])) return -1;
        int hi = (h[0] >= '0' && h[0] <= '9') ? h[0] - '0' : (h[0] | 32) - 'a' + 10;
        int lo = (h[1] >= '0' && h[1] <= '9') ? h[1] - '0' : (h[1] | 32) - 'a' + 10;
        out[n++] = (uint8_t) ((hi << 4) | lo);
        h += 2;
    }
    return n;
}

/* Replace all older entries for this identifier in one rename. The
 * receiver dispatches requests serially on the HTTP thread. */
static int
store_update(hap_pairing_t *h, const uint8_t *id, int idlen, const uint8_t *ltpk)
{
    char idhex[257], line[512], tmp[300];
    if (h->session_only || !id || idlen <= 0 || idlen > 128) return -1;
    hexenc(id, idlen, idhex);
    FILE *in = fopen(h->store, "r");
    if (!in && (errno != ENOENT || !ltpk)) return -1;
    snprintf(tmp, sizeof(tmp), "%s.XXXXXX", h->store);
    int fd = mkstemp(tmp);
    FILE *out = fd < 0 ? NULL : fdopen(fd, "w");
    if (!out) {
        if (fd >= 0) { close(fd); unlink(tmp); }
        if (in) fclose(in);
        return -1;
    }
    int ok = 1, found = 0;
    if (in) {
        while (fgets(line, sizeof(line), in)) {
            char key[128], identifier[257];
            if (sscanf(line, "%127s %256s", key, identifier) == 2 && !strcmp(identifier, idhex)) {
                found = 1;
                continue;
            }
            if (fputs(line, out) == EOF) { ok = 0; break; }
        }
        if (ferror(in)) ok = 0;
        fclose(in);
    }
    if (ltpk) {
        char pkhex[65];
        hexenc(ltpk, 32, pkhex);
        if (fprintf(out, "%s %s\n", pkhex, idhex) < 0) ok = 0;
    } else if (!found) ok = 0;
    if (fclose(out) != 0) ok = 0;
    if (ok && rename(tmp, h->store) == 0) return 0;
    unlink(tmp);
    return -1;
}

static int
remember_controller(hap_pairing_t *h, const uint8_t *id, int idlen, const uint8_t *ltpk)
{
    if (!h->session_only) return store_update(h, id, idlen, ltpk);
    if (idlen <= 0 || idlen > 128) return -1;
    h->session_idlen = idlen;
    memcpy(h->session_id, id, idlen);
    memcpy(h->session_key, ltpk, 32);
    return 0;
}

static int
store_get(hap_pairing_t *h, const uint8_t *id, int idlen, uint8_t ltpk[32])
{
    char idhex[257], line[512];
    if (!id || idlen <= 0 || idlen > 128) return -1;
    if (h->session_only) {
        if (h->session_idlen != idlen || memcmp(id, h->session_id, idlen)) return -1;
        memcpy(ltpk, h->session_key, 32);
        return 0;
    }
    FILE *f;
    hexenc(id, idlen, idhex);
    f = fopen(h->store, "r");
    if (!f)
        return -1;
    while (fgets(line, sizeof(line), f)) {
        char p1[128], p2[257];
        if (sscanf(line, "%127s %256s", p1, p2) == 2 && strcmp(p2, idhex) == 0) {
            int n = hexdec(p1, ltpk, 32);
            fclose(f);
            return (n == 32) ? 0 : -1;
        }
    }
    fclose(f);
    return -1;
}

int
hap_pairing_add(hap_pairing_t *h, const uint8_t *id, int idlen, const uint8_t *ltpk)
{
    if (!h || !id || idlen <= 0 || idlen > 128 || !ltpk)
        return -1;
    return store_update(h, id, idlen, ltpk);
}

int
hap_pairing_remove(hap_pairing_t *h, const uint8_t *id, int idlen)
{
    if (!h || !id || idlen <= 0 || idlen > 128)
        return -1;
    return store_update(h, id, idlen, NULL);
}

int
hap_pairing_list(hap_pairing_t *h, uint8_t *out, size_t cap, size_t *outlen)
{
    char line[512];
    FILE *f;
    size_t off = 0;
    if (!h || h->session_only || !out || !outlen)
        return -1;
    f = fopen(h->store, "r");
    if (f) {
        while (fgets(line, sizeof(line), f)) {
            char p1[128], p2[257];
            uint8_t ltpk[32], id[128];
            int n, idl;
            if (sscanf(line, "%127s %256s", p1, p2) != 2)
                continue;
            n = hexdec(p1, ltpk, sizeof(ltpk));
            idl = hexdec(p2, id, sizeof(id));
            if (n != 32 || idl <= 0)
                continue;
            off = tlv8_add(out, cap, off, T_IDENTIFIER, id, idl);
            if (off == (size_t) -1)
                break;
            off = tlv8_add(out, cap, off, T_PUBLICKEY, ltpk, 32);
            if (off == (size_t) -1)
                break;
        }
        fclose(f);
    }
    if (off != (size_t) -1)
        off = tlv8_add_u8(out, cap, off, T_STATE, 2);
    if (off == (size_t) -1) {
        *outlen = 0;
        return -1;
    }
    *outlen = off;
    return 0;
}

/* ---------- SRP ---------- */

static void
srp_free(hap_pairing_t *h)
{
    BN_free(h->N); BN_free(h->g); BN_free(h->k); BN_free(h->s);
    BN_free(h->v); BN_free(h->b); BN_free(h->B); BN_free(h->A);
    BN_free(h->u); BN_free(h->S);
    h->N = h->g = h->k = h->s = h->v = h->b = h->B = h->A = h->u = h->S = NULL;
}

static int
srp_init(hap_pairing_t *h, const char *pin, int pinlen)
{
    BN_CTX *ctx = BN_CTX_new();
    BIGNUM *x, *kv, *gbp;
    uint8_t nb[NG_LEN], gb[NG_LEN], kh[64];
    uint8_t ibuf[64], inner[64], inner_mb[64];
    uint8_t s_mb[32], xh[64], bb[64];
    int il = 0, sl, innerl;

    if (!ctx)
        return -1;
    srp_free(h);
    h->N = BN_new(); BN_hex2bn(&h->N, N3072_HEX);
    h->g = BN_new(); BN_set_word(h->g, 5);

    /* k = H(PAD(N) | PAD(g)) */
    bpad(h->N, nb); bpad(h->g, gb);
    {
        const uint8_t *p[2] = { nb, gb }; const int l[2] = { NG_LEN, NG_LEN };
        hash_parts(kh, p, l, 2);
    }
    h->k = BN_bin2bn(kh, 64, NULL);

    /* s = 16 random bytes */
    /* The salt is sent and hashed as a number. With a leading zero it would
     * have 15 bytes, and a Mac then closes the connection. */
    get_random_bytes(s_mb, 16);
    if (!s_mb[0]) s_mb[0] = 1;
    h->s = BN_bin2bn(s_mb, 16, NULL);

    /* x = H( minbe(s) | H("Pair-Setup" ":" password) ) */
    memcpy(ibuf, "Pair-Setup", 10); il = 10;
    ibuf[il++] = ':';
    if (pinlen > 0) { memcpy(ibuf + il, pin, pinlen); il += pinlen; }
    hash1(inner, ibuf, il);
    innerl = hmin(inner, inner_mb);
    sl = bmin(h->s, s_mb);
    {
        const uint8_t *p[2] = { s_mb, inner_mb }; const int l[2] = { sl, innerl };
        hash_parts(xh, p, l, 2);
    }
    x = BN_bin2bn(xh, 64, NULL);
    h->v = BN_new(); BN_mod_exp(h->v, h->g, x, h->N, ctx);

    /* b random mod N; B = k*v + g^b mod N */
    get_random_bytes(bb, 64);
    h->b = BN_bin2bn(bb, 64, NULL); BN_mod(h->b, h->b, h->N, ctx);
    kv = BN_new(); gbp = BN_new();
    BN_mod_mul(kv, h->k, h->v, h->N, ctx);
    BN_mod_exp(gbp, h->g, h->b, h->N, ctx);
    h->B = BN_new(); BN_mod_add(h->B, kv, gbp, h->N, ctx);

    BN_free(x); BN_free(kv); BN_free(gbp);
    BN_CTX_free(ctx);
    return 0;
}

static int
srp_finish(hap_pairing_t *h, const uint8_t *A, int Al, const uint8_t *proof, int proofl,
           uint8_t out_proof[64], int *out_proofl)
{
    BN_CTX *ctx = BN_CTX_new();
    BIGNUM *vu, *t;
    uint8_t Ab[NG_LEN], Bb[NG_LEN], uh[64];
    uint8_t S_mb[NG_LEN], Kh[64];
    uint8_t N_mb[NG_LEN], g_mb[8], HN[64], Hg[64], xr[64], xr_mb[64];
    uint8_t un[64], un_mb[64], s_mb[32], A_mb[NG_LEN], B_mb[NG_LEN];
    uint8_t m1h[64], m1_mb[64], m2h[64];
    int Nl, gl, xrl, unl, sl, Al_mb, Bl_mb, Sl, m1l;

    if (!ctx) return -1;
    BN_free(h->A);
    h->A = BN_bin2bn(A, Al, NULL);
    /* 0 or a multiple of N gives a secret known without the code */
    if (!h->A || BN_is_zero(h->A) || BN_cmp(h->A, h->N) >= 0) {
        BN_CTX_free(ctx);
        return -1;
    }

    bpad(h->A, Ab); bpad(h->B, Bb);
    { const uint8_t *p[2] = { Ab, Bb }; const int l[2] = { NG_LEN, NG_LEN }; hash_parts(uh, p, l, 2); }
    h->u = BN_bin2bn(uh, 64, NULL);

    vu = BN_new(); t = BN_new();
    BN_mod_exp(vu, h->v, h->u, h->N, ctx);
    BN_mod_mul(t, h->A, vu, h->N, ctx);
    h->S = BN_new(); BN_mod_exp(h->S, t, h->b, h->N, ctx);

    Sl = bmin(h->S, S_mb);
    hash1(Kh, S_mb, Sl);
    /* A key, not a number: Apple's clients keep its leading zeros */
    memcpy(h->K, Kh, 64);
    h->K_len = 64;

    /* H(N) ^ H(g) */
    Nl = bmin(h->N, N_mb); hash1(HN, N_mb, Nl);
    gl = bmin(h->g, g_mb); hash1(Hg, g_mb, gl);
    { int i; for (i = 0; i < 64; i++) xr[i] = HN[i] ^ Hg[i]; }
    xrl = hmin(xr, xr_mb);
    hash1(un, (const uint8_t *) "Pair-Setup", 10);
    unl = hmin(un, un_mb);
    sl = bmin(h->s, s_mb);
    Al_mb = bmin(h->A, A_mb);
    Bl_mb = bmin(h->B, B_mb);

    /* M1 = H( H(N)^H(g), H(I), s, A, B, K ) */
    {
        const uint8_t *p[6] = { xr_mb, un_mb, s_mb, A_mb, B_mb, h->K };
        const int l[6] = { xrl, unl, sl, Al_mb, Bl_mb, h->K_len };
        hash_parts(m1h, p, l, 6);
    }
    /* HAP proofs are hash-length, left-zero-padded. Our previous code
     * trimmed leading zeros (a 63-byte M4), which the iPhone rejects after
     * an otherwise valid M3. Compare and return full 64-byte values. */
    if (proofl < 0 || proofl > 64) {
        BN_free(vu); BN_free(t); BN_CTX_free(ctx);
        return -1;
    }
    memset(m1_mb, 0, sizeof(m1_mb));
    memcpy(m1_mb + 64 - proofl, proof, proofl);
    m1l = 64;
    if (memcmp(m1_mb, m1h, 64) != 0) {
        BN_free(vu); BN_free(t); BN_CTX_free(ctx);
        return -1;
    }

    /* M2 = H( A, M1, K ) */
    {
        const uint8_t *p[3] = { A_mb, m1_mb, h->K };
        const int l[3] = { Al_mb, m1l, h->K_len };
        hash_parts(m2h, p, l, 3);
    }
    memcpy(out_proof, m2h, 64);
    *out_proofl = 64;

    BN_free(vu); BN_free(t); BN_CTX_free(ctx);
    return 0;
}

/* ---------- lifecycle ---------- */

hap_pairing_t *
hap_pairing_init(pairing_t *accessory, const char *accessory_id)
{
    hap_pairing_t *h = (hap_pairing_t *) calloc(1, sizeof(hap_pairing_t));
    if (!h)
        return NULL;
    h->acc = accessory;
    snprintf(h->acc_id, sizeof(h->acc_id), "%s", accessory_id);
    h->acc_id_len = (int) strlen(h->acc_id);
    if (snprintf(h->store, sizeof(h->store), "%s", store_path()) >= (int)sizeof(h->store)) {
        free(h);
        return NULL;
    }
    return h;
}

void
hap_pairing_session_only(hap_pairing_t *h)
{
    if (h) h->session_only = 1;
}

void
hap_pairing_destroy(hap_pairing_t *h)
{
    if (!h) return;
    srp_free(h);
    if (h->vpriv) x25519_key_destroy(h->vpriv);
    free(h);
}

int
hap_pairing_get_shared(hap_pairing_t *h, uint8_t *out, int cap)
{
    if (!h || !h->have_shared || h->vshared_len <= 0 || h->vshared_len > cap)
        return -1;
    memcpy(out, h->vshared, h->vshared_len);
    return h->vshared_len;
}

void
hap_control_keys(const uint8_t *shared, int len, uint8_t read_key[32], uint8_t write_key[32])
{
    static const char salt[] = "Control-Salt";
    static const char rd[] = "Control-Read-Encryption-Key";
    static const char wr[] = "Control-Write-Encryption-Key";
    hkdf_sha512(shared, len, (const uint8_t *) salt, (int) strlen(salt),
                (const uint8_t *) rd, (int) strlen(rd), read_key, 32);
    hkdf_sha512(shared, len, (const uint8_t *) salt, (int) strlen(salt),
                (const uint8_t *) wr, (int) strlen(wr), write_key, 32);
}

/* Event/reverse channel keys (used by the type-130 media stream). Derived
 * with the same HAP schedule as the control channel but Events-Salt. */
void
hap_event_keys(const uint8_t *shared, int len, uint8_t read_key[32], uint8_t write_key[32])
{
    static const char salt[] = "Events-Salt";
    static const char rd[] = "Events-Read-Encryption-Key";
    static const char wr[] = "Events-Write-Encryption-Key";
    hkdf_sha512(shared, len, (const uint8_t *) salt, (int) strlen(salt),
                (const uint8_t *) rd, (int) strlen(rd), read_key, 32);
    hkdf_sha512(shared, len, (const uint8_t *) salt, (int) strlen(salt),
                (const uint8_t *) wr, (int) strlen(wr), write_key, 32);
}


/* HomeKit Pair Setup with Auth (method 1) needs an EncryptedData TLV in M4
 * containing the MFi signature and certificate. Read a software test
 * key/certificate from the persistent dir (or RPIPLAY_MFI_KEY/CERT). */
/* Convert an ASN.1 DER ECDSA signature to the raw 64-byte R||S form that
 * HAP MFi auth 3.0 uses. */
static int
der_ecdsa_to_raw(const uint8_t *der, size_t len, uint8_t raw[64])
{
    size_t i = 0;
    int rlen, slen;
    const uint8_t *r, *s;
    if (len < 8 || der[i++] != 0x30) return -1;
    if (i >= len) return -1;
    if (der[i] & 0x80) i += 1 + (der[i] & 0x7f);
    else i += 1;
    if (i + 2 > len || der[i++] != 0x02) return -1;
    rlen = der[i++];
    if (i + (size_t) rlen + 2 > len) return -1;
    r = der + i; i += rlen;
    if (der[i++] != 0x02) return -1;
    slen = der[i++];
    if (i + (size_t) slen > len) return -1;
    s = der + i;
    while (rlen > 0 && *r == 0) { r++; rlen--; }
    while (slen > 0 && *s == 0) { s++; slen--; }
    if (rlen > 32 || slen > 32) return -1;
    memset(raw, 0, 64);
    memcpy(raw + 32 - rlen, r, (size_t) rlen);
    memcpy(raw + 64 - slen, s, (size_t) slen);
    return 0;
}

int
hap_pairing_mfi_m4_available(void)
{
    const char *keypath = getenv("RPIPLAY_MFI_KEY");
    const char *certpath = getenv("RPIPLAY_MFI_CERT");
    const char *oracle = getenv("RPIPLAY_MFI_ORACLE");
    FILE *f;
    EVP_PKEY *pkey;

    if (!keypath || !*keypath) keypath = "/media/developer/persist/mfi-key.pem";
    if (!certpath || !*certpath) certpath = "/media/developer/persist/mfi-cert.der";

    f = fopen(certpath, "rb");
    if (!f) return 0;
    int c = fgetc(f);
    fclose(f);
    if (c == EOF) return 0;

    if (oracle && *oracle) return 1;

    f = fopen(keypath, "rb");
    if (!f) return 0;
    pkey = PEM_read_PrivateKey(f, NULL, NULL, NULL);
    fclose(f);
    if (!pkey) return 0;
    EVP_PKEY_free(pkey);
    return 1;
}

static int
mfi_m4_encrypt(hap_pairing_t *h, uint8_t *out, size_t cap, size_t *outlen)
{
    static const char mfi_salt[] = "MFi-Pair-Setup-Salt";
    static const char mfi_info[] = "MFi-Pair-Setup-Info";
    static const char ps_salt[] = "Pair-Setup-Encrypt-Salt";
    static const char ps_info[] = "Pair-Setup-Encrypt-Info";
    const char *keypath = getenv("RPIPLAY_MFI_KEY");
    const char *certpath = getenv("RPIPLAY_MFI_CERT");
    const char *dig = getenv("RPIPLAY_MFI_DIGEST");
    const char *oracle = getenv("RPIPLAY_MFI_ORACLE");
    uint8_t cert[2048], sig[512], sigraw[64], chal[32], key[32], nonce[12], tag[16];
    uint8_t mfi[4096];
    const uint8_t *sigptr;
    size_t out_siglen;
    int is_ec;
    size_t certlen = 0, mfilen;
    int n, r;
    FILE *f;
    EVP_PKEY *pkey;
    EVP_MD_CTX *md;
    const EVP_MD *alg;
    unsigned int siglen = sizeof(sig);

    if (!keypath || !*keypath) keypath = "/media/developer/persist/mfi-key.pem";
    if (!certpath || !*certpath) certpath = "/media/developer/persist/mfi-cert.der";

    f = fopen(certpath, "rb");
    if (!f) return -1;
    certlen = fread(cert, 1, sizeof(cert), f);
    fclose(f);
    if (certlen == 0) return -1;

    if (hkdf_sha512(h->K, h->K_len, (const uint8_t *) mfi_salt, (int) strlen(mfi_salt),
                    (const uint8_t *) mfi_info, (int) strlen(mfi_info), chal, 32) != 0)
        return -1;

    if (oracle && *oracle) {
        /* External MFi signer (an "oracle"/proxy that holds the key, used to
         * test the MFi channel without a local private key):
         *   "<oracle> <64-hex digest>" prints the 64-byte raw r||s signature as
         *   128 hex chars, optionally surrounded by log lines.
         * The digest handed over is SHA-256(challenge) -- the same digest the
         * local EVP_sha256 path signs and CoreUtils' DigestRFC4754 check expects.
         * Example:
         *   RPIPLAY_MFI_ORACLE="ssh <signer-host> <signer-command> sign"
         *   RPIPLAY_MFI_CERT=<path-to-cert.der>   (a Software Authentication cert)
         * An external signer paired with a Software Authentication cert is one
         * way past AirPlaySender's MFAACertificateManager check, which a DiPlay
         * (Auth3) cert fails; see METHOD1-MFI-NOTES.md. */
        uint8_t digest[32];
        unsigned int dl = 0;
        char cmd[1024], hex[65], buf[4096];
        size_t i, got, a;
        int i0 = -1, j;
        if (EVP_Digest(chal, 32, digest, &dl, EVP_sha256(), NULL) != 1 || dl != 32)
            return -1;
        for (i = 0; i < 32; i++) sprintf(hex + 2 * i, "%02x", digest[i]);
        hex[64] = '\0';
        snprintf(cmd, sizeof(cmd), "%s %s", oracle, hex);
        f = popen(cmd, "r");
        if (!f) return -1;
        got = fread(buf, 1, sizeof(buf) - 1, f);
        pclose(f);
        buf[got] = '\0';
        for (a = 0; a + 128 <= got; a++) {
            int ok = 1;
            for (j = 0; j < 128; j++) {
                char c = buf[a + j];
                if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
                    ok = 0;
                    break;
                }
            }
            if (ok) { i0 = (int)a; break; }
        }
        if (i0 < 0) return -1;
        for (i = 0; i < 64; i++) {
            unsigned int v = 0;
            sscanf(buf + i0 + 2 * i, "%2x", &v);
            sigraw[i] = (uint8_t)v;
        }
        sigptr = sigraw;
        out_siglen = 64;
    } else {
        f = fopen(keypath, "rb");
        if (!f) return -1;
        pkey = PEM_read_PrivateKey(f, NULL, NULL, NULL);
        fclose(f);
        if (!pkey) return -1;

#if OPENSSL_VERSION_NUMBER >= 0x10100000L
        is_ec = (EVP_PKEY_base_id(pkey) == EVP_PKEY_EC);
#else
        is_ec = (EVP_PKEY_type(pkey->type) == EVP_PKEY_EC);
#endif
        /* MFi 3.0 is ECDSA P-256 over SHA-256(challenge) with a 64-byte raw
         * signature; MFi 2.0 is RSA over SHA-1. */
        alg = is_ec ? EVP_sha256() : ((dig && !strcmp(dig, "sha1")) ? EVP_sha1() : EVP_sha256());
        md = EVP_MD_CTX_create();
        if (!md) { EVP_PKEY_free(pkey); return -1; }
        if (EVP_SignInit(md, alg) != 1 || EVP_SignUpdate(md, chal, 32) != 1 ||
            EVP_SignFinal(md, sig, &siglen, pkey) != 1) {
            EVP_MD_CTX_destroy(md);
            EVP_PKEY_free(pkey);
            return -1;
        }
        EVP_MD_CTX_destroy(md);
        EVP_PKEY_free(pkey);

        if (is_ec) {
            if (der_ecdsa_to_raw(sig, siglen, sigraw) != 0)
                return -1;
            sigptr = sigraw;
            out_siglen = 64;
        } else {
            sigptr = sig;
            out_siglen = siglen;
        }
    }

    r = tlv8_add(mfi, sizeof(mfi), 0, T_SIGNATURE, sigptr, out_siglen);
    if (r < 0) return -1;
    mfilen = (size_t) r;
    r = tlv8_add(mfi, sizeof(mfi), mfilen, T_CERTIFICATE, cert, certlen);
    if (r < 0) return -1;
    mfilen = (size_t) r;

    if (hkdf_sha512(h->K, h->K_len, (const uint8_t *) ps_salt, (int) strlen(ps_salt),
                    (const uint8_t *) ps_info, (int) strlen(ps_info), key, 32) != 0)
        return -1;
    memset(nonce, 0, 12);
    memcpy(nonce + 4, "PS-Msg04", 8);
    n = chacha20_poly1305_encrypt(key, nonce, mfi, (int) mfilen, out, tag);
    if (n < 0 || (size_t) n + 16 > cap)
        return -1;
    memcpy(out + n, tag, 16);
    *outlen = (size_t) n + 16;
    return 0;
}

/* ---------- Pair Setup ---------- */

int
hap_pairing_setup(hap_pairing_t *h, const char *pin, int pinlen, int require_pin,
                  int force_transient,
                  const uint8_t *in, size_t inlen,
                  uint8_t *out, size_t outcap, size_t *outlen)
{
    int st = tlv_state(in, inlen);
    size_t off = 0;

    *outlen = 0;
    if (st < 0)
        return hap_error(out, outcap, outlen, 6);

    if (st == 1) {
        h->setup_phase = h->have_shared = h->transient = h->have_flags = h->mfi_auth = 0;
        h->session_idlen = 0;
        /* require_pin 2, a password: one-session pairing is allowed, as the
         * proof is made with the password and not the public 3939 */
        int stored_only = require_pin == 1;
        if (require_pin && ((force_transient && stored_only) || !pin || pinlen <= 0))
            return hap_error(out, outcap, outlen, 2);
        uint8_t salt[32], Bbuf[NG_LEN];
        int sl, Bl;
        {
            uint8_t method = 0; int mf = 0;
            if (tlv8_get(in, inlen, T_METHOD, &method, 1, &mf) > 0)
                h->mfi_auth = (method == 1);
        }
        if (force_transient && !stored_only)
            h->transient = 1;
        {
            uint8_t encoded_flags[4] = {0};
            int ff = 0;
            if (tlv8_get(in, inlen, 19 /* FLAGS */, encoded_flags, sizeof encoded_flags, &ff) > 0) {
                uint8_t flags = encoded_flags[0];
                h->flags = flags;
                h->have_flags = 1;
                if (flags & 0x10) {
                    h->transient = 1;
                    if (stored_only) {
                        /* A PIN-mode receiver must not accept transient
                         * pairing: it stores no key, so the device can never
                         * be remembered. Refuse and let the sender redo the
                         * normal (code) pair-setup. */
                        h->transient = 0;
                        return hap_error(out, outcap, outlen, 6);
                    }
                }
            }
        }
        {
            /* HAP transient pair-setup uses the fixed PIN 3939 as the SRP
             * secret when the receiver has no password. Using an empty
             * secret makes the controller's M3 proof fail. */
            const char *srp_pin = pin;
            int srp_pinlen = pinlen;
            if (h->transient && srp_pinlen == 0) {
                srp_pin = "3939";
                srp_pinlen = 4;
            }
            if (srp_init(h, srp_pin, srp_pinlen) != 0)
                return hap_error(out, outcap, outlen, 2);
        }
        sl = bmin(h->s, salt);
        Bl = bmin(h->B, Bbuf);
        off = tlv8_add_u8(out, outcap, 0, T_STATE, 2);
        off = tlv8_add(out, outcap, off, T_SALT, salt, sl);
        off = tlv8_add(out, outcap, off, T_PUBLICKEY, Bbuf, Bl);
        if (h->have_flags)
            off = tlv8_add_u8(out, outcap, off, 19 /* FLAGS */, (uint8_t) h->flags);
        h->setup_phase = 1;
    } else if (st == 3) {
        if (h->setup_phase != 1) return hap_error(out, outcap, outlen, 4);
        h->setup_phase = 0;
        uint8_t A[512], proof[128], mp[64];
        uint8_t mfi_enc[4096]; size_t mfi_enc_len = 0;
        int fl, Al, pl, mpl;
        Al = tlv8_get(in, inlen, T_PUBLICKEY, A, sizeof(A), &fl);
        pl = tlv8_get(in, inlen, T_PROOF, proof, sizeof(proof), &fl);
        if (Al <= 0 || pl <= 0)
            return hap_error(out, outcap, outlen, 4);
        if (srp_finish(h, A, Al, proof, pl, mp, &mpl) != 0)
            return hap_error(out, outcap, outlen, 4);
        if (h->transient) {
            memcpy(h->vshared, h->K, h->K_len);
            h->vshared_len = h->K_len;
            h->have_shared = 1;
        }
        if (h->mfi_auth) {
            if (mfi_m4_encrypt(h, mfi_enc, sizeof(mfi_enc), &mfi_enc_len) != 0)
                return hap_error(out, outcap, outlen, 6);
        }
        off = tlv8_add_u8(out, outcap, 0, T_STATE, 4);
        off = tlv8_add(out, outcap, off, T_PROOF, mp, mpl);
        if (h->mfi_auth)
            off = tlv8_add(out, outcap, off, T_ENC, mfi_enc, mfi_enc_len);
        h->setup_phase = 2;
    } else if (st == 5) {
        if (h->setup_phase != 2 || h->transient) return hap_error(out, outcap, outlen, 6);
        h->setup_phase = 0;
        uint8_t enc[1200], sub[1024], key[32];
        uint8_t cid[128], ltpk[32], sig[64];
        uint8_t dx[32], info[32 + 128 + 32];
        uint8_t ax[32], ainfo[32 + 80 + 32], acc_pk[32], asig[64];
        uint8_t sub2[512], enc2[600], tag[16], nonce[12], outdata[600];
        int fl, el, n, cidl, ltpkl, sigl, infol, ainfol;
        size_t sl2 = 0;
        int e2;

        el = tlv8_get(in, inlen, T_ENC, enc, sizeof(enc), &fl);
        if (el < 16)
            return hap_error(out, outcap, outlen, 6);

        hkdf_sha512(h->K, h->K_len,
                    (const uint8_t *) PS_ENC_SALT, (int) sizeof(PS_ENC_SALT) - 1,
                    (const uint8_t *) PS_ENC_INFO, (int) sizeof(PS_ENC_INFO) - 1, key, 32);
        memset(nonce, 0, 12); memcpy(nonce + 4, "PS-Msg05", 8);
        n = chacha20_poly1305_decrypt(key, nonce, enc, el - 16, enc + el - 16, sub);
        if (n <= 0)
            return hap_error(out, outcap, outlen, 6);

        cidl = tlv8_get(sub, n, T_IDENTIFIER, cid, sizeof(cid), &fl);
        ltpkl = tlv8_get(sub, n, T_PUBLICKEY, ltpk, 32, &fl);
        sigl = tlv8_get(sub, n, T_SIGNATURE, sig, 64, &fl);
        if (cidl <= 0 || ltpkl != 32 || sigl != 64)
            return hap_error(out, outcap, outlen, 6);

        hkdf_sha512(h->K, h->K_len,
                    (const uint8_t *) PS_CTRL_SALT, (int) sizeof(PS_CTRL_SALT) - 1,
                    (const uint8_t *) PS_CTRL_INFO, (int) sizeof(PS_CTRL_INFO) - 1, dx, 32);
        memcpy(info, dx, 32); memcpy(info + 32, cid, cidl); memcpy(info + 32 + cidl, ltpk, 32);
        infol = 32 + cidl + 32;
        {
            ed25519_key_t *k = ed25519_key_from_raw(ltpk);
            int ok = ed25519_verify(sig, 64, info, infol, k);
            ed25519_key_destroy(k);
            if (ok != 1)
                return hap_error(out, outcap, outlen, 6);
        }

        hkdf_sha512(h->K, h->K_len,
                    (const uint8_t *) PS_ACC_SALT, (int) sizeof(PS_ACC_SALT) - 1,
                    (const uint8_t *) PS_ACC_INFO, (int) sizeof(PS_ACC_INFO) - 1, ax, 32);
        pairing_get_public_key(h->acc, acc_pk);
        memcpy(ainfo, ax, 32); memcpy(ainfo + 32, h->acc_id, h->acc_id_len);
        memcpy(ainfo + 32 + h->acc_id_len, acc_pk, 32);
        ainfol = 32 + h->acc_id_len + 32;
        pairing_sign(h->acc, asig, ainfo, ainfol);

        sl2 = tlv8_add(sub2, sizeof(sub2), sl2, T_IDENTIFIER, (const uint8_t *) h->acc_id, h->acc_id_len);
        sl2 = tlv8_add(sub2, sizeof(sub2), sl2, T_PUBLICKEY, acc_pk, 32);
        sl2 = tlv8_add(sub2, sizeof(sub2), sl2, T_SIGNATURE, asig, 64);

        memset(nonce, 0, 12); memcpy(nonce + 4, "PS-Msg06", 8);
        e2 = chacha20_poly1305_encrypt(key, nonce, sub2, (int) sl2, enc2, tag);
        if (e2 < 0)
            return hap_error(out, outcap, outlen, 6);
        memcpy(outdata, enc2, e2); memcpy(outdata + e2, tag, 16);
        off = tlv8_add_u8(out, outcap, 0, T_STATE, 6);
        off = tlv8_add(out, outcap, off, T_ENC, outdata, e2 + 16);
        if (off == (size_t)-1 || remember_controller(h, cid, cidl, ltpk) != 0)
            return hap_error(out, outcap, outlen, 6);
        h->setup_phase = 3;
    } else {
        return hap_error(out, outcap, outlen, 6);
    }

    *outlen = (off == (size_t) -1) ? 0 : off;
    return 0;
}

/* ---------- Pair Verify ---------- */

int
hap_pairing_verify(hap_pairing_t *h, const uint8_t *in, size_t inlen,
                   uint8_t *out, size_t outcap, size_t *outlen)
{
    int st = tlv_state(in, inlen);
    size_t off = 0;

    *outlen = 0;
    if (st < 0)
        return hap_error(out, outcap, outlen, 4);

    if (st == 1) {
        h->verify_phase = h->have_shared = 0;
        uint8_t cp[32], apub[32], ainfo[32 + 80 + 32], sig[64];
        uint8_t sub[160], enc[200], tag[16], key[32], nonce[12], outdata[200];
        x25519_key_t *theirs;
        int fl, cpl, sl = 0, e;

        cpl = tlv8_get(in, inlen, T_PUBLICKEY, cp, 32, &fl);
        if (cpl != 32)
            return hap_error(out, outcap, outlen, 4);
        memcpy(h->client_pub, cp, 32);

        if (h->vpriv) { x25519_key_destroy(h->vpriv); h->vpriv = NULL; }
        h->vpriv = x25519_key_generate();
        theirs = x25519_key_from_raw(cp);
        x25519_derive_secret(h->vshared, h->vpriv, theirs);
        x25519_key_destroy(theirs);
        h->vshared_len = 32;
        x25519_key_get_raw(apub, h->vpriv);

        memcpy(ainfo, apub, 32);
        memcpy(ainfo + 32, h->acc_id, h->acc_id_len);
        memcpy(ainfo + 32 + h->acc_id_len, cp, 32);
        pairing_sign(h->acc, sig, ainfo, 32 + h->acc_id_len + 32);

        sl = tlv8_add(sub, sizeof(sub), sl, T_IDENTIFIER, (const uint8_t *) h->acc_id, h->acc_id_len);
        sl = tlv8_add(sub, sizeof(sub), sl, T_SIGNATURE, sig, 64);

        hkdf_sha512(h->vshared, 32,
                    (const uint8_t *) PV_ENC_SALT, (int) sizeof(PV_ENC_SALT) - 1,
                    (const uint8_t *) PV_ENC_INFO, (int) sizeof(PV_ENC_INFO) - 1, key, 32);
        memset(nonce, 0, 12); memcpy(nonce + 4, "PV-Msg02", 8);
        e = chacha20_poly1305_encrypt(key, nonce, sub, sl, enc, tag);
        if (e < 0)
            return hap_error(out, outcap, outlen, 4);
        memcpy(outdata, enc, e); memcpy(outdata + e, tag, 16);

        off = tlv8_add_u8(out, outcap, 0, T_STATE, 2);
        off = tlv8_add(out, outcap, off, T_PUBLICKEY, apub, 32);
        off = tlv8_add(out, outcap, off, T_ENC, outdata, e + 16);
        h->verify_phase = 1;
    } else if (st == 3) {
        if (h->verify_phase != 1) return hap_error(out, outcap, outlen, 4);
        h->verify_phase = 0;
        uint8_t enc[600], sub[512], key[32], nonce[12];
        uint8_t cid[128], csig[64], ltpk[32], apub[32];
        uint8_t info[32 + 128 + 32];
        int fl, el, n, cidl, csl, infol, ok;

        el = tlv8_get(in, inlen, T_ENC, enc, sizeof(enc), &fl);
        if (el < 16)
            return hap_error(out, outcap, outlen, 4);
        hkdf_sha512(h->vshared, 32,
                    (const uint8_t *) PV_ENC_SALT, (int) sizeof(PV_ENC_SALT) - 1,
                    (const uint8_t *) PV_ENC_INFO, (int) sizeof(PV_ENC_INFO) - 1, key, 32);
        memset(nonce, 0, 12); memcpy(nonce + 4, "PV-Msg03", 8);
        n = chacha20_poly1305_decrypt(key, nonce, enc, el - 16, enc + el - 16, sub);
        if (n <= 0)
            return hap_error(out, outcap, outlen, 4);

        cidl = tlv8_get(sub, n, T_IDENTIFIER, cid, sizeof(cid), &fl);
        csl = tlv8_get(sub, n, T_SIGNATURE, csig, 64, &fl);
        if (cidl <= 0 || csl != 64 || store_get(h, cid, cidl, ltpk) != 0)
            return hap_error(out, outcap, outlen, 4);

        x25519_key_get_raw(apub, h->vpriv);
        memcpy(info, h->client_pub, 32);
        memcpy(info + 32, cid, cidl);
        memcpy(info + 32 + cidl, apub, 32);
        infol = 32 + cidl + 32;
        {
            ed25519_key_t *k = ed25519_key_from_raw(ltpk);
            ok = ed25519_verify(csig, 64, info, infol, k);
            ed25519_key_destroy(k);
        }
        if (ok != 1)
            return hap_error(out, outcap, outlen, 4);

        h->have_shared = 1;
        off = tlv8_add_u8(out, outcap, 0, T_STATE, 4);
        h->verify_phase = 2;
    } else {
        return hap_error(out, outcap, outlen, 4);
    }

    *outlen = (off == (size_t) -1) ? 0 : off;
    return 0;
}

int
hap_pairing_is_transient(hap_pairing_t *h)
{
    return h ? h->transient : 0;
}
