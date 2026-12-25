#ifndef RPIPLAY_MIRROR_PAD_H
#define RPIPLAY_MIRROR_PAD_H
#include <stdio.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

typedef struct {
    int pad_socket; /* fd + 1 so zero initialization selects normal playback */
    enum { PAD_LOCAL, PAD_RESTART, PAD_BYPASS } state;
} mirror_pad_t;

/* Optional one-session Mac encoder. Only a local root-owned Unix socket
 * can receive the clear transport. Bound writes if the encoder stalls. */
static void pad_close(mirror_pad_t *r) {
    if (r->pad_socket) close(r->pad_socket - 1);
    r->pad_socket = 0;
}

static void pad_open(mirror_pad_t *r, int hevc, int w, int h) {
    pad_close(r);
    if (r->state != PAD_LOCAL || !hevc) return;
    if (w <= 0 || h <= 0 || w > 3840 || h > 2160 || w <= h ||
        (w <= 1920 && h <= 1080) || w * 9 == h * 16) return;
    struct sockaddr_un addr = { .sun_family = AF_UNIX, .sun_path = "/tmp/rpiplay-pad.sock" };
    struct stat st;
    if (lstat(addr.sun_path, &st) || !S_ISSOCK(st.st_mode) || st.st_uid || (st.st_mode & 077)) return;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    struct timeval timeout = { 0, 30000 };
    struct { pid_t pid; uid_t uid; gid_t gid; } peer;
    socklen_t n = sizeof(peer);
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) ||
        connect(fd, (struct sockaddr *)&addr, sizeof(addr)) ||
        getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &n) || n != sizeof(peer) || peer.uid) {
        close(fd);
        return;
    }
    r->pad_socket = fd + 1;
    printf("[mirror-pad] routing %dx%d to local UHD padding helper\n", w, h);
}

static int pad_forward(mirror_pad_t *r, const unsigned char *packet, unsigned size) {
    if (r->pad_socket) {
        /* Strip the receiver's RTP header, leaving complete MPEG-TS packets. */
        if (size <= 12 || send(r->pad_socket - 1, packet + 12, size - 12, MSG_NOSIGNAL) != (ssize_t)size - 12) {
            pad_close(r);
            r->state = PAD_RESTART;
            printf("[mirror-pad] helper disconnected, restarting local playback\n");
        }
        return 1;
    }
    return r->state == PAD_RESTART;
}

#endif
