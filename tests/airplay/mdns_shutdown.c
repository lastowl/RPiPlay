/* Capture packets on a local socket pair. No multicast or DNS registration. */
#include <stdint.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <stddef.h>
static ssize_t capture(int fd, const void *data, size_t length, int flags,
                       const struct sockaddr *address, socklen_t size)
{
    return send(fd, data, length, flags);
}
#define sendto capture
/* The record test builds TXT data only; it must never reach the network. */
#define socket(...) (-1)
#include "dnssd_mdns.c"
#undef sendto
#undef socket
enum mirror_probe mirror_profile(void) { return MIRROR_NORMAL; }

/* The value of one key in a TXT record, as text. */
static const char *value(const txt_record_t *rec, const char *key)
{
    static char out[256];
    size_t n = strlen(key);
    for (unsigned i = 0; i < rec->len; i += 1 + rec->data[i]) {
        if (rec->data[i] <= n || memcmp(rec->data + i + 1, key, n) || rec->data[i + 1 + n] != '=') continue;
        snprintf(out, sizeof(out), "%.*s", (int)(rec->data[i] - n - 1), (const char *)rec->data + i + n + 2);
        return out;
    }
    return "";
}

/* Mac Music chooses its route from the audio record, so only that one may
 * leave URL video out. AirPlay 2 records are never changed. */
static void records(void)
{
    static const char *want[] = {"0x4", "0x4", "0x84", "0x204", "0x20c"};
    for (int access = 0; access < 5; ++access) {
        static const char mac[6] = {2, 0, 0, 0, 0, 1};
        int err;
        dnssd_t *d = dnssd_init("Test", 4, mac, 6, &err);
        assert(d);
        dnssd_set_access(d, access);
        dnssd_register_airplay(d, 7001);
        assert(!strcmp(value(&d->airplay_record, "flags"), want[access]));
        assert(!strcmp(value(&d->hevc_record, "flags"), want[access]));
    }
    static const char hw[6] = {2, 0, 0, 0, 0, 1};
    static const char *ap2 = "0x7FCAD0,0x383CB46";
    int error;
    for (int i = 0; i < 3; ++i) {
        dnssd_t *d = dnssd_init("Test", 4, hw, 6, &error);
        assert(d);
        dnssd_set_features(d, i == 2 ? ap2 : AP1_VIDEO_FEATURES);
        dnssd_set_buffered(d, 1);
        dnssd_set_classic(d, i == 1);
        dnssd_register_raop(d, 7000);
        dnssd_register_airplay(d, 7001);
        assert(!strcmp(value(&d->raop_record, "ft"), i == 2 ? ap2 : i ? RAOP_FT : AP1_VIDEO_FEATURES));
        assert(!strcmp(value(&d->airplay_record, "features"), i == 2 ? ap2 : AP1_VIDEO_FEATURES));
        dnssd_destroy(d);
    }
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "records")) {
        records();
        return 0;
    }
    classic_host = argc > 1;
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, fds) == 0);
    DNSServiceRef ref = calloc(1, sizeof(*ref));
    assert(ref);
    ref->sock = fds[0];
    ref->sock6 = -1;
    ref->name = strdup("Test");
    ref->regtype = strdup("_raop._tcp");
    ref->port = 7000;
    ref->txt_data = (uint8_t *)strdup("\003a=b");
    ref->txt_len = 4;
    assert(pipe(ref->stop_pipe) == 0);
    int inherited = dup(ref->stop_pipe[1]);
    assert(inherited >= 0);
    assert(!pthread_create(&ref->thread, NULL, mdns_thread, ref));
    for (int i = 0; i < 2; ++i) {
        uint8_t packet[MAX_MDNS_PKT];
        ssize_t length = recv(fds[1], packet, sizeof(packet), 0);
        assert(length > 0);
        fwrite(packet, 1, length, stdout);
        if (!i) service_deallocate(ref);
    }
    close(inherited);
    close(fds[1]);
    return 0;
}
