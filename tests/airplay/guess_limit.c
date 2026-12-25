/* "policy": the back-off rules on their own, with a made-up clock.
 * Otherwise a receiver in the given access mode; "+N" on stdin moves its
 * monotonic clock on by N seconds, end of input stops it. */
#include <time.h>
#include <assert.h>
static _Atomic long skew;
static int test_clock(clockid_t id, struct timespec *t) {
    int r = clock_gettime(id, t);
    t->tv_sec += skew;
    return r;
}
#define clock_gettime test_clock
#include "raop.c"

static const unsigned char owner[4] = {10, 0, 0, 1};

static void policy(void) {
    static const unsigned steps[] = {0, 0, 5, 10, 20, 40, 80, 160, 300, 300, 300};
    guess_limit_t g = {0};
    uint64_t now = 1000;
    for (unsigned i = 0; i < sizeof steps / sizeof *steps; i++) {
        assert(guess_delay(i + 1, GUESS_FREE) == steps[i]);
        assert(guess_delay(i + 1 + GUESS_FREE_ALL - GUESS_FREE, GUESS_FREE_ALL) == steps[i]);
    }
    assert(guess_delay(0, GUESS_FREE) == 0 && guess_delay(~0u, GUESS_FREE) == GUESS_CAP_S);

    /* growth to the cap; a refused try neither counts nor extends the wait */
    for (unsigned i = 0; i < sizeof steps / sizeof *steps; i++) {
        assert(!guess_begin(&g, owner, 4, now));
        if (!steps[i]) continue;
        assert(guess_begin(&g, owner, 4, now) == steps[i]);
        assert(guess_begin(&g, owner, 4, now + steps[i] - 1) == 1);
        now += steps[i];
    }
    /* a right code clears everything for that address */
    guess_right(&g, owner, 4);
    for (int i = 0; i < 3; i++) assert(!guess_begin(&g, owner, 4, now));
    assert(guess_begin(&g, owner, 4, now) == 5);
    /* and so do quiet hours */
    now += 24 * 3600;
    for (int i = 0; i < 3; i++) assert(!guess_begin(&g, owner, 4, now));

    /* one guesser at full speed for a day never delays the owner */
    unsigned char bad[16] = {10, 0, 0, 66};
    memset(&g, 0, sizeof g);
    int tries = 0;
    for (uint64_t end = now + 86400; now < end; now++) {
        tries += !guess_begin(&g, bad, 4, now);
        assert(now >= g.all.until);
    }
    assert(tries < 86400 / GUESS_CAP_S + 12);
    assert(!guess_begin(&g, owner, 4, now));
    guess_right(&g, owner, 4);
    assert(!guess_begin(&g, bad, 4, now + GUESS_CAP_S) && guess_begin(&g, bad, 4, now + GUESS_CAP_S));

    /* a new address for each try still meets the receiver-wide limit */
    memset(&g, 0, sizeof g);
    tries = 0;
    for (uint64_t end = now + 86400; now < end; now++) {
        uint32_t n = (uint32_t) now;
        memcpy(bad, &n, 4);
        while (!guess_begin(&g, bad, 16, now)) { bad[8]++; tries++; }
        assert(guess_begin(&g, owner, 4, now) <= GUESS_CAP_S);
    }
    printf("policy ok, %d tries a day from changing addresses\n", tries);
    assert(tries < 86400 / GUESS_CAP_S + 25);
}

/* The key exchange that ends /pair-setup-pin must not work before the proof. */
static void skipped_proof(void) {
    int made, salt_len, pk_len;
    const char *salt;
    char *pk;
    pairing_t *receiver = pairing_init_generate("", "./guess-receiver.pem", &made);
    pairing_session_t *s = pairing_session_init(receiver);
    unsigned char epk[32], tag[16], hash[64], secret[SRP_SESSION_KEY_SIZE] = {0}, key[16], iv[16];
    assert(srp_new_user(s, receiver, "fixture", "1234", &salt, &salt_len, &pk, &pk_len) == 0);
    free(pk);
    for (int i = 0; i < 2; i++) {
        const char *label = i ? "Pair-Setup-AES-IV" : "Pair-Setup-AES-Key";
        sha_ctx_t *ctx = sha_init();
        sha_update(ctx, (const unsigned char *) label, strlen(label));
        sha_update(ctx, secret, sizeof secret);
        sha_final(ctx, hash, NULL);
        sha_destroy(ctx);
        memcpy(i ? iv : key, hash, 16);
    }
    iv[15]++;
    memset(hash, 7, 32);
    assert(gcm_encrypt(hash, 32, epk, key, iv, tag) > 0);
    assert(srp_confirm_pair_setup(s, receiver, epk, tag) < 0);
    pairing_session_destroy(s);
    pairing_destroy(receiver);
    puts("a skipped proof is refused");
}

static void display(void *cls, const char *pin) { (void) cls; printf("code %s\n", pin ? pin : "-"); fflush(stdout); }
static void audio(void *c, raop_ntp_t *n, aac_decode_struct *d) { (void)c; (void)n; (void)d; }
static void video(void *c, raop_ntp_t *n, h264_decode_struct *d) { (void)c; (void)n; (void)d; }
static void flush(void *c) { (void)c; }

int main(int argc, char **argv) {
    assert(argc >= 2);
    if (!strcmp(argv[1], "policy")) { policy(); return 0; }
    if (!strcmp(argv[1], "skip")) { skipped_proof(); return 0; }
    raop_callbacks_t cb = {.audio_process = audio, .video_process = video, .video_flush = flush, .display_pin = display};
    raop_t *raop = raop_init(24, &cb);
    assert(raop);
    raop_set_log_level(raop, LOGGER_DEBUG);
    raop_set_access(raop, atoi(argv[1]), argc > 2 ? argv[2] : NULL, NULL);
    unsigned short port = 0;
    assert(raop_start(raop, &port) > 0);
    printf("port %u\n", port);
    fflush(stdout);
    char line[32];
    while (fgets(line, sizeof line, stdin)) {
        skew += atol(line);
        puts("moved");
        fflush(stdout);
    }
    raop_destroy(raop);
    puts("clean");
    return 0;
}
