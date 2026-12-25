/* Direct URL video control. Included by raop_handlers.h. */
#include <math.h>

static int video_number(const char *s, double *value) {
    char *end;
    *value = strtod(s, &end);
    return end != s && !*end && isfinite(*value) && *value >= 0 && *value < 1e9;
}

static int video_open_request(http_request_t *request, video_control_t *cmd, char **url) {
    int len = 0;
    const char *data = http_request_get_data(request, &len);
    const char *type = http_request_get_header(request, "Content-Type");
    if (!data || len <= 0 || !type) return 0;
    if (strstr(type, "plist")) {
        plist_t root = NULL;
        plist_from_bin(data, len, &root);
        if (!root) return 0;
        plist_t loc = plist_dict_get_item(root, "Content-Location");
        if (loc && PLIST_IS_STRING(loc)) plist_get_string_val(loc, url);
        plist_t start = plist_dict_get_item(root, "Start-Position-Seconds");
        if (!start) {
            cmd->fractional = 1;
            start = plist_dict_get_item(root, "Start-Position");
        }
        if (start && PLIST_IS_REAL(start)) plist_get_real_val(start, &cmd->value);
        else if (start && plist_get_node_type(start) == PLIST_UINT) {
            uint64_t n;
            plist_get_uint_val(start, &n);
            cmd->value = n;
        } else if (start) cmd->value = -1;
        plist_free(root);
    } else if (strstr(type, "text/parameters")) {
        if (len > 16384 || memchr(data, 0, len)) return 0;
        char *copy = strndup(data, len), *next = NULL;
        if (!copy) return 0;
        for (char *line = strtok_r(copy, "\r\n", &next); line; line = strtok_r(NULL, "\r\n", &next)) {
            char *v = strchr(line, ':');
            if (!v) continue;
            *v++ = 0;
            v += strspn(v, " \t");
            if (!strcasecmp(line, "Content-Location") && !*url) *url = strdup(v);
            if (!strcasecmp(line, "Start-Position") || !strcasecmp(line, "Start-Position-Seconds")) {
                cmd->fractional = !strcasecmp(line, "Start-Position");
                if (!video_number(v, &cmd->value)) { free(copy); return 0; }
            }
        }
        free(copy);
    }
    cmd->url = *url;
    return *url && (!strncmp(*url, "http://", 7) || !strncmp(*url, "https://", 8)) &&
        strlen(*url) < 1024 && !strpbrk(*url, "\r\n\"\\ ") &&
        isfinite(cmd->value) && cmd->value >= 0 && cmd->value < 1e9 &&
        (!cmd->fractional || cmd->value <= 1);
}

static plist_t video_range(double length) {
    plist_t ranges = plist_new_array();
    if (length > 0) {
        plist_t range = plist_new_dict();
        plist_dict_set_item(range, "start", plist_new_real(0));
        plist_dict_set_item(range, "duration", plist_new_real(length));
        plist_array_append_item(ranges, range);
    }
    return ranges;
}

#define SET_TRACKS "/setProperty?selectedMediaArray"

static int video_path(const char *url) {
    return !strcmp(url, "/slideshow-features") || !strcmp(url, "/slideshows/1") ||
        !strcmp(url, "/reverse") || !strcmp(url, "/photo") || !strcmp(url, "/play") || !strcmp(url, "/playback-info") ||
        !strcmp(url, "/stop") || !strcmp(url, "/scrub") ||
        !strncmp(url, "/scrub?", 7) || !strncmp(url, "/rate?", 6) || !strcmp(url, SET_TRACKS);
}

/* Bound the decoded surface as well as the compressed upload. Only
 * baseline and progressive JPEGs are handled by this player. */
static int photo_dimensions_ok(const unsigned char *p, int size) {
    if (size < 12 || p[0] != 255 || p[1] != 216 ||
        p[size-2] != 255 || p[size-1] != 217) return 0;
    int i = 2;
    while (i+4 <= size && p[i++] == 255) {
        while (i < size && p[i] == 255) i++;
        if (i+3 > size) return 0;
        int marker = p[i++];
        int len = p[i]*256 + p[i+1];
        if (len < 2 || len > size-i) return 0;
        if (marker == 192 || marker == 194) {
            if (len < 11 || p[i+2] != 8) return 0;
            unsigned h = p[i+3]*256 + p[i+4], w = p[i+5]*256 + p[i+6];
            return w && h && w <= 8192 && h <= 8192 && w*h <= 16000000;
        }
        if (marker == 218 || marker == 217) return 0;
        i += len;
    }
    return 0;
}

/* Slideshow pictures come from the sender's own connections. */
static int show_slide(void *cls, const video_owner_t *owner, int first, const char *jpeg, int size) {
    raop_t *raop = cls;
    video_control_t cmd = {.command = first ? PHOTO_SHOW : PHOTO_NEXT, .owner = *owner,
                           .jpeg = jpeg, .jpeg_size = size};
    return raop->callbacks.video_control &&
        photo_dimensions_ok((const unsigned char *)jpeg, size) &&
        raop->callbacks.video_control(raop->callbacks.cls, &cmd);
}

/* Remember who owns the screen. The sender's connections may close while
 * its video or picture stays. */
static void screen_taken(raop_conn_t *conn, const video_owner_t *owner, const char *category) {
    conn->raop->screen = conn->sender;
    conn->raop->screen.owner = *owner;
    conn->raop->screen_category = category;
}

/* PUT /slideshows/1: {settings: {slideDuration, theme}, state}. The theme's
 * transition is not drawn. Zero if the body makes no sense. */
static int slideshow_request(raop_conn_t *conn, http_request_t *request, const video_owner_t *owner) {
    int size = 0, ok = 0;
    const char *data = http_request_get_data(request, &size);
    plist_t root = NULL;
    if (data && size > 8 && !memcmp(data, "bplist00", 8)) plist_from_bin(data, size, &root);
    else if (data && size > 0) plist_from_xml(data, size, &root);
    if (PLIST_IS_DICT(root)) {
        plist_t state = plist_dict_get_item(root, "state");
        plist_t settings = plist_dict_get_item(root, "settings");
        plist_t pace = PLIST_IS_DICT(settings) ? plist_dict_get_item(settings, "slideDuration") : NULL;
        char *text = NULL;
        double seconds = 3;
        if (pace && PLIST_IS_UINT(pace)) {
            uint64_t n = 0;
            plist_get_uint_val(pace, &n);
            seconds = n > 3600 ? 3600 : (double)n;
        } else if (pace && PLIST_IS_REAL(pace)) plist_get_real_val(pace, &seconds);
        if (!(seconds >= 1)) seconds = 1;
        if (seconds > 3600) seconds = 3600;
        if (state && PLIST_IS_STRING(state)) plist_get_string_val(state, &text);
        if (text && !strcmp(text, "playing") && conn->raop->callbacks.video_control) {
            conn_takeover(conn);
            ok = !slideshow_play(conn->raop->slideshow, owner, seconds);
            if (ok) screen_taken(conn, owner, "slideshow");
        } else if (text && !strcmp(text, "stopped")) {
            slideshow_stop(conn->raop->slideshow, owner);
            ok = 1;
        }
        if (text) plist_mem_free(text);
    }
    if (root) plist_free(root);
    return ok;
}

/* The sender asks for the status about once a second. Report changes over its
 * event connection, if it opened one. */
static void video_event(raop_conn_t *conn, const video_owner_t *owner, const video_status_t *v) {
    const char *state = v->ended ? "stopped" : !v->ready ? "loading" : v->playing ? "playing" : "paused";
    if (state == conn->video_state) return;
    conn->video_state = state;
    if (slideshow_video_event(conn->raop->slideshow, owner, state, v->ended ? "ended" : NULL))
        logger_log(conn->raop->logger, LOGGER_INFO, "[video] event %s", state);
}

static void raop_handler_play(raop_conn_t *conn, http_request_t *request,
                              http_response_t *response, char **body, int *len) {
    const char *protocol = http_request_get_header(request, "CSeq") ? "RTSP/1.0" : "HTTP/1.1";
    const char *sid = http_request_get_header(request, "X-Apple-Session-ID");
    const char *url = http_request_get_url(request);
    const char *method = http_request_get_method(request);
    int post = !strcmp(method, "POST");
    video_control_t cmd = {0};
    char *location = NULL, tracks[QUEUE_TRACKS_MAX];
    if (conn->raop->access != RAOP_ACCESS_OPEN && !conn->authenticated) {
        http_response_set_status(response, protocol, 470, "Connection Authorization Required");
        return;
    }
    if (conn->remotelen != 4 && conn->remotelen != 16) goto invalid;
    cmd.owner.length = conn->remotelen;
    memcpy(cmd.owner.peer, conn->remote, conn->remotelen);
    if (sid) {
        if (strlen(sid) >= sizeof(cmd.owner.session)) goto invalid;
        strcpy(cmd.owner.session, sid);
    }
    if (post && !strcmp(url, "/reverse")) {
        const char *purpose = http_request_get_header(request, "X-Apple-Purpose");
        const char *upgrade = http_request_get_header(request, "Upgrade");
        if (conn->hap_active || !upgrade || strcmp(upgrade, "PTTH/1.0") || !purpose) goto invalid;
        int assets = !strcmp(purpose, "slideshow");
        if (!assets && strcmp(purpose, "event")) goto invalid;
        conn->reverse_link = assets ? SLIDESHOW_ASSETS + 1 : SLIDESHOW_EVENTS + 1;
        conn->reverse_owner = cmd.owner;
        http_response_set_status(response, protocol, 101, "Switching Protocols");
        http_response_add_header(response, "Upgrade", "PTTH/1.0");
        http_response_add_header(response, "Connection", "Upgrade");
        return;
    }
    if (!strcmp(method, "GET") && !strcmp(url, "/slideshow-features")) {
        plist_t root = plist_new_dict(), themes = plist_new_array(), theme = plist_new_dict();
        plist_dict_set_item(theme, "key", plist_new_string("Classic"));
        plist_dict_set_item(theme, "name", plist_new_string("Classic"));
        plist_array_append_item(themes, theme);
        plist_dict_set_item(root, "themes", themes);
        http_response_add_header(response, "Content-Type", "text/x-apple-plist+xml");
        plist_to_xml(root, body, (uint32_t *)len);
        plist_free(root);
        return;
    }
    if (!strcmp(method, "PUT") && !strcmp(url, "/slideshows/1")) {
        if (!slideshow_request(conn, request, &cmd.owner)) goto invalid;
        plist_t root = plist_new_dict();
        http_response_add_header(response, "Content-Type", "text/x-apple-plist+xml");
        plist_to_xml(root, body, (uint32_t *)len);
        plist_free(root);
        return;
    }
    if (!strcmp(method, "PUT") && !strcmp(url, SET_TRACKS)) {
        int size = 0;
        const char *data = http_request_get_data(request, &size);
        plist_t root = NULL;
        if (data && size > 8 && !memcmp(data, "bplist00", 8)) plist_from_bin(data, size, &root);
        cmd.command = VIDEO_TRACKS;
        cmd.asset = tracks;
        /* Anything we cannot switch is acknowledged, as before. */
        if (PLIST_IS_DICT(root) && conn->raop->callbacks.video_control &&
            queue_tracks(plist_dict_get_item(root, "value"), tracks, sizeof(tracks)) &&
            conn->raop->callbacks.video_control(conn->raop->callbacks.cls, &cmd))
            logger_log(conn->raop->logger, LOGGER_INFO, "[video] tracks %s", tracks);
        if (root) plist_free(root);
        return;
    }
    if (!strcmp(method,"PUT") && !strcmp(url,"/photo")) {
        const char *action = http_request_get_header(request,"X-Apple-AssetAction");
        cmd.asset = http_request_get_header(request,"X-Apple-AssetKey");
        if (!action) cmd.command = PHOTO_SHOW;
        else if (!strcmp(action,"cacheOnly")) cmd.command = PHOTO_CACHE;
        else if (!strcmp(action,"displayCached")) cmd.command = PHOTO_CACHED;
        else goto invalid;
        if (action && (!cmd.asset || !*cmd.asset || strlen(cmd.asset) >= 128)) goto invalid;
        cmd.jpeg = http_request_get_data(request,&cmd.jpeg_size);
        if (cmd.command == PHOTO_CACHED) {
            if (cmd.jpeg_size) goto invalid;
        } else if (!photo_dimensions_ok((const unsigned char *)cmd.jpeg,cmd.jpeg_size)) {
            http_response_set_status(response,protocol,415,"Unsupported Media Type");
            return;
        }
    } else if (post && !strcmp(url, "/play")) {
        cmd.command = VIDEO_OPEN;
        if (!video_open_request(request, &cmd, &location)) goto invalid;
    } else if (post && !strncmp(url, "/rate?value=", 12)) {
        cmd.command = VIDEO_RATE;
        if (!video_number(url+12, &cmd.value) || (cmd.value != 0 && cmd.value != 1)) goto invalid;
    } else if (post && !strncmp(url, "/scrub?position=", 16)) {
        cmd.command = VIDEO_SEEK;
        if (!video_number(url+16, &cmd.value)) goto invalid;
    } else if (post && !strcmp(url, "/stop")) cmd.command = VIDEO_STOP;
    else if (!strcmp(method, "GET") && (!strcmp(url, "/playback-info") || !strcmp(url, "/scrub")))
        cmd.command = VIDEO_STATUS;
    else goto invalid;

    if (cmd.command == VIDEO_STOP) slideshow_stop(conn->raop->slideshow, &cmd.owner);
    raop_callbacks_t *cb = &conn->raop->callbacks;
    const char *category = cmd.command == VIDEO_OPEN ? "video" :
        cmd.command == PHOTO_SHOW || cmd.command == PHOTO_CACHED ? "photo" : NULL;
    if (category && cmd.command != PHOTO_CACHED &&
        (cb->video_control || (cmd.command == VIDEO_OPEN && cb->video_play_url)))
        conn_takeover(conn);
    if (!cb->video_control && cmd.command == VIDEO_OPEN && cb->video_play_url)
        cb->video_play_url(cb->cls, location, cmd.value);
    /* Only asking tells whether a cached picture exists. A takeover then
     * clears the screen, so ask again. */
    else if (!cb->video_control || !cb->video_control(cb->cls, &cmd) ||
             (cmd.command == PHOTO_CACHED && conn_takeover(conn) && !cb->video_control(cb->cls, &cmd))) {
        if (cmd.command == PHOTO_CACHED)
            http_response_set_status(response, protocol, 412, "Precondition Failed");
        else if (cmd.command == PHOTO_CACHE || cmd.command == PHOTO_SHOW)
            http_response_set_status(response, protocol, 503, "Photo Unavailable");
        else http_response_set_status(response, protocol, 404, "No Playback Session");
    }
    else if (cmd.command == VIDEO_STATUS) {
        video_status_t v = cmd.status;
        video_event(conn, &cmd.owner, &v);
        if (!strcmp(url, "/scrub")) {
            http_response_add_header(response, "Content-Type", "text/parameters");
            *body = malloc(128);
            if (*body) *len = snprintf(*body, 128, "duration: %.6f\r\nposition: %.6f\r\n",
                                       v.duration, v.position);
        } else {
            plist_t info = plist_new_dict();
            plist_dict_set_item(info, "duration", plist_new_real(v.duration));
            plist_dict_set_item(info, "position", plist_new_real(v.position));
            plist_dict_set_item(info, "rate", plist_new_real(v.playing ? 1 : 0));
            plist_dict_set_item(info, "readyToPlay", plist_new_bool(v.ready));
            plist_dict_set_item(info, "playbackBufferEmpty", plist_new_bool(!v.ready));
            plist_dict_set_item(info, "playbackLikelyToKeepUp", plist_new_bool(v.ready));
            plist_dict_set_item(info, "loadedTimeRanges", video_range(v.buffered));
            plist_dict_set_item(info, "seekableTimeRanges", video_range(v.duration));
            http_response_add_header(response, "Content-Type", "text/x-apple-plist+xml");
            plist_to_xml(info, body, (uint32_t *)len);
            plist_free(info);
        }
    }
    else if (cmd.command == VIDEO_STOP) {
        conn->raop->screen_category = NULL;
        conn->video_state = NULL;
    }
    else if (category) {
        screen_taken(conn, &cmd.owner, category);
        conn->video_state = NULL;
    }
    if (location) plist_mem_free(location);
    return;
invalid:
    if (location) plist_mem_free(location);
    http_response_set_status(response, protocol, 400, "Bad Request");
}
