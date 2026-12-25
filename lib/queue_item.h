/* AirPlay 2 queue timing. Scalar /play fractions are handled separately. */
#ifndef RPIPLAY_QUEUE_ITEM_H
#define RPIPLAY_QUEUE_ITEM_H

#include <stdint.h>
#include <plist/plist.h>

static double perch_number(plist_t n) {
    if (!n) return -1;
    if (PLIST_IS_DICT(n)) {
        plist_t scale = plist_dict_get_item(n,"timescale"), value = plist_dict_get_item(n,"value");
        if (!scale || !value || PLIST_IS_DICT(scale) || PLIST_IS_DICT(value)) return -1;
        double s = perch_number(scale);
        return s > 0 ? perch_number(value)/s : -1;
    }
    if (plist_get_node_type(n) == PLIST_REAL) {
        double d = 0;
        plist_get_real_val(n,&d);
        return d;
    }
    uint64_t v = 0;
    if (plist_get_node_type(n) != PLIST_UINT) return -1;
    plist_get_uint_val(n,&v);
    return (double)(int64_t)v;
}

/* An explicit zero is a valid restart, even if a previous position remains
 * in Start-Position. Perch and relay items also accept legacy scalar seconds.
 * Direct queue items require CMTime to disambiguate fractional starts. */
static double queue_start_seconds(plist_t item, int allow_scalar)
{
    double start = perch_number(plist_dict_get_item(item, "Start-Position-Seconds"));
    if (start >= 0 && start < 1e9) return start;
    plist_t time = plist_dict_get_item(item, "Start-Position");
    if (!time || (!allow_scalar && !PLIST_IS_DICT(time))) return 0;
    start = perch_number(time);
    return start >= 0 && start < 1e9 ? start : 0;
}

#endif
