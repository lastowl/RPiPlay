/* A receiver whose screen is stdout: one line per display command. A line on
 * stdin gives the screen to something else, end of input stops the server. */
#include "raop.c"

static pthread_mutex_t screen = PTHREAD_MUTEX_INITIALIZER;
static video_owner_t shown;
static int photo;
static video_status_t status = {.duration = 40, .position = 3};

static void audio(void *c, raop_ntp_t *n, aac_decode_struct *d) { (void)c; (void)n; (void)d; }
static void video(void *c, raop_ntp_t *n, h264_decode_struct *d) { (void)c; (void)n; (void)d; }
static void flush(void *c) { (void)c; }

static int control(void *cls, video_control_t *cmd) {
    (void)cls;
    int ok = 1;
    pthread_mutex_lock(&screen);
    int mine = photo && shown.length == cmd->owner.length && !strcmp(shown.session, cmd->owner.session);
    if (cmd->command == VIDEO_OPEN || cmd->command == VIDEO_STATUS || cmd->command == VIDEO_TRACKS) {
        cmd->status = status;
        if (cmd->command == VIDEO_TRACKS) printf("%s\n", cmd->asset);
        fflush(stdout);
        pthread_mutex_unlock(&screen);
        return 1;
    }
    if (cmd->command == PHOTO_NEXT) ok = mine;
    if (cmd->command == PHOTO_SHOW) {
        shown = cmd->owner;
        photo = 1;
    }
    if (cmd->command == VIDEO_STOP) {
        ok = mine;
        if (mine) photo = 0;
    }
    if (ok) printf("%s %d\n", cmd->command == PHOTO_SHOW ? "first" : cmd->command == PHOTO_NEXT ? "next" : "stop",
                   cmd->jpeg_size);
    else printf("refused\n");
    fflush(stdout);
    pthread_mutex_unlock(&screen);
    return ok;
}

int main(void) {
    raop_callbacks_t cb = {.audio_process = audio, .video_process = video, .video_flush = flush, .video_control = control};
    raop_t *raop = raop_init(16, &cb);
    assert(raop);
    raop_set_log_level(raop, LOGGER_ERR);
    unsigned short port = 0;
    assert(raop_start(raop, &port) > 0);
    printf("%u\n", raop_get_airplay_port(raop));
    fflush(stdout);
    int c;
    while ((c = getchar()) != EOF) {
        pthread_mutex_lock(&screen);
        if (c == '\n') photo = 0;
        if (c == 'r') status.ready = 1;             /* video: ready, playing, paused, ended */
        if (c == '+') status.playing = 1;
        if (c == '-') status.playing = 0;
        if (c == 'e') status.ended = 1;
        pthread_mutex_unlock(&screen);
        if (c == 'p') raop->access = RAOP_ACCESS_PIN;
    }
    raop_destroy(raop);
    puts("clean");
    return 0;
}
