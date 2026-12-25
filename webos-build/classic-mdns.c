/* The optional Music destination advertises just its own RAOP service. */
#include "mdns.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
extern int classic_publish(const char *, unsigned, const char **);
extern void classic_withdraw(void);

static int begin(void) { return 0; }
static void announce(const mdns_service_record *rec, mdns_put_result why, void *ctx) {
    if (strcmp(rec->service_type, "_raop._tcp")) return;
    const char *fields[MDNS_MAX_KV + 1] = {0};
    if (mdns_record_to_strv(rec, fields, MDNS_MAX_KV + 1) < 0 ||
        classic_publish(rec->instance_name, rec->port, fields)) {
        fprintf(stderr, "[classic] advertisement failed\n");
        exit(EXIT_FAILURE);
    }
}
static void withdraw(const mdns_service_record *rec, void *ctx) {
    if (!strcmp(rec->service_type, "_raop._tcp")) classic_withdraw();
}
mdns_backend mdns_external_avahi = { .name = "webos", .mdns_start = begin,
    .mdns_stop = classic_withdraw, .mdns_publish = announce, .mdns_unpublish = withdraw };
