/* Only synthetic credentials and a loopback server. */
#define RPIPLAY_DACP
#include <music_dacp.c>
#include <assert.h>
#ifdef __APPLE__
#define LOOPBACK "lo0"
#else
#define LOOPBACK "lo"
#endif

static void records(void) {
    /* One legacy question, then a compressed SRV pointing to mac.local. */
    uint8_t p[] = "\0\0\x84\0\0\1\0\1\0\0\0\0"
        "\005_dacp\004_tcp\005local\0\0\014\0\1"
        "\020iTunes_Ctrl_00Af\xc0\014\0\041\200\1\0\0\0\170\0\014"
        "\0\0\0\0\016\151\003mac\xc0\027";
    size_t n=sizeof(p)-1;
    unsigned life=0;
    assert(service_port(p,n,"af",&life)==3689 && life==120);
    assert(service_port(p,n,"000000AF",&life)==3689);
    assert(!service_port(p,n,"f",&life));
    for (size_t i=0;i<n;i++) assert(!service_port(p,i,"af",&life));
    p[n-1]=n-2;
    assert(!service_port(p,n,"af",&life));
    p[n-1]=23;
    p[n-8]=0;
    assert(!service_port(p,n,"af",&life));
    p[n-8]=14;
    p[n-15]=0;
    assert(!service_port(p,n,"af",&life));
}

int main(int argc, char **argv) {
    assert(argc==2 || argc==3);
    records();
    music_dacp_t d={0};
    music_dacp_headers(&d,"a1","9\r\nX: invalid");
    assert(!d.id[0]);
    music_dacp_headers(&d,"a1","4294967296");
    assert(!d.id[0]);
    music_dacp_headers(&d,"01.a","4");
    assert(!d.id[0]);
    music_dacp_headers(&d,"a1","1234567890");
    music_dacp_headers(&d,NULL,NULL);
    assert(!strcmp(d.id,"a1") && !strcmp(d.active,"1234567890"));
    memcpy(d.peer,(uint8_t[]){127,0,0,1},4);
    d.length=4;
    if (argc==3) {      /* the same over IPv6 */
        d.length=netaddr_parse(argv[2],d.peer);
        assert(d.length==16);
        memcpy(d.local,d.peer,16);
        struct sockaddr_storage to, from;
        socklen_t size;
        int fd=open_query(&d,&to,&size);
        assert(fd>=0 && size==sizeof(struct sockaddr_in6));
        assert(((struct sockaddr_in6 *)&to)->sin6_scope_id==if_nametoindex(LOOPBACK));
        close(fd);
        netaddr_sockaddr(&from,d.peer,16,5353);
        assert(from_sender(&d,&from));
        netaddr_set_port(&from,5354);
        assert(!from_sender(&d,&from));
        netaddr_sockaddr(&from,(unsigned char[]){127,0,0,1},4,5353);
        assert(!from_sender(&d,&from));
    }
    music_remote_init(&d.mailbox);
    d.mailbox.legacy=1;
    music_remote_connect(&d.mailbox,1);
    assert(music_remote_ready(&d.mailbox));
    assert(!action(MUSIC_NONE));
    assert(!strcmp(action(MUSIC_FORWARD_END),"playresume"));
    assert(!strcmp(action(MUSIC_REWIND_END),"playresume"));
    assert(!strcmp(action(MUSIC_PREVIOUS),"previtem"));
    assert(!strcmp(action(MUSIC_NEXT),"nextitem"));
    assert(!strcmp(action(MUSIC_TOGGLE),"playpause"));
    assert(request(&d,atoi(argv[1]),MUSIC_PAUSE)==204);
    assert(request(&d,atoi(argv[1]),MUSIC_PLAY)==403);
    float db;
    assert(!music_remote_take_volume(&d.mailbox,&db));
    music_remote_volume(&d.mailbox,-3);
    music_remote_connect(&d.mailbox,0);
    music_remote_volume(&d.mailbox,-24.375f);
    music_remote_connect(&d.mailbox,1);
    assert(music_remote_take_volume(&d.mailbox,&db) && db==-24.375f);
    assert(!music_remote_take_volume(&d.mailbox,&db));
    assert(request_volume(&d,atoi(argv[1]),-24.375f)==204);
    assert(request_seek(&d,atoi(argv[1]),83250)==204);
    MUTEX_DESTROY(d.mailbox.lock);
    music_dacp_stop(&d);
    assert(!d.id[0] && !d.active[0]);
    return 0;
}
