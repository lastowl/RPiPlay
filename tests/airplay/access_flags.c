/* The _airplay record must say when a code or password is needed. */
#include <dns_sd.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
static char seen[32];
static DNSServiceErrorType fake_register(DNSServiceRef *r, DNSServiceFlags f, uint32_t i,
        const char *name, const char *type, const char *domain, const char *host, uint16_t port,
        uint16_t len, const void *txt, DNSServiceRegisterReply cb, void *ctx) {
    uint8_t n = 0;
    const void *v = TXTRecordGetValuePtr(len, txt, "flags", &n);
    (void) r; (void) f; (void) i; (void) name; (void) domain; (void) host; (void) port; (void) cb; (void) ctx;
    if (!strcmp(type, "_airplay._tcp")) snprintf(seen, sizeof(seen), "%.*s", (int) n, v ? (const char *) v : "");
    return 0;
}
#define DNSServiceRegister fake_register
#include "../../lib/dnssd.c"
int main(void) {
    const char hw[6] = {2, 0, 0, 0, 0, 1};
    const char *base[] = {NULL, "0x244"};
    for (int b = 0; b < 2; b++)
        for (int access = 0; access < 5; access++) {
            int err = 0;
            dnssd_t *d = dnssd_init("t", 1, hw, 6, &err);
            if (!d) return 1;
            dnssd_set_profile(d, 0, NULL, base[b], NULL);
            dnssd_set_access(d, access);
            dnssd_register_airplay(d, 7001);
            printf("%s ", seen);
        }
    puts("");
    return 0;
}
