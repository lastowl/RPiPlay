#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "music_status.h"

#define TOKEN "00000000000000000000000000000000"
#define GET_FIRST "GET /music/" TOKEN " HTTP/1.1\r\nHost: localhost\r\n\r\n"
#define GET_NEXT "GET /music/ff000000000000000000000000000000 HTTP/1.0\r\n\r\n"

static void print_reply(const music_status_t *s, const char *request) {
    char body[MUSIC_JSON_CAPACITY];
    int n = music_status_reply(s, 1, request, body);
    assert(n > 0 && (size_t)n < MUSIC_JSON_CAPACITY && n == (int)strlen(body));
    puts(body);
}

int main(void) {
    music_status_t s = {0};
    int first, next;
    unsigned char random[16] = {0};
    char body[MUSIC_JSON_CAPACITY];
    assert(!music_status_reply(&s, 1, GET_FIRST, body));
    music_status_begin(&s, &first, random);
    const char *pause = "POST /music/" TOKEN "/control/pause HTTP/1.1\r\n\r\n";
    assert(music_key_request(&s,1,pause)==MUSIC_PAUSE);
    assert(music_key_request(&s,1,"POST /music/" TOKEN "/control/play HTTP/1.0\r\n")==MUSIC_PLAY);
    assert(music_key_request(&s,1,"POST /music/" TOKEN "/control/skip-back HTTP/1.1\r\n")==MUSIC_SKIP_BACK);
    assert(music_key_request(&s,1,"POST /music/" TOKEN "/control/skip-forward HTTP/1.1\r\n")==MUSIC_SKIP_FORWARD);
    assert(music_key_request(&s,0,pause)==MUSIC_NONE);
    assert(music_key_request(&s,1,"GET /music/" TOKEN "/control/pause HTTP/1.1\r\n")==MUSIC_NONE);
    assert(music_key_request(&s,1,"POST /music/" TOKEN "/control/pause?bad HTTP/1.1\r\n")==MUSIC_NONE);
    assert(music_key_request(&s,1,"POST /music/" TOKEN "/control/reset HTTP/1.1\r\n")==MUSIC_NONE);
    assert(music_key_request(&s,1,"POST /music/00")==MUSIC_NONE);
    s.controls = 1;
    assert(music_status_reply(&s,1,GET_FIRST,body) && strstr(body,"\"controls\":true"));
    s.controls = 0;
    assert(!music_status_reply(&s, 0, GET_FIRST, body));
    assert(!music_status_reply(&s, 1, "POST /music/" TOKEN " HTTP/1.1\r\n", body));
    assert(!music_status_reply(&s, 1, "GET /music/00", body));
    assert(!music_status_reply(&s, 1, "GET /music/" TOKEN "0 HTTP/1.1\r\n", body));
    assert(!music_status_reply(&s, 1, "GET /music/" TOKEN "? HTTP/1.1\r\n", body));
    const char *art = "GET /music/" TOKEN "/art/42 HTTP/1.1\r\n";
    assert(music_art_request(&s,1,art)==42);
    assert(!music_art_request(&s,0,art));
    assert(!music_art_request(&s,1,GET_FIRST));
    assert(!music_art_request(&s,1,"GET /music/" TOKEN "/art/4294967296 HTTP/1.1\r\n"));
    assert(!music_art_request(&s,1,"GET /music/" TOKEN "/art/42x HTTP/1.1\r\n"));
    s.artwork_version=42; s.estimated=1;
    assert(music_status_reply(&s,1,GET_FIRST,body) && strstr(body,"\"artworkVersion\":42") && strstr(body,"\"estimated\":true"));
    s.artwork_version=0; s.estimated=0;
    print_reply(&s, GET_FIRST);
    audio_metadata_t track = {
        .title = "a\"b\\c", .artist = "音楽\n\t\1", .album = "🪩",
        .duration_ms = UINT32_MAX,
        .fields = AUDIO_METADATA_TITLE | AUDIO_METADATA_ARTIST |
                  AUDIO_METADATA_ALBUM | AUDIO_METADATA_DURATION
    };
    music_status_update(&s, &first, &track, 1, 0);
    print_reply(&s, GET_FIRST);
    music_status_update(&s, &first, NULL, 0, 1234);
    print_reply(&s, GET_FIRST);
    random[0] = 255;
    music_status_begin(&s, &next, random);
    assert(music_key_request(&s,1,pause)==MUSIC_NONE);
    music_status_update(&s, &first, &track, 1, 0);
    assert(!music_status_end(&s, &first));
    assert(!music_status_reply(&s, 1, GET_FIRST, body));
    print_reply(&s, GET_NEXT);
    memset(track.title, 1, sizeof(track.title)-1);
    memset(track.artist, 1, sizeof(track.artist)-1);
    memset(track.album, 1, sizeof(track.album)-1);
    music_status_update(&s, &next, &track, 1, INT32_MAX);
    print_reply(&s, GET_NEXT);
    track.fields = AUDIO_METADATA_DURATION;
    track.duration_ms = 0;
    music_status_update(&s, &next, &track, 1, -1);
    print_reply(&s, GET_NEXT);
    assert(music_status_end(&s, &next));
    assert(!music_status_reply(&s, 1, GET_NEXT, body));
    return 0;
}
