#include <stdint.h>
#include "dnssd_mdns.c"
enum mirror_probe mirror_profile(void) { return MIRROR_NORMAL; }
void mirror_profile_refresh(void) {}
static DNSServiceRef music;
void classic_withdraw(void) {
    service_deallocate(music);
    music = NULL;
}
int classic_publish(const char *instance, unsigned port, const char **fields) {
    txt_record_t txt = {0};
    if (!instance || strlen(instance) > 63 || !port || port > 65535) return -1;
    for (; *fields; fields++) {
        size_t n = strlen(*fields);
        if (!n || n > 255 || txt.len + n + 1 > sizeof(txt.data)) return -1;
        txt.data[txt.len++] = n;
        memcpy(txt.data + txt.len, *fields, n);
        txt.len += n;
    }
    classic_withdraw();
    music = service_register(instance, "_raop._tcp", port, txt.data, txt.len, NULL);
    return music ? 0 : -1;
}
