/* Volume agreement between the TV and a sender, without either. */
#include "tv_volume.h"
#include <assert.h>

/* What the receiver does with a sender volume, minus the bus calls. */
static int from_sender(tv_volume_t *v, int tv, float db, long long now) {
    if (!tv_volume_echo(v, db, now)) {
        int steps = (int)roundf((db - v->ref) / IOS_VOLUME_STEP_DB);
        v->ref += steps * IOS_VOLUME_STEP_DB;
        if (steps) tv_volume_agree(v, tv = tv_volume_curve[curve_position(tv) + steps], 0);
    }
    v->set_at = now;
    return tv;
}

int main(void) {
    int vol, muted;
    float db;
    assert(tv_volume_parse("{\"muted\":false,\"scenario\":\"x\",\"volume\":9,\"returnValue\":true}", &vol, &muted) && vol == 9 && !muted);
    assert(tv_volume_parse("{\"volume\": 12, \"muted\": true}", &vol, &muted) && vol == 12 && muted);
    assert(!tv_volume_parse("{\"volume\":-1,\"muted\":true}", &vol, &muted));
    assert(!tv_volume_parse("{\"volume\":101,\"muted\":true}", &vol, &muted));
    assert(!tv_volume_parse("{\"returnValue\":false}", &vol, &muted));

    /* Every TV volume: one report, no answer that moves the TV, no repeat. */
    for (int tv = 0; tv <= 100; tv++) {
        tv_volume_t v = {0};
        assert(tv_volume_event(&v, tv, 0, 10000, &db) == 1);
        assert(tv ? db >= IOS_MIN_DB && db <= 0 : db == IOS_MUTE_DB);
        assert(from_sender(&v, tv, db, 10050) == tv);
        assert(tv_volume_event(&v, tv, 0, 10100, &db) == -1);   /* settle first */
        assert(tv_volume_event(&v, tv, 0, 11000, &db) == 0);
    }

    /* The sender moves the TV: its own change is not reported back. */
    tv_volume_t v = {0};
    assert(tv_volume_event(&v, 8, 0, 10000, &db) == 1);
    assert(from_sender(&v, 8, db, 10050) == 8);
    assert(from_sender(&v, 8, db + 2*IOS_VOLUME_STEP_DB, 12000) == 13);
    assert(tv_volume_event(&v, 13, 0, 12500, &db) == 0);
    /* The remote then moves it, even by less than a slider step. */
    assert(tv_volume_event(&v, 14, 0, 13000, &db) == 1);
    /* A rounded answer is taken as it is, and the next message is the user's. */
    assert(from_sender(&v, 14, db + 1.2f, 13100) == 14);
    assert(from_sender(&v, 14, db + 1.2f + IOS_VOLUME_STEP_DB, 13300) == 17);

    /* The sender answers twice. At volume 0 the TV itself is not muted. */
    tv_volume_t zero = {0};
    assert(tv_volume_event(&zero, 0, 0, 10000, &db) == 1 && db == IOS_MUTE_DB);
    assert(tv_volume_echo(&zero, db, 10050) && tv_volume_echo(&zero, IOS_MIN_DB, 10100) && zero.muted);
    assert(!tv_volume_echo(&zero, IOS_MIN_DB, 11200));
    assert(!tv_volume_mute(&zero));
    assert(tv_volume_event(&zero, 0, 0, 12000, &db) == 0);

    /* Muted from the sender, then raised with the remote, as reported. */
    assert(tv_volume_mute(&v) && !tv_volume_mute(&v));
    assert(tv_volume_event(&v, 17, 1, 20000, &db) == 0);
    assert(tv_volume_event(&v, 18, 0, 21000, &db) == 1 && db > IOS_MIN_DB && !v.muted);
    assert(tv_volume_event(&v, 18, 1, 23000, &db) == 1 && db == IOS_MUTE_DB && v.muted);
    return 0;
}
