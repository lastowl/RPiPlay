#ifndef RPIPLAY_MUSIC_COMMAND_H
#define RPIPLAY_MUSIC_COMMAND_H

#include "music_remote.h"
#include <plist/plist.h>
#include <openssl/rand.h>
#include <stdio.h>

/* Capture the sender's group once, before the event listener starts. */
static inline int music_remote_group(music_remote_t *r, plist_t setup) {
    plist_t node = plist_dict_get_item(setup, "groupUUID");
    if (!node || !PLIST_IS_STRING(node)) return 0;
    uint64_t len = 0;
    const char *s = plist_get_string_ptr(node, &len);
    if (!s || len != 36) return 0;
    for (unsigned i = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-') return 0;
        } else if (!s[i] || !strchr("0123456789abcdefABCDEF", s[i])) return 0;
    }
    memcpy(r->group, s, 36);
    r->group[36] = 0;
    return 1;
}

/* NSKeyedArchiver representation of an array containing only this session's
 * group. The outer command carries the archive as binary data. */
static inline plist_t music_destination(const char *group) {
    plist_t archive = plist_new_dict(), top = plist_new_dict(), objects = plist_new_array();
    plist_t array = plist_new_dict(), refs = plist_new_array(), type = plist_new_dict();
    plist_t classes = plist_new_array();
    plist_dict_set_item(archive, "$archiver", plist_new_string("NSKeyedArchiver"));
    plist_dict_set_item(archive, "$version", plist_new_uint(100000));
    plist_dict_set_item(archive, "$top", top);
    plist_dict_set_item(top, "root", plist_new_uid(1));
    plist_dict_set_item(archive, "$objects", objects);
    plist_array_append_item(objects, plist_new_string("$null"));
    plist_array_append_item(objects, array);
    plist_array_append_item(objects, plist_new_string(group));
    plist_array_append_item(objects, type);
    plist_dict_set_item(array, "$class", plist_new_uid(3));
    plist_dict_set_item(array, "NS.objects", refs);
    plist_array_append_item(refs, plist_new_uid(2));
    plist_dict_set_item(type, "$classname", plist_new_string("NSMutableArray"));
    plist_dict_set_item(type, "$classes", classes);
    plist_array_append_item(classes, plist_new_string("NSMutableArray"));
    plist_array_append_item(classes, plist_new_string("NSArray"));
    plist_array_append_item(classes, plist_new_string("NSObject"));
    char *buf = NULL;
    uint32_t len = 0;
    plist_to_bin(archive, &buf, &len);
    plist_free(archive);
    if (!buf) return NULL;
    plist_t data = plist_new_data(buf, len);
    plist_mem_free(buf);
    return data;
}

/* Takes ownership of root. The event connection adds its own framing. */
static inline int music_command_frame(char *out, size_t cap, plist_t root) {
    char *payload = NULL;
    uint32_t len = 0;
    plist_to_bin(root, &payload, &len);
    plist_free(root);
    if (!payload) return -1;
    int n = snprintf(out, cap, "POST /command RTSP/1.0\r\nContent-Length: %u\r\n"
                     "Content-Type: application/x-apple-binary-plist\r\n\r\n", len);
    if (n <= 0 || (size_t)n + len > cap) n = -1;
    else {
        memcpy(out+n, payload, len);
        n += len;
    }
    plist_mem_free(payload);
    return n;
}

/* Ask a mirroring sender for a full picture, as Apple's own receiver does. */
static inline int mirror_key_command(char *out, size_t cap) {
    plist_t root = plist_new_dict();
    plist_dict_set_item(root, "type", plist_new_string("forceKeyFrame"));
    return music_command_frame(out, cap, root);
}

/* Take ownership of the plist, as Apple's own receiver sends them: the new
 * display list, and the complete /info reply. */
static inline int mirror_display_command(char *out, size_t cap, plist_t displays) {
    plist_t root = plist_new_dict();
    plist_dict_set_item(root, "type", plist_new_string("updateDisplayInfo"));
    plist_dict_set_item(root, "displays", displays);
    return music_command_frame(out, cap, root);
}

static inline int music_info_command(char *out, size_t cap, plist_t info) {
    plist_t root = plist_new_dict();
    plist_dict_set_item(root, "type", plist_new_string("updateInfo"));
    plist_dict_set_item(root, "value", info);
    return music_command_frame(out, cap, root);
}

/* The receiver's volume changed. As Apple's own receiver sends it: command
 * 'dvlc', a slider position from 0 to 1 (30 dB, linear) and a mute flag, both
 * at the top level and under params. A mute also moves the slider to zero, for
 * senders that ignore the flag. */
static inline int music_volume_command(char *out, size_t cap, float db) {
    int muted = !(db > -30.0f);
    double slider = muted ? 0 : db >= 0 ? 1 : (db + 30.0) / 30.0;
    plist_t root = plist_new_dict(), params = plist_new_dict();
    plist_dict_set_item(root, "type", plist_new_string("sendMediaRemoteCommand"));
    plist_dict_set_item(root, "value", plist_new_string("dvlc"));
    plist_dict_set_item(root, "params", params);
    for (int i = 0; i < 2; i++) {
        plist_t at = i ? params : root;
        plist_dict_set_item(at, "volume", plist_new_real(slider));
        plist_dict_set_item(at, "isMuted", plist_new_bool(muted));
    }
    return music_command_frame(out, cap, root);
}

/* position_ms is used by MUSIC_SEEK only. */
static inline int music_command(char *out, size_t cap, const char *group, enum music_key key,
                                uint32_t position_ms) {
    unsigned char id[16];
    if (!group[0] || RAND_bytes(id, sizeof(id)) != 1) return -1;
    id[6] = (id[6] & 15) | 64;
    id[8] = (id[8] & 63) | 128;
    char uuid[37], code[12];
    char *p = uuid;
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) *p++ = '-';
        p += sprintf(p, "%02X", id[i]);
    }
    snprintf(code, sizeof(code), "%d", (int)key);
    plist_t destination = music_destination(group);
    if (!destination) return -1;
    plist_t root = plist_new_dict(), params = plist_new_dict();
    plist_dict_set_item(root, "type", plist_new_string("sendMediaRemoteCommand"));
    plist_dict_set_item(root, "modernMediaRemoteCommand", plist_new_string(code));
    plist_dict_set_item(root, "params", params);
    plist_dict_set_item(params, "kMRMediaRemoteOptionSendOptionsNumber", plist_new_uint(0));
    plist_dict_set_item(params, "kMRMediaRemoteOptionCommandID", plist_new_string(uuid));
    plist_dict_set_item(params, "kMRMediaRemoteOptionIsRedirectingCommand", plist_new_bool(1));
    plist_dict_set_item(params, "kMRMediaRemoteOptionDestinationDeviceUIDs", destination);
    if (key == MUSIC_SEEK)
        plist_dict_set_item(params, "kMRMediaRemoteOptionPlaybackPosition",
                            plist_new_real(position_ms / 1000.0));
    return music_command_frame(out, cap, root);
}
#endif
