/* Private to the webOS RAOP connection. No outbound network access from
 * this helper. Each request and response belongs to one stream and item. */
static void fcup_reset(raop_conn_t *c) {
    MUTEX_LOCK(c->event_mutex);
    pid_t pid = c->relay_pid;
    if (pid>0) close(c->relay_fd);
    c->relay_pid=0;
    c->relay_request=0;
    c->relay_expected[0]=0;
    c->relay_stream=0;
    c->fcup_done=1;
    MUTEX_UNLOCK(c->event_mutex);
    if (pid<=0) return;
    for (int i=0; i<15; i++) {
        int rc=waitpid(pid,NULL,WNOHANG);
        if (rc==pid || (rc<0 && errno==ECHILD)) return;
        usleep(10000);
    }
    if (waitpid(pid,NULL,WNOHANG)==0) {
        kill(pid,SIGKILL);
        while (waitpid(pid,NULL,0)<0 && errno==EINTR) {}
    }
}

static int fcup_body(int fd, const char *url, const char *bytes, int size) {
    char header[1024];
    int n=snprintf(header,sizeof(header),"%d%s%s\n",size,url?" ":"",url?url:"");
    return n>0 && n<(int)sizeof(header) &&
        event_send_all(fd,(const unsigned char *)header,n)==0 &&
        (!size || event_send_all(fd,(const unsigned char *)bytes,size)==0);
}

static int fcup_start(raop_conn_t *c, const char *bytes, int size) {
    char dir[1024], address[160];
    ssize_t n=readlink("/proc/self/exe",dir,sizeof(dir)-10);
    if (n<=0 || n>=sizeof(dir)-10) return 0;
    dir[n]=0;
    char *slash=strrchr(dir,'/');
    if (!slash) return 0;
    strcpy(slash,"/perch");
    long maxfd=sysconf(_SC_OPEN_MAX);
    int pair[2];
    if (maxfd<0 || socketpair(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0,pair)) return 0;
    pid_t pid=fork();
    if (!pid) {
        if (dup2(pair[1],0)<0 || dup2(pair[1],1)<0) _exit(126);
        for (int fd=3;fd<maxfd;fd++) close(fd);
        if (!getuid() && (setgroups(0,NULL) || setgid(65534) || setuid(65534))) _exit(126);
        if (chdir(dir)) _exit(126);
        execl("/usr/bin/node","node","fcup.js",(char *)NULL);
        _exit(127);
    }
    close(pair[1]);
    if (pid<0) {close(pair[0]);return 0;}
    struct timeval timeout={2,0};
    setsockopt(pair[0],SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
    MUTEX_LOCK(c->event_mutex);
    c->relay_fd=pair[0];
    c->relay_pid=pid;
    struct pollfd p={pair[0],POLLIN,0};
    n=fcup_body(pair[0],c->play_url,bytes,size) && poll(&p,1,2500)>0 ?
        recv(pair[0],address,sizeof(address)-1,0) : 0;
    MUTEX_UNLOCK(c->event_mutex);
    if (n<=1 || address[n-1]!='\n') return 0;
    address[n-1]=0;
    if (strncmp(address,"http://127.0.0.1:",17)) return 0;
    c->perch_stream=c->relay_stream;
    c->direct_item=direct_queue(c,VIDEO_OPEN,address,c->relay_start);
    return c->direct_item;
}

static void fcup_receive(raop_conn_t *c, plist_t resp) {
    uint64_t id=0,status=0,size=0;
    char *src=NULL,*bytes=NULL;
    if (!resp || !PLIST_IS_DICT(resp)) return;
    plist_t rid=plist_dict_get_item(resp,"FCUP_Response_RequestID");
    plist_t code=plist_dict_get_item(resp,"FCUP_Response_StatusCode");
    plist_t url=plist_dict_get_item(resp,"FCUP_Response_URL");
    plist_t data=plist_dict_get_item(resp,"FCUP_Response_Data");
    if (rid && PLIST_IS_UINT(rid)) plist_get_uint_val(rid,&id);
    if (code && PLIST_IS_UINT(code)) plist_get_uint_val(code,&status);
    if (url && PLIST_IS_STRING(url)) plist_get_string_val(url,&src);
    MUTEX_LOCK(c->event_mutex);
    if (!id || id!=c->relay_request || !src || strcmp(src,c->relay_expected)) {
        MUTEX_UNLOCK(c->event_mutex);
        if (src) plist_mem_free(src);
        return;
    }
    plist_mem_free(src);
    c->relay_request=0;
    if (status==200 && data && PLIST_IS_DATA(data)) plist_get_data_val(data,&bytes,&size);
    if (!bytes || size>8388608) size=0;
    logger_log(c->raop->logger,LOGGER_INFO,"FCUP reply id=%llu status=%llu bytes=%llu",
               (unsigned long long)id,(unsigned long long)status,(unsigned long long)size);
    int active=c->relay_pid>0;
    int ok=!active || fcup_body(c->relay_fd,NULL,bytes,(int)size);
    MUTEX_UNLOCK(c->event_mutex);
    if (!active && size>=7 && size<=524288 && !memcmp(bytes,"#EXTM3U",7)) {
        c->fcup_done=1;
        ok=fcup_start(c,bytes,(int)size);
    }
    if (bytes) plist_mem_free(bytes);
    if (!ok) fcup_reset(c);
}
