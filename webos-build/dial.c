/*
 * Minimal DIAL/SSDP responder for AirShow-style second-screen launch.
 *
 * The newer LG TV does not implement Google Cast/CASTV2; it advertises DIAL
 * over SSDP (UDP 1900) and serves the device description / app launch API on
 * HTTP 36866. A sender POSTs /apps/YouTube with a contentTarget URL; the LG
 * service launches youtube.leanback.v4 with
 *   {id: "youtube.leanback.v4", params: {contentTarget: ...}}
 *
 * This file implements the same wire shape, but launches our own web app with
 * the contentTarget (the app's launch.html equivalent). It is deliberately
 * opt-in: RPIPLAY_DIAL=1.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "threads.h"
#include "webos_av.h"

#define DIAL_APP_ID "com.rpiplay.airplay"
#define DIAL_HTTP_PORT 36866
#define DIAL_SSDP_PORT 1900
#define DIAL_ST "urn:dial-multiscreen-org:service:dial:1"
#define DIAL_MCAST "239.255.255.250"

static char g_name[128] = "RPiPlay";
static char g_model[128] = "LG 49UF850V";
static char g_uuid[64];
static char g_ip[INET_ADDRSTRLEN];
static int g_http_port;
static int g_http_fd = -1;
static volatile int g_running;

static int
get_local_ip(char *out, size_t cap)
{
    struct ifaddrs *ifs = NULL, *i;
    if (getifaddrs(&ifs) != 0)
        return -1;
    for (i = ifs; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET)
            continue;
        if (!(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK))
            continue;
        struct sockaddr_in *sin = (struct sockaddr_in *) i->ifa_addr;
        if (inet_ntop(AF_INET, &sin->sin_addr, out, cap))
            break;
    }
    freeifaddrs(ifs);
    return i ? 0 : -1;
}

static void
json_escape(char *dst, size_t cap, const char *src)
{
    size_t o = 0;
    for (; src && *src && o + 2 < cap; src++) {
        if (*src == '"' || *src == '\\')
            dst[o++] = '\\';
        dst[o++] = *src;
    }
    dst[o] = 0;
}

static void
launch_app(const char *app, const char *content)
{
    char esc[768], payload[1024], reply[256];
    const char *app_id = DIAL_APP_ID;
    const char *extra = ",\"urlMode\":true";

    if (app && !strcasecmp(app, "YouTube")) {
        app_id = "youtube.leanback.v4";   /* native LG YouTube app */
        extra = "";
    } else if (app && !strcasecmp(app, "Netflix")) {
        app_id = "Netflix";
        extra = "";
    }
    if (content && *content) {
        json_escape(esc, sizeof(esc), content);
        snprintf(payload, sizeof(payload),
                 "{\"id\":\"%s\",\"params\":{\"contentTarget\":\"%s\"%s}}",
                 app_id, esc, extra);
    } else {
        snprintf(payload, sizeof(payload), "{\"id\":\"%s\"}", app_id);
    }
    if (webos_bus_call("luna://com.webos.applicationManager/launch", payload,
                       reply, sizeof(reply), 5000))
        printf("[dial] launch %s (%s) -> %s\n", app_id,
               content ? content : "(no content)", reply);
    else
        printf("[dial] launch failed for %s\n", app_id);
    fflush(stdout);
}

/* --- SSDP ----------------------------------------------------------------- */

static THREAD_RETVAL
ssdp_thread(void *arg)
{
    (void) arg;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return 0;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(DIAL_SSDP_PORT);
    if (bind(fd, (struct sockaddr *) &addr, sizeof(addr)) < 0) {
        printf("[dial] ssdp bind failed: %s\n", strerror(errno));
        close(fd);
        return 0;
    }
    struct ip_mreq mreq;
    memset(&mreq, 0, sizeof(mreq));
    mreq.imr_multiaddr.s_addr = inet_addr(DIAL_MCAST);
    mreq.imr_interface.s_addr = htonl(INADDR_ANY);
    setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
    printf("[dial] SSDP listening on %s:%d\n", g_ip, DIAL_SSDP_PORT);
    fflush(stdout);

    char buf[2048];
    while (g_running) {
        struct pollfd p = { .fd = fd, .events = POLLIN };
        if (poll(&p, 1, 500) <= 0)
            continue;
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int n = recvfrom(fd, buf, sizeof(buf) - 1, 0, (struct sockaddr *) &from, &fl);
        if (n <= 0)
            continue;
        buf[n] = 0;
        if (strncmp(buf, "M-SEARCH", 8) != 0)
            continue;
        if (!strstr(buf, DIAL_ST) && !strstr(buf, "ssdp:all"))
            continue;
        char resp[1024];
        int r = snprintf(resp, sizeof(resp),
                 "HTTP/1.1 200 OK\r\n"
                 "CACHE-CONTROL: max-age=1800\r\n"
                 "EXT:\r\n"
                 "LOCATION: http://%s:%d/device-desc.xml\r\n"
                 "SERVER: WebOS/1.5 UPnP/1.0 webOSTV/1.0\r\n"
                 "ST: %s\r\n"
                 "USN: %s::%s\r\n"
                 "BOOTID.UPNP.ORG: 1\r\n"
                 "CONFIGID.UPNP.ORG: 1\r\n"
                 "\r\n",
                 g_ip, g_http_port, DIAL_ST, g_uuid, DIAL_ST);
        sendto(fd, resp, r, 0, (struct sockaddr *) &from, fl);
    }
    close(fd);
    return 0;
}

/* --- HTTP ----------------------------------------------------------------- */

static int
send_all(int fd, const char *buf, int len)
{
    int w = 0;
    while (w < len) {
        int r = send(fd, buf + w, len - w, 0);
        if (r <= 0)
            return -1;
        w += r;
    }
    return 0;
}

static void
send_response(int fd, int code, const char *reason, const char *ctype,
              const char *body, const char *extra)
{
    char hdr[512];
    int blen = body ? (int) strlen(body) : 0;
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %d\r\n"
                     "Connection: close\r\n"
                     "%s\r\n",
                     code, reason, ctype, blen, extra ? extra : "");
    send_all(fd, hdr, n);
    if (blen)
        send_all(fd, body, blen);
}

static const char *
device_desc(void)
{
    static char xml[2048];
    snprintf(xml, sizeof(xml),
        "<?xml version=\"1.0\"?>\n"
        "<root xmlns=\"urn:schemas-upnp-org:device-1-0\">"
        "<specVersion><major>1</major><minor>0</minor></specVersion>"
        "<device>"
        "<deviceType>urn:dial-multiscreen-org:device:dial:1</deviceType>"
        "<friendlyName>%s</friendlyName>"
        "<manufacturer>LG Electronics</manufacturer>"
        "<modelName>%s</modelName>"
        "<modelNumber>WEBOS</modelNumber>"
        "<UDN>%s</UDN>"
        "<serviceList><service>"
        "<serviceType>" DIAL_ST "</serviceType>"
        "<serviceId>urn:dial-multiscreen-org:serviceId:dial</serviceId>"
        "<SCPDURL>/scpd.xml</SCPDURL>"
        "<controlURL>/control</controlURL>"
        "<eventSubURL>/event</eventSubURL>"
        "</service></serviceList>"
        "<manufacturerURL>http://www.lge.com</manufacturerURL>"
        "</device></root>\n",
        g_name, g_model, g_uuid);
    return xml;
}

static const char *
app_status(const char *name, int running)
{
    static char xml[512];
    snprintf(xml, sizeof(xml),
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<service xmlns=\"urn:dial-multiscreen-org:schemas:dial\" dialVer=\"1.7\">"
        "<name>%s</name><options allowStop=\"true\"/>"
        "<state>%s</state><link rel=\"run\" href=\"run\"/>"
        "</service>\n", name, running ? "running" : "stopped");
    return xml;
}

static const char *
app_list(void)
{
    static char xml[512];
    snprintf(xml, sizeof(xml),
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<apps><app><name>YouTube</name><state>stopped</state></app>"
        "<app><name>Netflix</name><state>stopped</state></app></apps>\n");
    return xml;
}

static void
url_decode(char *s)
{
    char *o = s;
    while (*s) {
        if (*s == '%' && isxdigit((unsigned char) s[1]) && isxdigit((unsigned char) s[2])) {
            int hi = s[1] <= '9' ? s[1] - '0' : (tolower(s[1]) - 'a' + 10);
            int lo = s[2] <= '9' ? s[2] - '0' : (tolower(s[2]) - 'a' + 10);
            *o++ = (char) ((hi << 4) | lo);
            s += 3;
        } else if (*s == '+') {
            *o++ = ' ';
            s++;
        } else {
            *o++ = *s++;
        }
    }
    *o = 0;
}

static const char *
find_content_target(const char *body)
{
    static char value[768];
    const char *p = NULL;
    value[0] = 0;
    if (!body || !*body)
        return value;
    if ((p = strstr(body, "contentTarget=")) != NULL)
        p += strlen("contentTarget=");
    else if ((p = strstr(body, "<contentTarget>")) != NULL)
        p += strlen("<contentTarget>");
    else if ((p = strstr(body, "\"contentTarget\"")) != NULL) {
        p = strchr(p, ':');
        if (p) {
            p++;
            while (*p == ' ' || *p == '"') p++;
        }
    }
    if (!p)
        return value;
    const char *end = p;
    if (*p == '<' || *p == '"') {
        char close = *p == '<' ? '<' : '"';
        if (*p == '<')
            while (*end && !(end[0] == '<' && end[1] == '/')) end++;
        else
            while (*end && *end != close) end++;
    } else {
        while (*end && *end != '&' && *end != '<' && *end != '"' &&
               *end != '\r' && *end != '\n') end++;
    }
    size_t n = (size_t) (end - p);
    if (n >= sizeof(value)) n = sizeof(value) - 1;
    memcpy(value, p, n);
    value[n] = 0;
    url_decode(value);
    return value;
}

static void
handle_http(int fd)
{
    char req[8192];
    int n = 0;
    while (n < (int) sizeof(req) - 1) {
        int r = recv(fd, req + n, sizeof(req) - 1 - n, 0);
        if (r <= 0)
            break;
        n += r;
        req[n] = 0;
        if (strstr(req, "\r\n\r\n"))
            break;
    }
    if (n <= 0)
        return;
    req[n] = 0;
    char method[16] = { 0 }, path[512] = { 0 };
    if (sscanf(req, "%15s %511s", method, path) != 2)
        return;
    char *body = strstr(req, "\r\n\r\n");
    if (body) body += 4;
    int clen = 0;
    const char *cl = strcasestr(req, "\r\nContent-Length:");
    if (cl) clen = atoi(cl + strlen("\r\nContent-Length:"));
    (void) clen;

    printf("[dial] %s %s%s%s\n", method, path,
           body && *body ? " body=" : "", body && *body ? body : "");
    fflush(stdout);

    char app[64] = { 0 };
    if (sscanf(path, "/apps/%63[^/]", app) == 1) {
        if (!strcasecmp(app, "YouTube") || !strcasecmp(app, "Netflix")) {
            if (!strcmp(method, "GET")) {
                send_response(fd, 200, "OK",
                              "application/xml; charset=utf-8", app_status(app, 0), NULL);
            } else if (!strcmp(method, "POST") && !strstr(path, "/stop")) {
                const char *content = find_content_target(body);
                char extra[160];
                launch_app(app, content);
                snprintf(extra, sizeof(extra), "LOCATION: http://%s:%d/apps/%s/run\r\n",
                         g_ip, g_http_port, app);
                send_response(fd, 201, "Created", "text/plain", "", extra);
            } else {
                send_response(fd, 204, "No Content", "text/plain", "", NULL);
            }
            return;
        }
    }
    if (!strcmp(path, "/apps")) {
        send_response(fd, 200, "OK", "application/xml; charset=utf-8", app_list(), NULL);
    } else if (!strcmp(path, "/device-desc.xml") || !strcmp(path, "/")) {
        send_response(fd, 200, "OK", "text/xml; charset=utf-8", device_desc(), NULL);
    } else if (!strcmp(path, "/scpd.xml")) {
        send_response(fd, 200, "OK", "text/xml; charset=utf-8",
                      "<?xml version=\"1.0\"?><scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
                      "<specVersion><major>1</major><minor>0</minor></specVersion>"
                      "<serviceStateTable><stateVariable sendEvents=\"no\"><name>X_PlaceHolder</name>"
                      "<dataType>string</dataType></stateVariable></serviceStateTable></scpd>", NULL);
    } else {
        send_response(fd, 404, "Not Found", "text/plain", "not found", NULL);
    }
}

static int
dial_http_listen(void)
{
    const int ports[] = { DIAL_HTTP_PORT, DIAL_HTTP_PORT + 1,
                          DIAL_HTTP_PORT + 2, DIAL_HTTP_PORT + 3 };
    for (int i = 0; i < (int) (sizeof(ports) / sizeof(ports[0])); i++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0)
            return -1;
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(ports[i]);
        if (bind(fd, (struct sockaddr *) &addr, sizeof(addr)) == 0 && listen(fd, 8) == 0) {
            g_http_port = ports[i];
            return fd;
        }
        printf("[dial] HTTP port %d unavailable: %s\n", ports[i], strerror(errno));
        close(fd);
    }
    return -1;
}

static THREAD_RETVAL
http_thread(void *arg)
{
    (void) arg;
    int fd = g_http_fd;
    if (fd < 0)
        return 0;
    printf("[dial] HTTP listening on %s:%d\n", g_ip, g_http_port);
    fflush(stdout);
    while (g_running) {
        struct pollfd p = { .fd = fd, .events = POLLIN };
        if (poll(&p, 1, 500) <= 0)
            continue;
        int c = accept(fd, NULL, NULL);
        if (c < 0)
            continue;
        handle_http(c);
        close(c);
    }
    close(fd);
    return 0;
}

void
webos_dial_start(const char *name, const unsigned char *hw, int hwlen)
{
    const char *e = getenv("RPIPLAY_DIAL");
    /* Opt-in: the old TV already has a native DIAL service (UPnP 2023 /
     * apps 36866). Our responder is only for platforms without one; leave it
     * off so the native service is not shadowed. */
    if (!e || (strcmp(e, "1") != 0 && strcasecmp(e, "true") != 0 &&
               strcasecmp(e, "yes") != 0))
        return;
    if (g_running)
        return;
    if (name && *name)
        snprintf(g_name, sizeof(g_name), "%s", name);
    if (get_local_ip(g_ip, sizeof(g_ip)) != 0)
        snprintf(g_ip, sizeof(g_ip), "127.0.0.1");
    if (hw && hwlen >= 6)
        snprintf(g_uuid, sizeof(g_uuid),
                 "uuid:%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x",
                 hw[0], hw[1], hw[2], hw[3], hw[4], hw[5], 0, 0, 0, 0, 0, 0);
    else
        snprintf(g_uuid, sizeof(g_uuid), "uuid:rpiplay");
    g_http_fd = dial_http_listen();
    if (g_http_fd < 0) {
        printf("[dial] no free HTTP port; DIAL disabled\n");
        fflush(stdout);
        return;
    }
    g_running = 1;
    pthread_t t1, t2;
    if (pthread_create(&t1, NULL, http_thread, NULL) == 0)
        pthread_detach(t1);
    if (pthread_create(&t2, NULL, ssdp_thread, NULL) == 0)
        pthread_detach(t2);
    printf("[dial] enabled as %s (%s) on %s:%d\n", g_name, g_uuid, g_ip, g_http_port);
    fflush(stdout);
}
