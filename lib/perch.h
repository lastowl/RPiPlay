/* Private to the webOS RAOP implementation. One helper per queue owner. */
#include <grp.h>
#include <sys/wait.h>
#include <signal.h>

#include "queue_item.h"

static void perch_close(raop_conn_t *c, int stop_player) {
    if (c->perch_pid <= 0) return;
    close(c->perch_fd);
    for (int i=0; i<20; i++) {
        pid_t p = waitpid(c->perch_pid,NULL,WNOHANG);
        if (p != 0 && errno != EINTR) break;
        if (p > 0) break;
        usleep(10000);
    }
    if (waitpid(c->perch_pid,NULL,WNOHANG)==0) {
        kill(c->perch_pid,SIGKILL);
        waitpid(c->perch_pid,NULL,0);
    }
    c->perch_pid = 0;
    queue_reset_progress(c);
    if (stop_player) c->raop->callbacks.video_play_url(c->raop->callbacks.cls,NULL,0);
}

static void perch_control(raop_conn_t *c, char op, double value) {
    if (!(value >= 0 && value < 1e8)) return;
    char line[40];
    int len = snprintf(line,sizeof(line),"%c%.4f\n",op,value);
    if (send(c->perch_fd,line,len,MSG_NOSIGNAL|MSG_DONTWAIT)==len)
        logger_log(c->raop->logger,LOGGER_INFO,"Perch control %c %.3f",op,value);
}

static void perch_status(raop_conn_t *c) {
    char buf[512];
    int n;
    while ((n=recv(c->perch_fd,buf,sizeof(buf),MSG_DONTWAIT))>0) {
        for (int i=0; i<n; i++) {
            if (buf[i]=='\n') {
                c->perch_line[c->perch_used]=0;
                sscanf(c->perch_line,"%lf %lf %lf %lf %d",&c->position,&c->duration,&c->rate,
                       &c->buffered,&c->perch_ready);
                c->perch_used=0;
            } else if (c->perch_used < sizeof(c->perch_line)-1)
                c->perch_line[c->perch_used++]=buf[i];
        }
    }
    if (!n) queue_reset_progress(c);
}

static int perch_bundle(plist_t item) {
    plist_t bundle = plist_dict_get_item(item,"clientBundleID");
    char *name = NULL;
    if (bundle) plist_get_string_val(bundle,&name);
    int match = name && !strcmp(name,"com.justsanity.youtvfree.mobile");
    if (name) plist_mem_free(name);
    return match;
}

static uint64_t perch_stream_id(http_request_t *req) {
    const char *stream = http_request_get_header(req,"X-Apple-StreamID");
    if (!stream) stream = http_request_get_header(req,"X-Apple-StreamId");
    if (!stream) stream = http_request_get_header(req,"x-apple-streamid");
    if (!stream || !*stream || strlen(stream)>20 || strspn(stream,"0123456789")!=strlen(stream))
        return 0;
    return strtoull(stream,NULL,10);
}

/* IPv4 only, as is the helper: an IPv6 sender's own URL is refused. */
static int perch_sender_url(raop_conn_t *c, const char *url) {
    char ip[INET_ADDRSTRLEN], prefix[40];
    if (!url || c->remotelen!=4 || !inet_ntop(AF_INET,c->remote,ip,sizeof(ip))) return 0;
    snprintf(prefix,sizeof(prefix),"http://%s:",ip);
    return !strncmp(url,prefix,strlen(prefix)) && !strpbrk(url,"\r\n") && strlen(url)<=500;
}

static int perch_insert(raop_conn_t *c, plist_t item, const char *url, int match, uint64_t sid) {
    perch_close(c,0);
    c->direct_item = 0;
    c->perch_item = match;
    c->perch_stream = match ? sid : 0;
    c->item_replies = 0;
    queue_reset_progress(c);
    if (!match || !url || !c->raop->callbacks.video_play_url) return 0;
    c->fcup_done=1;
    int lan = perch_sender_url(c,url);
    logger_log(c->raop->logger,LOGGER_INFO,"Perch queue stream=%llu source=%s",
               (unsigned long long)sid,lan ? "LAN" : "unreachable");
    if (!lan) return 1;
    char ip[INET_ADDRSTRLEN], dir[1024], address[160], request[512];
    if (!inet_ntop(AF_INET,c->remote,ip,sizeof(ip))) return 1;
    ssize_t len=readlink("/proc/self/exe",dir,sizeof(dir)-10);
    if (len<=0) return 1;
    dir[len]=0;
    char *slash=strrchr(dir,'/');
    if (!slash) return 1;
    strcpy(slash,"/perch");
    int pair[2];
    if (socketpair(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0,pair)<0) return 1;
    long maxfd=sysconf(_SC_OPEN_MAX);
    pid_t pid=fork();
    if (!pid) {
        if (dup2(pair[1],0)<0 || dup2(pair[1],1)<0) _exit(126);
        for (int fd=3; fd<maxfd; fd++) close(fd);
        if (!getuid() && (setgroups(0,NULL) || setgid(65534) || setuid(65534))) _exit(126);
        if (chdir(dir)) _exit(126);
        execl("/usr/bin/node","node","perch-vod.js",ip,(char *)NULL);
        _exit(127);
    }
    close(pair[1]);
    if (pid<0) { close(pair[0]); return 1; }
    c->perch_pid=pid;
    c->perch_fd=pair[0];
    struct pollfd p={pair[0],POLLIN,0};
    len=poll(&p,1,3000)>0 ? recv(pair[0],address,sizeof(address)-1,0) : 0;
    int size=snprintf(request,sizeof(request),"%s\n",url);
    if (len<2 || address[len-1]!='\n' || send(pair[0],request,size,MSG_NOSIGNAL)!=size) {
        logger_log(c->raop->logger,LOGGER_ERR,"Perch helper unavailable");
        perch_close(c,0);
        return 1;
    }
    address[len-1]=0;
    double start=queue_start_seconds(item, 1);
    if (start>0) perch_control(c,'s',start);
    conn_takeover(c);
    c->raop->callbacks.video_play_url(c->raop->callbacks.cls,address,0);
    return 1;
}

static plist_t command_cmtime(double seconds);

static plist_t perch_ranges(double end) {
    plist_t ranges = plist_new_array();
    if (end > 0) {
        plist_t range = plist_new_dict();
        plist_dict_set_item(range, "start", command_cmtime(0));
        plist_dict_set_item(range, "duration", command_cmtime(end));
        plist_array_append_item(ranges, range);
    }
    return ranges;
}

/* What track lists look like on the wire, for a lab run. */
static void queue_trace(const char *what, plist_t list) {
    char *xml = NULL;
    uint32_t size = 0;
    if (!getenv("RPIPLAY_TRACE_TRACKS")) return;
    plist_to_xml(list,&xml,&size);
    if (xml) printf("[queue] trace %s %.*s\n",what,(int)size,xml);
    if (xml) plist_mem_free(xml);
}

/* AP2 remote-control requests get an empty RTSP acknowledgement and a
 * separate command on the encrypted event channel. Standalone clients
 * without SETUP can still read the binary response on their socket. */
static int perch_event(raop_conn_t *c, uint64_t sid, const char *body, uint32_t size) {
    if (!sid) sid = c->perch_stream ? c->perch_stream : (c->control_id ? c->control_id : 1);
    char stream[21];
    snprintf(stream,sizeof(stream),"%llu",(unsigned long long)sid);
    char packet[4096];
    MUTEX_LOCK(c->event_mutex);
    int n = snprintf(packet,sizeof(packet),
        "POST /command RTSP/1.0\r\nX-Apple-StreamID: %s\r\n"
        "Content-Type: application/x-apple-binary-plist\r\n"
        "Content-Length: %u\r\nCSeq: %u\r\n\r\n",stream,size,++c->event_seq);
    if (n<=0 || (size_t)n>=sizeof(packet) || size>sizeof(packet)-n) {
        MUTEX_UNLOCK(c->event_mutex);
        return -1;
    }
    if (++c->item_replies<=12 || c->item_replies%30==0)
        logger_log(c->raop->logger,LOGGER_INFO,
                   "Perch event stream=%s seq=%u bytes=%u ready=%d t=%.2f/%.2f rate=%.0f",
                   stream,c->event_seq,n+size,c->perch_ready,c->position,c->duration,c->rate);
    memcpy(packet+n,body,size);
    int result = event_send_frame(c,packet,n+size);
    MUTEX_UNLOCK(c->event_mutex);
    return result;
}

/* Takes ownership of root. The caller frees the {params: {data}} envelope. */
static char *perch_envelope(plist_t root, uint32_t *size) {
    char *bin = NULL;
    plist_to_bin(root,&bin,size);
    plist_free(root);
    if (!bin) return NULL;
    plist_t outer = plist_new_dict(), params = plist_new_dict();
    plist_dict_set_item(params,"data",plist_new_data(bin,*size));
    plist_mem_free(bin);
    plist_dict_set_item(outer,"params",params);
    bin = NULL;
    plist_to_bin(outer,&bin,size);
    plist_free(outer);
    return bin;
}

static int direct_queue(raop_conn_t *c, enum video_command op, const char *url, double value);

static void perch_reply(raop_conn_t *c, http_request_t *req, http_response_t *response,
                        plist_t root, const char *type, char **data, int *length) {
    plist_t reply = plist_new_dict();
    plist_t mid = plist_dict_get_item(root,"messageID");
    if (mid) plist_dict_set_item(reply,"messageID",plist_copy(mid));
    plist_dict_set_item(reply,"type",plist_new_string(type));
    plist_dict_set_item(reply,"kind",plist_new_string("response"));
    int ready = c->perch_ready && c->duration>0;
    if (!strcmp(type,"playbackInfo")) {
        plist_t info = plist_new_dict(), item = plist_new_dict();
        plist_dict_set_item(item,"uuid",plist_new_string(c->item_uuid));
        plist_dict_set_item(info,"item",item);
        plist_dict_set_item(info,"rate",plist_new_real(c->rate));
        plist_dict_set_item(info,"readyToPlay",plist_new_bool(ready));
        plist_dict_set_item(info,"playbackLikelyToKeepUp",plist_new_bool(ready));
        plist_dict_set_item(info,"playbackState",plist_new_string(
            !ready ? "loading" : c->rate ? "playing" : "paused"));
        if (ready || c->event_conn<0) {
            plist_dict_set_item(info,"position",command_cmtime(c->position));
            plist_dict_set_item(info,"duration",command_cmtime(c->duration));
            plist_dict_set_item(info,"seekableTimeRanges",perch_ranges(ready ? c->duration : 0));
            plist_dict_set_item(info,"loadedTimeRanges",perch_ranges(c->buffered));
        }
        plist_dict_set_item(info,"interstitialInfo",plist_new_dict());
        plist_dict_set_item(reply,"info",info);
    } else if (!strcmp(type,"property")) {
        char *key = NULL;
        plist_t prop = plist_dict_get_item(root,"property");
        if (prop) plist_get_string_val(prop,&key);
        if (key) {
            plist_dict_set_item(reply,"key",plist_new_string(key));
            plist_t value = NULL;
            if (!strcmp(key,"hasEnabledAudio")) value = plist_new_bool(1);
            if (!strcmp(key,"muted")) value = plist_new_bool(0);
            if (!strcmp(key,"seekableTimeRanges")) value = perch_ranges(ready ? c->duration : 0);
            if (!strcmp(key,"loadedTimeRanges")) value = perch_ranges(c->buffered);
            if (!strcmp(key,"selectedMediaArray") && c->direct_item) {
                direct_queue(c,VIDEO_STATUS,NULL,0);
                value = queue_selection(&c->tracks,c->queue.chosen);
                queue_trace("answer",value);
            }
            if (!value || !strcmp(key,"selectedMediaArray"))
                logger_log(c->raop->logger,LOGGER_INFO,"[queue] sender asks for %.60s, %s",key,
                           value ? "answered" : "unknown here");
            if (value) plist_dict_set_item(reply,"value",value);
            plist_mem_free(key);
        }
    }
    uint32_t size = 0;
    char *bin = perch_envelope(reply,&size);
    if (!bin) return;
    int sent = perch_event(c,perch_stream_id(req),bin,size)==0;
    if (strcmp(type,"playbackInfo") || c->item_replies==1)
        logger_log(c->raop->logger,LOGGER_INFO,"Perch reply %s via %s ready=%d t=%.2f/%.2f",
                   type,sent ? "event" : "direct",ready,c->position,c->duration);
    if (sent) plist_mem_free(bin);
    else {
        *data=bin;
        *length=(int)size;
        http_response_add_header(response,"Content-Type","application/x-apple-binary-plist");
    }
}

/* AP2 queue items with a directly fetchable URL use the same replies and
 * stream ordering as Perch, with playback state supplied by the renderer. */
static int direct_queue(raop_conn_t *c, enum video_command op, const char *url, double value) {
    video_control_t cmd = {0};
    if (!c->raop->callbacks.video_control || !(value >= 0 && value < 1e9)) return 0;
    if (op == VIDEO_OPEN) conn_takeover(c);
    cmd.owner.queue = c;
    if (c->remotelen == 4 || c->remotelen == 16) {
        cmd.owner.length = c->remotelen;
        memcpy(cmd.owner.peer, c->remote, c->remotelen);
    }
    cmd.command = op;
    cmd.url = url;
    cmd.value = value;
    if (!c->raop->callbacks.video_control(c->raop->callbacks.cls, &cmd)) return 0;
    if (op == VIDEO_STATUS) {
        c->rate = cmd.status.playing;
        c->position = cmd.status.position;
        c->duration = cmd.status.duration;
        c->buffered = cmd.status.buffered;
        c->perch_ready = cmd.status.ready;
        c->item_over = cmd.status.ended;
        c->tracks = cmd.status.tracks;
    }
    return 1;
}

static void queue_send(raop_conn_t *c, plist_t message) {
    if (c->event_conn < 0) {            /* a sender without SETUP polls instead */
        plist_free(message);
        return;
    }
    uint32_t size = 0;
    char *bin = perch_envelope(message,&size);
    if (!bin) return;
    perch_event(c,c->perch_stream,bin,size);
    plist_mem_free(bin);
}

static void queue_select(raop_conn_t *c, plist_t list) {
    char json[QUEUE_TRACKS_MAX];
    video_control_t cmd = {.command = VIDEO_TRACKS, .asset = json};
    queue_trace("choice",list);
    if (!queue_tracks(list,json,sizeof(json))) return;
    cmd.owner.queue = c;
    if (c->remotelen == 4 || c->remotelen == 16) {
        cmd.owner.length = c->remotelen;
        memcpy(cmd.owner.peer,c->remote,c->remotelen);
    }
    if (c->queue.chosen) plist_free(c->queue.chosen);
    c->queue.chosen = plist_copy(list);
    if (c->raop->callbacks.video_control(c->raop->callbacks.cls,&cmd))
        logger_log(c->raop->logger,LOGGER_INFO,"[queue] tracks %s",json);
}

static void play_item(raop_conn_t *c, plist_t item, uint64_t sid, int is_perch);

/* Leave the current item for the next one that waits, keeping a pause. */
static void queue_advance(raop_conn_t *c, const char *reason) {
    char before[80];
    uint64_t sid = 0;
    int paused = c->perch_ready && !c->rate && !c->item_over;
    plist_t item = play_queue_take(&c->queue,0,&sid);
    snprintf(before,sizeof(before),"%s",c->item_uuid);
    if (item) {
        logger_log(c->raop->logger,LOGGER_INFO,"[queue] next item, %d more",c->queue.count);
        play_item(c,item,sid,0);
        if (c->direct_item) {
            if (paused) direct_queue(c,VIDEO_RATE,NULL,0);
            plist_t tracks = plist_dict_get_item(item,"selectedMediaArray");
            if (tracks) queue_select(c,tracks);
        }
    } else {
        direct_queue(c,VIDEO_STOP,NULL,0);
        queue_reset_progress(c);
        c->direct_item = 0;
        c->item_uuid[0] = 0;
    }
    c->queue.ended = c->item_over = 0;
    snprintf(c->queue.left,sizeof(c->queue.left),"%s",before);
    c->queue.state = NULL;
    plist_t message = queue_notification("currentItemChanged",before,item ? c->item_uuid : NULL);
    if (reason) plist_dict_set_item(message,"reason",plist_new_string(reason));
    queue_send(c,message);
    if (item) plist_free(item);
}

/* Senders ask for playbackInfo about once a second, so their own requests
 * drive this. No other thread touches the queue. */
static void queue_tick(raop_conn_t *c) {
    if (!c->direct_item || !direct_queue(c,VIDEO_STATUS,NULL,0)) return;
    if (!c->item_over) c->queue.ended = 0;      /* also after seeking back */
    else if (!c->queue.ended) {
        c->queue.ended = 1;
        queue_send(c,queue_notification("itemPlayedToEnd",c->item_uuid,NULL));
        logger_log(c->raop->logger,LOGGER_INFO,"[queue] item ended, %d waiting",c->queue.count);
        if (c->queue.count && !c->queue.stay) {
            queue_advance(c,"ended");
            return;
        }
    }
    /* The sender then asks for selectedMediaArray, so its own menu follows a
     * change made with the TV remote. It matches by number, and a track
     * without one would blank that menu. */
    if (queue_numbered(&c->tracks) && (strcmp(c->told_item,c->item_uuid) || memcmp(&c->told,&c->tracks,sizeof(c->told)))) {
        c->told = c->tracks;
        snprintf(c->told_item,sizeof(c->told_item),"%s",c->item_uuid);
        queue_send(c,queue_notification("selectedMediaArrayChanged",c->item_uuid,NULL));
    }
    const char *state = !c->perch_ready ? "loading" : c->rate ? "playing" : "paused";
    if (state != c->queue.state) {
        c->queue.state = state;
        queue_send(c,queue_state_event(state,c->item_uuid));
    }
}

/* Returns 1 if the command was about the queue and is done. */
static int queue_command(raop_conn_t *c, const char *type, plist_t root, uint64_t sid) {
    char uuid[80];
    plist_t item = plist_dict_get_item(root,"item");
    int named = queue_uuid(item,uuid,sizeof(uuid));
    int at = named ? play_queue_find(&c->queue,uuid) : -1;
    if (!strcmp(type,"insertPlayQueueItem") && (c->direct_item || c->relay_stream) && PLIST_IS_DICT(item) && !perch_bundle(item)) {
        char after[80];
        if (!queue_uuid(plist_dict_get_item(root,"itemAfter"),after,sizeof(after))) return 0;
        int previous = play_queue_find(&c->queue,after);
        /* The sender may not know yet that we moved on. */
        if (previous < 0 && strcmp(after,c->item_uuid) && strcmp(after,c->queue.left)) return 0;
        if (at >= 0 || (named && !strcmp(uuid,c->item_uuid))) return 1;     /* repeated */
        logger_log(c->raop->logger,LOGGER_INFO,"[queue] item %s",
                   play_queue_add(&c->queue,previous,item,sid) ? "waits" : "refused, too many");
        if (c->queue.ended && !c->queue.stay) queue_advance(c,"ended");
        return 1;
    }
    if (!strcmp(type,"removePlayQueueItem") && named) {
        if (at >= 0) plist_free(play_queue_take(&c->queue,at,NULL));
        else if (c->direct_item && !strcmp(uuid,c->item_uuid)) queue_advance(c,NULL);
        return 1;
    }
    if (!strcmp(type,"setProperty")) {
        char key[64];
        queue_text(root,"property",key,sizeof(key));
        plist_t value = plist_dict_get_item(root,"value");
        if (!strcmp(key,"selectedMediaArray") && value) {
            if (at >= 0) plist_dict_set_item(c->queue.item[at],key,plist_copy(value));
            else if (c->direct_item && (!named || !strcmp(uuid,c->item_uuid))) queue_select(c,value);
        } else if (!strcmp(key,"actionAtItemEnd") && value)
            c->queue.stay = perch_number(value) != 0;   /* AVPlayer: 0 advance, 1 pause, 2 none */
    }
    return 0;
}

static void direct_command(raop_conn_t *c, const char *type, plist_t root) {
    if (!strcmp(type,"setRate")) {
        double rate = perch_number(plist_dict_get_item(root,"rate"));
        if (rate == 0 || rate == 1) direct_queue(c, VIDEO_RATE, NULL, rate);
    } else if (!strcmp(type,"seek") || !strcmp(type,"seekToTime")) {
        plist_t t = plist_dict_get_item(root,"position");
        if (!t) t = plist_dict_get_item(root,"time");
        direct_queue(c, VIDEO_SEEK, NULL, perch_number(t));
    } else if (!strcmp(type,"stop")) {
        play_queue_clear(&c->queue);
        direct_queue(c, VIDEO_STOP, NULL, 0);
        queue_reset_progress(c);
        return;
    }
    if (!direct_queue(c, VIDEO_STATUS, NULL, 0)) c->rate = c->perch_ready = 0;
}
