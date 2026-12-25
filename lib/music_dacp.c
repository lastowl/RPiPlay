/* Single-sender DACP for legacy music. No fixed port, web proxy or
 * sender-provided URL. Discovery and HTTP never run on the RTP thread. */
#ifdef RPIPLAY_DACP
#include "music_dacp.h"
#include "netaddr.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int valid_id(const char *s) {
    return s && *s && strlen(s) <= 16 && !s[strspn(s,"0123456789abcdefABCDEF")];
}

void music_dacp_headers(music_dacp_t *d, const char *id, const char *active) {
    if (d->started || (!id && !active)) return;
    d->id[0] = d->active[0] = 0;
    if (!valid_id(id) || !active || !*active || strlen(active) > 10 ||
        active[strspn(active,"0123456789")] || strtoull(active,NULL,10) > UINT32_MAX) return;
    strcpy(d->id,id);
    strcpy(d->active,active);
}

static unsigned get16(const uint8_t *b) {
    return ((unsigned)b[0] << 8) | b[1];
}

/* Decode a DNS name including compression, bounding both the expanded
 * name and pointer traversal. Return the offset after the original name. */
static size_t dns_name(const uint8_t *p, size_t len, size_t pos, char name[256]) {
    size_t next = 0, used = 0;
    unsigned jumps = 0;
    while (pos < len) {
        unsigned n = p[pos++];
        if (!n) {
            name[used] = 0;
            return next ? next : pos;
        }
        if ((n & 192) == 192) {
            if (pos >= len || ++jumps > 16) return 0;
            if (!next) next = pos + 1;
            size_t target = ((n & 63) << 8) | p[pos];
            if (target >= pos - 1) return 0;
            pos = target;
            continue;
        }
        if (n > 63 || n > len-pos || used + n + 1 >= 256 ||
            memchr(p+pos,0,n) || memchr(p+pos,'.',n)) return 0;
        if (used) name[used++] = '.';
        memcpy(name+used,p+pos,n);
        used += n;
        pos += n;
    }
    return 0;
}

static int instance(const char *name, const char *id) {
    const char prefix[] = "iTunes_Ctrl_";
    if (strncasecmp(name,prefix,sizeof(prefix)-1)) return 0;
    name += sizeof(prefix)-1;
    size_t n = strspn(name,"0123456789abcdefABCDEF");
    if (!n || n > 16 || strcasecmp(name+n,"._dacp._tcp.local")) return 0;
    while (n > 1 && *name == '0') { ++name; --n; }
    while (*id == '0' && id[1]) ++id;
    return strlen(id) == n && !strncasecmp(name,id,n);
}

/* The DNS target hostname never selects the HTTP peer. Accept only a
 * matching service record returned by the current RTSP peer itself. */
static int service_port(const uint8_t *p, size_t len, const char *id, unsigned *life) {
    if (len < 12 || (p[2] & 0xfa) != 0x80 || (p[3] & 15)) return 0;
    unsigned questions = get16(p+4), records = get16(p+6)+get16(p+8)+get16(p+10);
    char name[256];
    size_t i = 12;
    for (unsigned q = 0; q < questions; ++q) {
        i = dns_name(p,len,i,name);
        if (!i || len-i < 4) return 0;
        i += 4;
    }
    for (unsigned r = 0; r < records; ++r) {
        i = dns_name(p,len,i,name);
        if (!i || len-i < 10) return 0;
        unsigned type = get16(p+i), cls = get16(p+i+2) & 0x7fff;
        unsigned ttl = (get16(p+i+4)<<16) | get16(p+i+6), bytes = get16(p+i+8);
        i += 10;
        if (bytes > len-i) return 0;
        if (type == 33 && cls == 1 && ttl && bytes >= 7 && instance(name,id)) {
            unsigned port = get16(p+i+4);
            if (port < 1024 || dns_name(p,len,i+6,name) != i+bytes || !*name) return 0;
            *life = ttl < 120 ? ttl : 120;
            return (int)port;
        }
        i += bytes;
    }
    return 0;
}

static const char *action(enum music_key key) {
    switch (key) {
    case MUSIC_PLAY: return "play";
    case MUSIC_PAUSE: return "pause";
    case MUSIC_TOGGLE: return "playpause";
    case MUSIC_PREVIOUS: return "previtem";
    case MUSIC_NEXT: return "nextitem";
    case MUSIC_FORWARD: return "beginff";
    case MUSIC_REWIND: return "beginrew";
    case MUSIC_FORWARD_END: case MUSIC_REWIND_END: return "playresume";
    default: return NULL;
    }
}

static int stopping(music_dacp_t *d) {
    MUTEX_LOCK(d->mailbox.lock);
    int stop = d->stopping;
    MUTEX_UNLOCK(d->mailbox.lock);
    return stop;
}

static int wait_for(music_dacp_t *d, int fd, short events, uint64_t until) {
    struct pollfd p = {fd,events,0};
    while (!stopping(d) && now_ms() < until) {
        int rc = poll(&p,1,40);
        if (rc > 0) return !!(p.revents & events);
        if (rc < 0 && errno != EINTR) break;
    }
    return 0;
}

static int request_command(music_dacp_t *d, int port, const char *cmd) {
    if (!cmd || !port) return 0;
    struct sockaddr_storage peer;
    socklen_t peerlen = netaddr_sockaddr(&peer,d->peer,d->length,port);
    int v6 = d->length == 16;
    if (!peerlen) return 0;
    int fd = socket(peer.ss_family,SOCK_STREAM,0);
    if (fd < 0) return 0;
    char address[NETADDR_TEXT], text[256];
    int status = 0, err = 0;
    socklen_t size = sizeof(err);
    uint64_t until = now_ms()+600;
#ifdef SO_NOSIGPIPE
    int on = 1;
    setsockopt(fd,SOL_SOCKET,SO_NOSIGPIPE,&on,sizeof(on));
#endif
    if (fcntl(fd,F_SETFL,O_NONBLOCK) < 0) goto out;
    if (connect(fd,(struct sockaddr *)&peer,peerlen) < 0 && errno != EINPROGRESS) goto out;
    if (!wait_for(d,fd,POLLOUT,until) || getsockopt(fd,SOL_SOCKET,SO_ERROR,&err,&size) || err) goto out;
    int n = snprintf(text,sizeof(text),"GET /ctrl-int/1/%s HTTP/1.1\r\nHost: %s%s%s:%d\r\n"
                     "Active-Remote: %s\r\nConnection: close\r\n\r\n",cmd,v6?"[":"",
                     netaddr_plain_text(d->peer,d->length,address),v6?"]":"",port,d->active);
    if (n <= 0 || (size_t)n >= sizeof(text)) goto out;
    for (int off = 0; off < n;) {
        if (!wait_for(d,fd,POLLOUT,until)) goto out;
        int sent = send(fd,text+off,n-off,MSG_NOSIGNAL);
        if (sent < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (sent <= 0) goto out;
        off += sent;
    }
    /* Responses may be split across reads. Retain only the status code. */
    for (int off = 0; off < 12;) {
        if (!wait_for(d,fd,POLLIN,until)) goto out;
        int got = recv(fd,text+off,12-off,0);
        if (got < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (got <= 0) goto out;
        off += got;
    }
    text[12] = 0;
    if ((!memcmp(text,"HTTP/1.1 ",9) || !memcmp(text,"HTTP/1.0 ",9)) &&
        strspn(text+9,"0123456789") == 3) status = atoi(text+9);
out:
    close(fd);
    return status;
}

static int request(music_dacp_t *d, int port, enum music_key key) {
    return request_command(d,port,action(key));
}

static int request_seek(music_dacp_t *d, int port, uint32_t ms) {
    char cmd[64];
    snprintf(cmd,sizeof(cmd),"setproperty?dacp.playingtime=%u",(unsigned)ms);
    return request_command(d,port,cmd);
}

static int request_volume(music_dacp_t *d, int port, float db) {
    char cmd[64];
    snprintf(cmd,sizeof(cmd),"setproperty?dmcp.device-volume=%.6f",db);
    return request_command(d,port,cmd);
}

/* A query from an ephemeral port solicits a unicast reply. A PTR query
 * handles zero-padded service names. Also ask for the exact SRV record. */
static void discover(int fd, const char *id, const struct sockaddr_storage *dest, socklen_t size) {
    uint8_t msg[128] = {0};
    msg[5] = 1;
    for (int srv = 0; srv <= 1; ++srv) {
        size_t n = 12;
        if (srv) {
            msg[n++] = 12 + strlen(id);
            memcpy(msg+n,"iTunes_Ctrl_",12); n += 12;
            memcpy(msg+n,id,strlen(id)); n += strlen(id);
        }
        static const uint8_t suffix[] = "\005_dacp\004_tcp\005local";
        memcpy(msg+n,suffix,sizeof(suffix));
        n += sizeof(suffix);
        msg[n++] = 0; msg[n++] = srv ? 33 : 12;
        msg[n++] = 0; msg[n++] = 1;
        sendto(fd,msg,n,0,(const struct sockaddr *)dest,size);
    }
}

#define DACP_KEEP_MS 120000

/* The link-local group and the interface the sender is on. Bind to the
 * address the sender knows: its answer then comes from the one we know. */
static int open_query(const music_dacp_t *d, struct sockaddr_storage *dest, socklen_t *size) {
    static const unsigned char group4[4] = {224,0,0,251},
        group6[16] = {0xff,2,0,0,0,0,0,0,0,0,0,0,0,0,0,0xfb};
    int v6 = d->length == 16, ok;
    int fd = socket(v6 ? AF_INET6 : AF_INET,SOCK_DGRAM,0);
    if (fd < 0) return -1;
    *size = netaddr_sockaddr(dest,v6 ? group6 : group4,d->length,5353);
    if (v6) {
        struct sockaddr_storage local;
        socklen_t n = netaddr_sockaddr(&local,d->local,d->length,0);
        unsigned index = netaddr_interface(d->local,d->length);
        int hops = 255;
        ((struct sockaddr_in6 *)dest)->sin6_scope_id = index;
        ok = index && !bind(fd,(struct sockaddr *)&local,n) &&
            !setsockopt(fd,IPPROTO_IPV6,IPV6_MULTICAST_IF,&index,sizeof(index)) &&
            !setsockopt(fd,IPPROTO_IPV6,IPV6_MULTICAST_HOPS,&hops,sizeof(hops));
    } else {
        struct in_addr local;
        unsigned char ttl = 255;
        memcpy(&local,d->local,4);
        ok = !setsockopt(fd,IPPROTO_IP,IP_MULTICAST_IF,&local,sizeof(local)) &&
            !setsockopt(fd,IPPROTO_IP,IP_MULTICAST_TTL,&ttl,sizeof(ttl));
    }
    if (ok) return fd;
    close(fd);
    return -1;
}

static int from_sender(const music_dacp_t *d, struct sockaddr_storage *from) {
    int length = 0;
    unsigned port = ntohs(from->ss_family == AF_INET6 ? ((struct sockaddr_in6 *)from)->sin6_port :
                                                       ((struct sockaddr_in *)from)->sin_port);
    const unsigned char *a = netaddr_bytes((struct sockaddr *)from,&length);
    return port == 5353 && length == d->length && !memcmp(a,d->peer,length);
}

static void *worker(void *arg) {
    music_dacp_t *d = arg;
    struct sockaddr_storage dest;
    socklen_t dest_size;
    int fd = open_query(d,&dest,&dest_size);
    if (fd < 0) return NULL;
    uint64_t query = 0, expires = 0;
    int port = 0;
    unsigned interval = 500;
    while (!stopping(d)) {
        uint64_t now = now_ms();
        if (port && now >= expires) {
            fprintf(stderr,"[dacp] sender no longer answers\n");
            music_remote_connect(&d->mailbox,0);
            port = 0;
        }
        if (now >= query) {
            discover(fd,d->id,&dest,dest_size);
            query = now + interval;
            if (interval < 8000) interval *= 2;
        }
        if (port) {
            enum music_key key = music_remote_take(&d->mailbox,now);
            float db;
            uint32_t ms;
            if (key == MUSIC_NONE && music_remote_take_seek(&d->mailbox,&ms)) key = MUSIC_SEEK;
            int volume = key == MUSIC_NONE && music_remote_take_volume(&d->mailbox,&db);
            if (key != MUSIC_NONE || volume) {
                int code = volume ? request_volume(d,port,db) :
                    key == MUSIC_SEEK ? request_seek(d,port,ms) : request(d,port,key);
                if (volume) fprintf(stderr,"[dacp] volume=%.1f status=%d\n",db,code);
                else fprintf(stderr,"[dacp] command=%d status=%d\n",key,code);
                if (code == 401 || code == 403) {
                    /* A new SRV record cannot renew a refused session. */
                    music_remote_connect(&d->mailbox,0);
                    break;
                }
                if (!code) {
                    music_remote_connect(&d->mailbox,0);
                    port = 0;
                    query = 0;
                }
            }
        }
        struct pollfd in = {fd,POLLIN,0};
        if (poll(&in,1,40) <= 0 || !(in.revents & POLLIN)) continue;
        uint8_t msg[4096];
        struct sockaddr_storage addr;
        socklen_t size = sizeof(addr);
        int n = recvfrom(fd,msg,sizeof(msg),0,(struct sockaddr *)&addr,&size);
        if (n <= 0 || !from_sender(d,&addr)) continue;
        unsigned life = 0;
        int found = service_port(msg,(size_t)n,d->id,&life);
        if (!found) continue;
        if (!port) {
            music_remote_connect(&d->mailbox,1);
            fprintf(stderr,"[dacp] matched sender\n");
        }
        port = found;
        /* Answers to a one-shot query carry a short life, and losing two or
         * three refreshes is common on Wi-Fi. Refresh by that life, but keep
         * the port longer: a dead one fails its request and is dropped. */
        now = now_ms();
        expires = now+DACP_KEEP_MS;
        query = now+life*750;
        interval = 500;
    }
    close(fd);
    return NULL;
}

music_remote_t *music_dacp_start(music_dacp_t *d, const unsigned char *local,
                                const unsigned char *peer, int length) {
    if (!d->id[0] || !d->active[0] || !local || !peer || (length != 4 && length != 16)) return NULL;
    if (!d->started) {
        memcpy(d->local,local,length);
        memcpy(d->peer,peer,length);
        d->length = length;
        music_remote_init(&d->mailbox);
        d->mailbox.legacy = 1;
        if (pthread_create(&d->worker,NULL,worker,d)) {
            MUTEX_DESTROY(d->mailbox.lock);
            return NULL;
        }
        d->started = 1;
    }
    return &d->mailbox;
}

void music_dacp_stop(music_dacp_t *d) {
    if (d->started) {
        MUTEX_LOCK(d->mailbox.lock);
        d->stopping = 1;
        MUTEX_UNLOCK(d->mailbox.lock);
        pthread_join(d->worker,NULL);
        MUTEX_DESTROY(d->mailbox.lock);
    }
    memset(d,0,sizeof(*d));
}
#endif
