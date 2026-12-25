/* Optional AirTunes destination managed by the integrated root beta. */
#pragma once
#include <sys/prctl.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <grp.h>
#include <unistd.h>
#include <signal.h>
#include <string.h>
#include <errno.h>
#include <stdlib.h>
#include <string>

static pid_t classic_pid = -1;

static bool classic_allowed(const char *enabled, const char *mode, const char *access,
                            const char *profile, uid_t uid) {
    return uid == 0 && enabled && !strcmp(enabled, "1") &&
           mode && (!strcmp(mode, "ap1") || !strcmp(mode, "hybrid")) &&
           access && !strcmp(access, "open") &&
           profile && !strcmp(profile, "mirror");
}

static std::string classic_label(const std::string &name) {
    // Leave 13 bytes for the RAOP prefix and 6 for " Music".
    size_t n = name.size() < 44 ? name.size() : 44;
    while (n && n < name.size() && (name[n] & 0xc0) == 0x80) --n;
    return (n ? name.substr(0, n) : "LG TV") + " Music";
}

static void classic_start(const std::string &name) {
    if (!classic_allowed(getenv("RPIPLAY_CLASSIC_MUSIC"), getenv("RPIPLAY_MODE"),
                         getenv("RPIPLAY_ACCESS"), getenv("RPIPLAY_PROFILE"), geteuid()))
        return;
    char path[1024];
    ssize_t n = readlink("/proc/self/exe", path, sizeof(path)-1);
    if (n <= 0 || (size_t)n >= sizeof(path)-1) return;
    path[n] = 0;
    char *slash = strrchr(path, '/');
    if (!slash) return;
    *slash = 0;
    std::string folder = std::string(path) + "/classic";
    std::string label = classic_label(name);
    const char *args[] = {"shairport-sync", "-c", "./classic.conf", "-a", label.c_str(), NULL};
    const char *env[] = {"PATH=/usr/bin:/bin", "LD_LIBRARY_PATH=.",
                         "PULSE_SERVER=unix:/var/run/pulse/native", NULL};
    const char *dir = folder.c_str();
    struct rlimit lim;
    if (getrlimit(RLIMIT_NOFILE, &lim) || lim.rlim_cur > 1048576) return;
    pid_t parent = getpid();
    classic_pid = fork();
    if (classic_pid < 0) { LOGE("Classic Music launch failed"); return; }
    if (classic_pid) return;
    // No inherited network listeners, pairing paths, environment or privileges.
    for (int i = 3; i < (int)lim.rlim_cur; ++i) close(i);
    if (setgroups(0, NULL) || setgid(99) || setuid(99) ||
        prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent || chdir(dir))
        _exit(126);
    execve("./shairport-sync", (char *const *)args, (char *const *)env);
    _exit(127);
}

static void classic_check() {
    if (classic_pid > 0 && waitpid(classic_pid, NULL, WNOHANG) == classic_pid) {
        classic_pid = -1;
        LOGE("Classic Music stopped. The main AirPlay receiver remains active.");
    }
}

static void classic_stop() {
    if (classic_pid <= 0) return;
    kill(classic_pid, SIGTERM);
    for (int i = 0; i < 20; ++i) {
        pid_t p = waitpid(classic_pid, NULL, WNOHANG);
        if (p == classic_pid || (p < 0 && errno == ECHILD)) {
            classic_pid = -1;
            return;
        }
        usleep(50000);
    }
    if (waitpid(classic_pid, NULL, WNOHANG) == 0) {
        kill(classic_pid, SIGKILL);
        while (waitpid(classic_pid, NULL, 0) < 0 && errno == EINTR) {}
    }
    classic_pid = -1;
}
