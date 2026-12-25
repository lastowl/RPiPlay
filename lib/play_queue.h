/* AirPlay 2 video queue. The names and shapes below are the ones Apple's own
 * sender and receiver use. */
#ifndef RPIPLAY_PLAY_QUEUE_H
#define RPIPLAY_PLAY_QUEUE_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <plist/plist.h>
#include "video_control.h"

enum { PLAY_QUEUE_MAX = 16, QUEUE_TRACKS_MAX = 512 };

typedef struct {
    plist_t item[PLAY_QUEUE_MAX];      /* waiting, in playing order. Owned */
    uint64_t stream[PLAY_QUEUE_MAX];
    int count;
    int stay;                          /* actionAtItemEnd: do not advance */
    int ended;                         /* the end of the current item was reported */
    char left[80];                     /* the item we moved on from by ourselves */
    plist_t chosen;                    /* the sender's last selectedMediaArray */
    const char *state;                 /* last playbackState reported */
} play_queue_t;

static int queue_uuid(plist_t item, char *out, size_t cap) {
    plist_t node = PLIST_IS_DICT(item) ? plist_dict_get_item(item, "uuid") : NULL;
    char *s = NULL;
    out[0] = 0;
    if (node && PLIST_IS_STRING(node)) plist_get_string_val(node, &s);
    if (s) {
        if (strlen(s) < cap) strcpy(out, s);
        plist_mem_free(s);
    }
    return out[0] != 0;
}

static int play_queue_find(const play_queue_t *q, const char *uuid) {
    char have[80];
    for (int i = 0; i < q->count; i++)
        if (queue_uuid(q->item[i], have, sizeof(have)) && !strcmp(have, uuid)) return i;
    return -1;
}

/* Copies item. after < 0 puts it first. Zero if the queue is full. */
static int play_queue_add(play_queue_t *q, int after, plist_t item, uint64_t stream) {
    if (q->count == PLAY_QUEUE_MAX || after >= q->count) return 0;
    int at = after + 1;
    memmove(q->item + at + 1, q->item + at, (q->count - at) * sizeof(*q->item));
    memmove(q->stream + at + 1, q->stream + at, (q->count - at) * sizeof(*q->stream));
    q->item[at] = plist_copy(item);
    q->stream[at] = stream;
    q->count++;
    return 1;
}

/* The caller frees the item. */
static plist_t play_queue_take(play_queue_t *q, int at, uint64_t *stream) {
    if (at < 0 || at >= q->count) return NULL;
    plist_t item = q->item[at];
    if (stream) *stream = q->stream[at];
    q->count--;
    memmove(q->item + at, q->item + at + 1, (q->count - at) * sizeof(*q->item));
    memmove(q->stream + at, q->stream + at + 1, (q->count - at) * sizeof(*q->stream));
    return item;
}

static void play_queue_clear(play_queue_t *q) {
    while (q->count) plist_free(play_queue_take(q, 0, NULL));
    q->stay = q->ended = 0;
    q->left[0] = 0;
    q->state = NULL;
    if (q->chosen) plist_free(q->chosen);
    q->chosen = NULL;
}

/* Printable text for a JSON string. Names come from the sender. */
static void queue_text(plist_t option, const char *key, char *out, size_t cap) {
    plist_t node = plist_dict_get_item(option, key);
    char *s = NULL;
    size_t n = 0;
    if (node && PLIST_IS_STRING(node)) plist_get_string_val(node, &s);
    for (const char *p = s; p && *p && n + 1 < cap; p++)
        if ((unsigned char)*p >= 32 && *p != '"' && *p != '\\' && *p != 127) out[n++] = *p;
    /* never end inside a UTF-8 character */
    if (s && s[0] && n + 1 == cap) while (n && ((unsigned char)out[n-1] & 0xc0) == 0x80) n--;
    if (n && (unsigned char)out[n-1] >= 0xc0) n--;
    out[n] = 0;
    if (s) plist_mem_free(s);
}

/* selectedMediaArray as {"audio":{"name","lang"},"sub":{...}|null}. A subtitle
 * entry without a language means off. Kinds that are absent are left out.
 * Zero if it names nothing we can switch. */
static int queue_tracks(plist_t list, char *out, size_t cap) {
    char part[2][200] = {"", ""};
    int n = PLIST_IS_ARRAY(list) ? (int)plist_array_get_size(list) : 0;
    for (int i = 0; i < n && i < 16; i++) {
        plist_t option = plist_array_get_item(list, i);
        char kind[8], name[65], lang[24];
        if (!PLIST_IS_DICT(option)) continue;
        queue_text(option, "MediaSelectionGroupMediaType", kind, sizeof(kind));
        if (!kind[0]) queue_text(option, "MediaSelectionOptionsMediaType", kind, sizeof(kind));
        int sub = !strcmp(kind, "sbtl") || !strcmp(kind, "clcp") || !strcmp(kind, "text");
        if (!sub && strcmp(kind, "soun")) continue;
        queue_text(option, "MediaSelectionOptionsName", name, sizeof(name));
        queue_text(option, "MediaSelectionOptionsExtendedLanguageTag", lang, sizeof(lang));
        if (name[0] || lang[0])
            snprintf(part[sub], sizeof(part[sub]), "\"%s\":{\"name\":\"%s\",\"lang\":\"%s\"}",
                     sub ? "sub" : "audio", name, lang);
        else if (sub) strcpy(part[sub], "\"sub\":null");
    }
    int size = snprintf(out, cap, "{%s%s%s}", part[0], part[0][0] && part[1][0] ? "," : "", part[1]);
    return (part[0][0] || part[1][0]) && size > 0 && (size_t)size < cap;
}

static int queue_numbered(const video_tracks_t *now) {
    return now->known && (!now->audio[0] || now->audio_id[0]) && (!now->subtitle[0] || now->subtitle_id[0]);
}

/* The answer to "which selectedMediaArray?". The sender's own entry is given
 * back when it still applies, because it holds the sender's identifiers. */
static plist_t queue_selection(const video_tracks_t *now, plist_t chosen) {
    plist_t list = plist_new_array();
    if (!now->known) return list;
    for (int sub = 0; sub < 2; sub++) {
        const char *name = sub ? now->subtitle : now->audio, *lang = sub ? now->subtitle_lang : now->audio_lang;
        plist_t entry = NULL;
        if (!sub && !name[0] && !lang[0]) continue;     /* sound inside the picture: no choice */
        int n = chosen && PLIST_IS_ARRAY(chosen) ? (int)plist_array_get_size(chosen) : 0;
        for (int i = 0; i < n && !entry; i++) {
            plist_t option = plist_array_get_item(chosen, i);
            char kind[8], a[65], b[24];
            if (!PLIST_IS_DICT(option)) continue;
            queue_text(option, "MediaSelectionGroupMediaType", kind, sizeof(kind));
            if (!kind[0]) queue_text(option, "MediaSelectionOptionsMediaType", kind, sizeof(kind));
            if (!strcmp(kind, "soun") == sub) continue;
            queue_text(option, "MediaSelectionOptionsName", a, sizeof(a));
            queue_text(option, "MediaSelectionOptionsExtendedLanguageTag", b, sizeof(b));
            if (a[0] && name[0] ? !strcmp(a, name) : !strcmp(b, lang)) entry = plist_copy(option);
        }
        if (!entry) {
            entry = plist_new_dict();
            plist_dict_set_item(entry, "MediaSelectionGroupMediaType", plist_new_string(sub ? "sbtl" : "soun"));
            if (name[0]) plist_dict_set_item(entry, "MediaSelectionOptionsName", plist_new_string(name));
            if (lang[0]) plist_dict_set_item(entry, "MediaSelectionOptionsExtendedLanguageTag", plist_new_string(lang));
            /* The only part an Apple sender matches on. */
            const char *id = sub ? now->subtitle_id : now->audio_id;
            if (id[0]) plist_dict_set_item(entry, "MediaSelectionOptionsPersistentID", plist_new_uint(strtoul(id, NULL, 10)));
        }
        plist_array_append_item(list, entry);
    }
    return list;
}

static plist_t queue_ref(const char *uuid) {
    plist_t item = plist_new_dict();
    plist_dict_set_item(item, "uuid", plist_new_string(uuid));
    return item;
}

/* name: itemPlayedToEnd or selectedMediaArrayChanged (before), or
 * currentItemChanged (before and current). */
static plist_t queue_notification(const char *name, const char *before, const char *current) {
    plist_t root = plist_new_dict();
    plist_dict_set_item(root, "type", plist_new_string("notification"));
    plist_dict_set_item(root, "name", plist_new_string(name));
    if (strcmp(name, "currentItemChanged")) {
        plist_dict_set_item(root, "item", queue_ref(before));
        return root;
    }
    if (before && *before) plist_dict_set_item(root, "itemBefore", queue_ref(before));
    if (current && *current) plist_dict_set_item(root, "itemCurrent", queue_ref(current));
    return root;
}

static plist_t queue_state_event(const char *state, const char *uuid) {
    plist_t root = plist_new_dict(), params = plist_new_dict();
    plist_dict_set_item(root, "type", plist_new_string("playbackState"));
    plist_dict_set_item(root, "name", plist_new_string(state));
    plist_dict_set_item(root, "item", queue_ref(uuid));
    plist_dict_set_item(params, "item", queue_ref(uuid));
    plist_dict_set_item(root, "params", params);
    return root;
}
#endif
