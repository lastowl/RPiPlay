/* Our pairing against the client in macOS itself, many times: some random
 * values start with a zero byte, which 1 connection in 118 once failed on. */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include "pairing.h"
#include "hap_pairing.h"
typedef int (*create_t)(void **, const void *, int);
typedef int (*exch_t)(void *, const void *, size_t, uint8_t **, size_t *, unsigned char *);
typedef void (*flags_t)(void *, uint32_t);
typedef int (*code_t)(void *, const void *, size_t);
int main(int c, char **v) {
    void *h = dlopen("/System/Library/PrivateFrameworks/CoreUtils.framework/CoreUtils", RTLD_NOW);
    create_t create = (create_t) dlsym(h, "PairingSessionCreate"); exch_t exch = (exch_t) dlsym(h, "PairingSessionExchange");
    flags_t flags = (flags_t) dlsym(h, "PairingSessionSetFlags"); code_t code = (code_t) dlsym(h, "PairingSessionSetSetupCode");
    if (!create || !exch || !flags || !code) { printf("missing %p %p %p %p\n", create, exch, flags, code); return 1; }
    int result;
    pairing_t *accessory = pairing_init_generate("AA:BB:CC:DD:EE:FF", v[2], &result);
    int ok = 0, bad = 0, n = atoi(v[1]);
    for (int i = 0; i < n; i++) {
        static char delegate[1024]; void *s = NULL; int e = create(&s, delegate, 1);
        if (e || !s) { printf("create %d\n", e); return 1; }
        flags(s, 0x10); code(s, "3939", 4);
        hap_pairing_t *srv = hap_pairing_init(accessory, "AA:BB:CC:DD:EE:FF");
        uint8_t reply[4096]; size_t rl = 0; const char *why = "";
        unsigned char done = 0; int r = 0;
        for (int step = 0; step < 6; step++) {
            uint8_t *o = NULL; size_t ol = 0;
            r = exch(s, step ? reply : NULL, rl, &o, &ol, &done);
            if (r) { why = "client refused"; break; }
            if (done) break;
            int q = hap_pairing_setup(srv, "3939", 4, 0, 1, o, ol, reply, sizeof(reply), &rl); free(o);
            if (q < 0) { why = "server refused"; r = -1; break; }
        }
        if (!r && done) ok++; else { bad++; printf("FAIL #%d %s %d\n", i, why, r); }
        hap_pairing_destroy(srv); /* session leaked on purpose: test only */
    }
    printf("ok=%d bad=%d\n", ok, bad);
    return bad != 0;
}
