/* Include the receiver so tests exercise the actual static SETUP and /info
 * helpers. Dead-code elimination drops the unrelated server dependencies. */
#include "raop.c"

static int starts;
static int video_test(void *cls, video_control_t *cmd) { return 1; }
ptp_t *ptp_start(logger_t *log, const char *ip, unsigned delay)
{
    ++starts;
    return NULL;
}

int hap_pairing_mfi_m4_available(void) { return 0; }
static void *open_music(int codec, unsigned rate, unsigned spf, unsigned bits) { return NULL; }
static void *start_buffer(void *cls, buffered_session_t *session, ptp_t *clock) { return NULL; }
static void stop_buffer(void *handle) {}

static uint64_t number(plist_t list, unsigned index, const char *key)
{
    uint64_t value = 0;
    plist_get_uint_val(plist_dict_get_item(plist_array_get_item(list, index), key), &value);
    return value;
}

static void check(raop_conn_t *conn, int music, int buffered, uint64_t features)
{
    raop_t *raop = conn->raop;
    assert(buffered_enabled(conn) == buffered);
    assert(raop_get_features(raop) == features);
    unsigned lo, hi;
    assert(sscanf(raop_get_features_txt(raop), "0x%x,0x%x", &lo, &hi) == 2);
    assert(((uint64_t)hi << 32 | lo) == features);

    plist_t formats = plist_new_array();
    buffered_add_formats(conn, formats);
    assert(plist_array_get_size(formats) == music + buffered);
    if (music) {
        assert(number(formats, 0, "type") == 96);
        assert(number(formats, 0, "audioOutputFormats") == 0x3fffffc);
    }
    if (buffered) {
        assert(number(formats, music, "type") == 103);
        assert(number(formats, music, "audioOutputFormats") == 0xfc0000);
    }
    plist_free(formats);
}

int main(void)
{
    raop_t raop = { .mode = RAOP_MODE_AP2 };
    unsigned char ip[] = {127, 0, 0, 1};
    raop_conn_t conn = { .raop = &raop, .remote = ip, .remotelen = 4 };
    unsetenv("RPIPLAY_PROFILE");
    unsetenv("RPIPLAY_BUFFERED_ALAC_ONLY");
    setenv("RPIPLAY_PEERSX_TEST", "1", 1);
    check(&conn, 0, 0, 0x0383C846007FCAD0ULL);
    raop.callbacks.music_open = open_music;
    check(&conn, 1, 0, 0x0383C846007FCAD0ULL);
    raop.mode = RAOP_MODE_HYBRID;
    setenv("RPIPLAY_PROFILE", "tv", 1);
    check(&conn, 1, 0, 0x038BC846007F8AD0ULL);

    plist_t request = plist_new_dict(), reply = plist_new_dict();
    plist_dict_set_item(request, "timingProtocol", plist_new_string("PTP"));
    assert(!setup_buffered_ptp(&conn, request, reply));
    assert(!starts && !plist_dict_get_size(reply));
    raop.callbacks.buffered_start = start_buffer;
    raop.callbacks.buffered_stop = stop_buffer;
    raop.callbacks.buffered_formats = 0xfc0000;
    check(&conn, 1, 1, 0x039BCB46007F8AD0ULL);
    assert(!setup_buffered_ptp(&conn, request, reply));
    assert(starts == 1);
    plist_free(request);
    plist_free(reply);

    raop.mode = RAOP_MODE_AP1;
    plist_t formats = plist_new_array();
    buffered_add_formats(&conn, formats);
    assert(!plist_array_get_size(formats));
    assert(!strcmp(raop_get_features_txt(&raop), "0x5A7FEEE6"));
    unsigned char verify[4 + PAIRING_SIG_SIZE] = {1};
    assert(ap1_http_verify_message(0, verify, sizeof verify, "application/octet-stream"));
    assert(!ap1_http_verify_message(0, NULL, 0, NULL));
    assert(!ap1_http_verify_message(0, verify, sizeof verify - 1, NULL));
    assert(!ap1_http_verify_message(0, verify, sizeof verify, "application/pairing+tlv8"));
    assert(!ap1_http_verify_message(1, verify, sizeof verify, NULL));
    verify[0] = 0;
    assert(!ap1_http_verify_message(0, verify, sizeof verify, NULL));
    assert(ap1_http_verify_message(1, verify, sizeof verify, NULL));
    assert(!ap1_http_verify_message(2, verify, sizeof verify, NULL));
    raop.callbacks.video_control = video_test;
    raop.access = RAOP_ACCESS_OPEN;
    assert(!strcmp(raop_get_features_txt(&raop), "0x5A7FEEF7"));
    raop.access = RAOP_ACCESS_PIN;
    assert(!strcmp(raop_get_features_txt(&raop), "0x5A7FEEE6"));
    raop.access = RAOP_ACCESS_PASSWORD;
    assert(!strcmp(raop_get_features_txt(&raop), "0x5A7FEEE6"));
    plist_free(formats);

    /* Native AirPlay 1 has no buffered worker. Real-time ALAC and
     * mirroring are two clients of this one type 96 endpoint. */
    raop.callbacks.buffered_start = NULL;
    raop.callbacks.buffered_stop = NULL;
    raop.callbacks.buffered_formats = 0;
    raop.access = RAOP_ACCESS_OPEN;
    unsetenv("RPIPLAY_PROFILE");
    assert(!buffered_enabled(&conn));
    assert(!strcmp(raop_get_srcvers(&raop), "220.68"));
    assert(!strcmp(raop_get_features_txt(&raop), "0x5A7FEEF7"));
    formats = plist_new_array();
    buffered_add_formats(&conn, formats);
    assert(plist_array_get_size(formats) == 1);
    assert(number(formats, 0, "type") == 96);
    assert(number(formats, 0, "audioOutputFormats") == 0x3fffffc);
    plist_free(formats);
    plist_t stream = plist_new_dict();
    plist_dict_set_item(stream, "ct", plist_new_uint(2));
    plist_dict_set_item(stream, "sr", plist_new_uint(44100));
    plist_dict_set_item(stream, "spf", plist_new_uint(352));
    unsigned rate;
    assert(select_realtime_music(&raop, -1, stream, &rate) == 16 && rate == 44100);
    assert(select_realtime_music(&raop, 0, stream, &rate) == 16 && rate == 44100);
    raop.mode = RAOP_MODE_HYBRID;
    assert(select_realtime_music(&raop, 0, stream, &rate) == 16 && rate == 44100);
    assert(select_realtime_music(&raop, 1, stream, &rate) == 16 && rate == 44100);
    raop.mode = RAOP_MODE_AP2;
    assert(!select_realtime_music(&raop, -1, stream, &rate) && !rate);
    assert(!select_realtime_music(&raop, 0, stream, &rate) && !rate);
    assert(select_realtime_music(&raop, 1, stream, &rate) == 16 && rate == 44100);
    raop.mode = RAOP_MODE_AP1;
    plist_dict_set_item(stream, "ct", plist_new_uint(8));
    assert(!select_realtime_music(&raop, 0, stream, &rate) && !rate);
    plist_dict_set_item(stream, "ct", plist_new_uint(2));
    /* Every live format is understood by number or by description. */
    unsigned spf;
    const live_format_t *f = realtime_audio_format(stream, &spf);
    assert(f && f->number == 18 && spf == 352);
    plist_dict_set_item(stream, "ct", plist_new_uint(8));
    plist_dict_set_item(stream, "spf", plist_new_uint(480));
    assert((f = realtime_audio_format(stream, &spf)) && f->number == LIVE_MIRROR);
    plist_dict_set_item(stream, "audioFormat", plist_new_uint(0x2000000));
    assert(!realtime_audio_format(stream, &spf));           /* says 44.1 kHz too */
    plist_dict_set_item(stream, "sr", plist_new_uint(48000));
    assert((f = realtime_audio_format(stream, &spf)) && f->number == 25);
    plist_t bare = plist_new_dict();
    assert((f = realtime_audio_format(bare, &spf)) && f->number == LIVE_MIRROR);
    for (unsigned i = 0; i < LIVE_FORMAT_COUNT; i++) {
        plist_dict_set_item(bare, "audioFormat", plist_new_uint(1ULL << live_formats[i].number));
        /* Dolby is for buffered music only. */
        assert(realtime_audio_format(bare, &spf) == (live_formats[i].codec == LIVE_DOLBY ? NULL : live_formats + i));
    }
    plist_dict_set_item(bare, "audioFormat", plist_new_uint(1ULL << 28));
    assert(!realtime_audio_format(bare, &spf));
    plist_dict_set_item(bare, "audioFormat", plist_new_uint(3ULL << 22));
    assert(!realtime_audio_format(bare, &spf));
    plist_free(bare);
    plist_dict_set_item(stream, "audioFormat", plist_new_uint(0));
    plist_dict_set_item(stream, "ct", plist_new_uint(2));
    plist_dict_set_item(stream, "sr", plist_new_uint(44100));
    plist_dict_set_item(stream, "spf", plist_new_uint(352));
    raop.callbacks.music_open = NULL;
    assert(!select_realtime_music(&raop, 0, stream, &rate) && !rate);
    plist_free(stream);
    return 0;
}
