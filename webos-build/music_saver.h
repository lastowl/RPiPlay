/* webOS 2.x has no browser wake lock. Keep a private tvpower subscription
 * only while the visible Now Playing page is polling a playing session.
 * No renderer pointers survive detach. The lease also covers a crashed UI. */
#include <sys/prctl.h>

#define TV_POWER "luna://com.webos.service.tvpower/power/"
static pthread_mutex_t saver_lock = PTHREAD_MUTEX_INITIALIZER;
static long long saver_until, saver_retry;
static int saver_running;

static int saver_active(void) {
    pthread_mutex_lock(&saver_lock);
    int active = now_ms() < saver_until;
    pthread_mutex_unlock(&saver_lock);
    return active;
}

static const char *saver_field(const char *line, const char *key) {
    const char *p = strstr(line, key);
    if (!p) return "";
    p += strlen(key);
    p += strspn(p, " \t");
    if (*p++ != ':') return "";
    return p + strspn(p, " \t");
}

static int saver_event(const char *line) {
    if (strncmp(saver_field(line,"\"returnValue\""), "true", 4)) return 0;
    if (!strncmp(saver_field(line,"\"subscribed\""), "true", 4))
        fprintf(stderr, "[music-saver] subscribed\n");
    if (strncmp(saver_field(line,"\"state\""), "\"Active\"", 8)) return 1;

    /* Only copy decimal digits into the shell-backed bus call. */
    const char *p = saver_field(line,"\"timestamp\"");
    int quoted = *p == '"';
    p += quoted;
    size_t n = strspn(p, "0123456789");
    if (!n || n > 20 || (quoted && p[n] != '"')) return 1;
    const char *end = p+n+quoted;
    end += strspn(end, " \t");
    if ((*end != ',' && *end != '}') || !saver_active()) return 1;
    char body[160], reply[256];
    snprintf(body, sizeof(body), "{\"clientName\":\"" APP_ID "\",\"ack\":false,\"timestamp\":\"%.*s\"}", (int)n,p);
    int ok = webos_bus_call(TV_POWER "responseScreenSaverRequest", body, reply, sizeof(reply), 1000);
    fprintf(stderr, "[music-saver] veto %s\n",
            ok && !strncmp(saver_field(reply,"\"returnValue\""),"true",4) ? "acknowledged" : "failed");
    return 1;
}

static void *saver_worker(void *unused) {
    (void)unused;
    int fd[2];
    int failed = 1;
    if (pipe(fd)) goto done;
    fcntl(fd[0], F_SETFD, FD_CLOEXEC);
    fcntl(fd[1], F_SETFD, FD_CLOEXEC);
    long limit = sysconf(_SC_OPEN_MAX);
    if (limit < 0) limit = 1024;
    pid_t parent = getpid(), child = fork();
    if (!child) {
        if (prctl(PR_SET_PDEATHSIG,SIGTERM) || getppid() != parent ||
            dup2(fd[1],STDOUT_FILENO) < 0) _exit(1);
        int input = open("/dev/null",O_RDONLY);
        if (input < 0 || dup2(input,STDIN_FILENO) < 0) _exit(3);
        for (long i = 3; i < limit; ++i) close(i);
        execl("/usr/bin/luna-send", "luna-send", "-n", "1000000",
              TV_POWER "registerScreenSaverRequest",
              "{\"subscribe\":true,\"clientName\":\"" APP_ID "\"}", (char *)NULL);
        _exit(2);
    }
    close(fd[1]);
    if (child < 0) { close(fd[0]); goto done; }
    struct pollfd watch = {fd[0], POLLIN, 0};
    char buf[1024];
    size_t used = 0;
    while (used < sizeof(buf)-1) {
        if (!saver_active()) { failed = 0; break; }
        int rc = poll(&watch,1,200);
        if (!rc || (rc < 0 && errno == EINTR)) continue;
        if (rc < 0 || !(watch.revents & POLLIN)) break;
        ssize_t n = read(fd[0],buf+used,sizeof(buf)-1-used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        used += n;
        buf[used] = 0;
        char *line = buf, *next;
        while ((next = strchr(line,'\n'))) {
            *next++ = 0;
            if (!saver_event(line)) goto stop;
            line = next;
        }
        used -= line-buf;
        memmove(buf,line,used);
    }
stop:
    close(fd[0]);
    kill(child,SIGTERM);
    while (waitpid(child,NULL,0) < 0 && errno == EINTR) {}
done:
    pthread_mutex_lock(&saver_lock);
    saver_running = 0;
    if (failed) saver_retry = now_ms()+30000;
    pthread_mutex_unlock(&saver_lock);
    fprintf(stderr,"[music-saver] released\n");
    return NULL;
}

static void music_saver_update(int playing) {
    if (getuid() != 0) return;
    pthread_mutex_lock(&saver_lock);
    saver_until = playing ? now_ms()+2500 : 0;
    if (playing && !saver_running && now_ms() >= saver_retry) {
        pthread_t thread;
        if (!pthread_create(&thread,NULL,saver_worker,NULL)) {
            saver_running = 1;
            pthread_detach(thread);
        }
    }
    pthread_mutex_unlock(&saver_lock);
}
