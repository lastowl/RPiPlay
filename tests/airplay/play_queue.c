/* AirPlay 2 video queue, track choice, and the type 130 data channel. */
#include <assert.h>
#include <stdlib.h>
#include "play_queue.h"
#include "rcs_channel.h"

static plist_t item(const char *uuid) { return queue_ref(uuid); }

static void order(play_queue_t *q, const char *want) {
    char have[80] = "", one[80];
    for (int i = 0; i < q->count; i++) {
        assert(queue_uuid(q->item[i], one, sizeof(one)));
        strcat(have, one);
    }
    assert(!strcmp(have, want));
}

static void option(plist_t list, const char *kind, const char *name, const char *lang) {
    plist_t o = plist_new_dict();
    plist_dict_set_item(o, "MediaSelectionGroupMediaType", plist_new_string(kind));
    if (name) plist_dict_set_item(o, "MediaSelectionOptionsName", plist_new_string(name));
    if (lang) plist_dict_set_item(o, "MediaSelectionOptionsExtendedLanguageTag", plist_new_string(lang));
    plist_array_append_item(list, o);
}

static int types[8], seen;
static void got(void *cls, int type, int size) { (void)cls; (void)size; types[seen++] = type; }

static void queue(void) {
    play_queue_t q = {0};
    const char *names[] = {"a", "b", "c"};
    for (int i = 0; i < 3; i++) {
        plist_t p = item(names[i]);
        assert(play_queue_add(&q, i - 1, p, 10 + i));
        plist_free(p);
    }
    order(&q, "abc");
    plist_t p = item("x");
    assert(play_queue_add(&q, play_queue_find(&q, "a"), p, 20));
    assert(play_queue_add(&q, -1, p, 21));
    order(&q, "xaxbc");
    uint64_t stream = 0;
    plist_free(play_queue_take(&q, 2, &stream));
    assert(stream == 20);
    plist_free(play_queue_take(&q, 0, &stream));
    assert(stream == 21);
    order(&q, "abc");
    assert(play_queue_find(&q, "missing") == -1 && !play_queue_take(&q, 3, NULL) && !play_queue_take(&q, -1, NULL));
    while (play_queue_add(&q, -1, p, 0)) {}
    assert(q.count == PLAY_QUEUE_MAX);
    q.stay = 1;
    play_queue_clear(&q);
    assert(!q.count && !q.stay);
    plist_free(p);
}

static void playing(void) {
    video_tracks_t now;
    assert(video_tracks_read("audio=Fran%C3%A7ais&al=fr-CA&sub=%22En%22&sl=en&ai=0&si=2 HTTP/1.1", &now));
    assert(now.known && !strcmp(now.audio, "Fran\xc3\xa7" "ais") && !strcmp(now.audio_lang, "fr-CA") &&
           !strcmp(now.subtitle, "En") && !strcmp(now.subtitle_lang, "en"));
    assert(!video_tracks_read("audio=a&al=b&sub=c&sl=d&ai=1", &now) && !video_tracks_read("audio=%4", &now));
    assert(!video_tracks_read("audio=a&al=0123456789012345678901234&sub=&sl=&ai=&si=", &now) && !now.known);
    assert(!queue_numbered(&now));
    plist_t none = queue_selection(&now, NULL);
    assert(plist_array_get_size(none) == 0);
    plist_free(none);

    /* The sender chose French with its own identifier. The TV turned subtitles off. */
    plist_t chosen = plist_new_array();
    option(chosen, "soun", "French", "fr");
    option(chosen, "sbtl", "French", "fr");
    plist_dict_set_item(plist_array_get_item(chosen, 0), "id", plist_new_uint(7));
    assert(video_tracks_read("audio=French&al=fr&sub=&sl=&ai=1&si=", &now));
    char out[QUEUE_TRACKS_MAX];
    plist_t list = queue_selection(&now, chosen);
    assert(queue_tracks(list, out, sizeof(out)));
    assert(!strcmp(out, "{\"audio\":{\"name\":\"French\",\"lang\":\"fr\"},\"sub\":null}"));
    assert(plist_dict_get_item(plist_array_get_item(list, 0), "id"));
    plist_free(list);
    /* Then English was picked with the TV remote. */
    assert(video_tracks_read("audio=English&al=en&sub=English&sl=en&ai=0&si=2", &now));
    list = queue_selection(&now, chosen);
    assert(queue_tracks(list, out, sizeof(out)) && !strstr(out, "French") && strstr(out, "\"sub\":{\"name\":\"English"));
    assert(!plist_dict_get_item(plist_array_get_item(list, 0), "id"));
    uint64_t number = 9;
    plist_get_uint_val(plist_dict_get_item(plist_array_get_item(list, 1), "MediaSelectionOptionsPersistentID"), &number);
    assert(number == 2 && queue_numbered(&now));
    assert(video_tracks_read("audio=&al=&sub=&sl=", &now) && queue_numbered(&now));
    plist_t bare = queue_selection(&now, NULL);
    assert(plist_array_get_size(bare) == 1);
    plist_free(bare);
    assert(video_tracks_read("audio=English&al=en&sub=&sl=", &now) && !queue_numbered(&now));
    plist_free(list);
    plist_free(chosen);
}

static void tracks(void) {
    char out[QUEUE_TRACKS_MAX];
    plist_t list = plist_new_array();
    assert(!queue_tracks(list, out, sizeof(out)) && !queue_tracks(NULL, out, sizeof(out)));
    option(list, "vide", "Main", "en");
    assert(!queue_tracks(list, out, sizeof(out)));
    option(list, "soun", "Fran\"\\\nç", "fr");
    option(list, "sbtl", NULL, NULL);
    assert(queue_tracks(list, out, sizeof(out)));
    assert(!strcmp(out, "{\"audio\":{\"name\":\"Franç\",\"lang\":\"fr\"},\"sub\":null}"));
    char big[300];
    memset(big, 0, sizeof(big));
    for (int i = 0; i < 100; i++) memcpy(big + 2*i, "é", 2);
    option(list, "sbtl", big, big);
    option(list, "soun", big, big);
    assert(queue_tracks(list, out, sizeof(out)));
    assert(strstr(out, "éé\",\"lang\"") && !strstr(out, "\xc3\""));
    plist_free(list);
}

static void channel(void) {
    rcs_channel_t us = {0}, them = {0};
    unsigned char secret[64], wire[8192], reply[RCS_HEADER], frame[RCS_HEADER + 18];
    memset(secret, 7, sizeof(secret));
    us.cipher = malloc(RCS_BUFFER); us.plain = malloc(RCS_BUFFER);
    them.cipher = malloc(RCS_BUFFER); them.plain = malloc(RCS_BUFFER);
    assert(!rcs_channel_keys(&us, secret, 64, 18446744073709551615ULL));
    assert(!rcs_channel_keys(&them, secret, 64, 18446744073709551615ULL));
    /* the sender's keys are the other way round */
    unsigned char k[32];
    memcpy(k, them.in_key, 32); memcpy(them.in_key, them.out_key, 32); memcpy(them.out_key, k, 32);
    assert(memcmp(us.in_key, us.out_key, 32));

    /* two protobuf messages: type 15, and type 300 (two-byte varint) */
    static const char data[] = {3, 8, 15, 0, 4, 8, (char)0xac, 2, 0};
    plist_t root = plist_new_dict(), params = plist_new_dict();
    plist_dict_set_item(params, "data", plist_new_data(data, sizeof(data)));
    plist_dict_set_item(root, "params", params);
    char *bin = NULL;
    uint32_t len = 0;
    plist_to_bin(root, &bin, &len);
    plist_free(root);
    unsigned char message[1024] = {0};
    int size = RCS_HEADER + len;
    message[2] = size >> 8; message[3] = size & 255;
    memcpy(message + 4, "sync", 4); memcpy(message + 16, "comm", 4);
    for (int i = 0; i < 8; i++) message[20 + i] = i + 1;
    memcpy(message + RCS_HEADER, bin, len);
    plist_mem_free(bin);

    /* split over two frames, delivered one byte at a time */
    int n = rcs_seal(&them, message, 40, wire);
    n += rcs_seal(&them, message + 40, size - 40, wire + n);
    int state = 0;
    for (int i = 0; i < n; i++) {
        assert(!state && !rcs_feed(&us, wire + i, 1));
        state = rcs_next(&us, reply, got, NULL);
    }
    assert(state == 1 && seen == 2 && types[0] == 15 && types[1] == 300);
    assert(!rcs_next(&us, reply, got, NULL) && !us.plain_len && !us.cipher_len);
    n = rcs_seal(&us, reply, RCS_HEADER, frame);
    assert(n == RCS_HEADER + 18 && !rcs_feed(&them, frame, n));
    assert(rcs_next(&them, reply, got, NULL) == 2);         /* a reply wants none */
    assert(!memcmp(reply + 4, "rply", 4) && reply[3] == 32 && !memcmp(reply + 20, message + 20, 8));

    /* damaged data, and impossible sizes */
    n = rcs_seal(&them, message, 40, wire);
    wire[10] ^= 1;
    assert(rcs_feed(&us, wire, n) == -1);
    us.cipher_len = us.plain_len = 0;
    memset(us.plain, 0, RCS_HEADER);
    us.plain_len = RCS_HEADER;
    assert(rcs_next(&us, reply, got, NULL) == -1);
    us.plain[0] = 255;
    assert(rcs_next(&us, reply, got, NULL) == -1);
    wire[0] = wire[1] = 255;
    assert(rcs_feed(&us, wire, 2) == -1);
    free(us.cipher); free(us.plain); free(them.cipher); free(them.plain);
}

int main(void) {
    queue();
    tracks();
    playing();
    channel();
    plist_t p = queue_notification("currentItemChanged", "a", NULL);
    assert(plist_dict_get_item(p, "itemBefore") && !plist_dict_get_item(p, "itemCurrent"));
    plist_free(p);
    p = queue_notification("selectedMediaArrayChanged", "a", NULL);
    assert(plist_dict_get_item(p, "item") && !plist_dict_get_item(p, "itemBefore"));
    plist_free(p);
    p = queue_state_event("playing", "a");
    assert(plist_dict_get_item(p, "item"));
    plist_free(p);
    return 0;
}
