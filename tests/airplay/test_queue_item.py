"""Check AP2 queue timing through real binary plist serialization, offline."""
from pathlib import Path
import plistlib
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]

PROBE = r"""
#include <stdio.h>
#include "queue_item.h"

int main(void) {
    char data[4096];
    size_t len = fread(data, 1, sizeof data, stdin);
    plist_t item = NULL;
    plist_from_bin(data, (uint32_t)len, &item);
    if (!item) return 1;
    printf("%.12g %.12g\n", queue_start_seconds(item, 1), queue_start_seconds(item, 0));
    plist_free(item);
    return 0;
}
"""


STATE = r"""
#include <assert.h>
#include <string.h>

typedef struct {
    char item_uuid[80], session_id[80];
    double rate, position, duration, buffered;
    unsigned perch_used;
    int perch_ready;
} raop_conn_t;
#include "queue_state.h"

int main(void) {
    raop_conn_t c = {0};
    queue_set_identity(&c, NULL);
    assert(!c.item_uuid[0] && !c.session_id[0]);
    queue_set_identity(&c, "first");
    assert(!strcmp(c.item_uuid, "first") && !strcmp(c.session_id, "first"));
    queue_set_identity(&c, "next");
    assert(!strcmp(c.item_uuid, "next") && !strcmp(c.session_id, "first"));
#ifdef RPIPLAY_WEBOS
    c.perch_ready = c.rate = 1;
    c.position = 35.1;
    c.duration = 360;
    c.buffered = 62;
    c.perch_used = 13;
    queue_reset_progress(&c);
    assert(!c.perch_ready && !c.rate && !c.duration && !c.position);
    assert(!c.buffered && !c.perch_used && !strcmp(c.item_uuid, "next"));
#endif
    queue_set_identity(&c, NULL);
    assert(!c.item_uuid[0] && !strcmp(c.session_id, "first"));
    return 0;
}
"""


class QueueTiming(unittest.TestCase):
    def test_stop_and_replacement(self):
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / 'state'
            for flags in ([], ['-DRPIPLAY_WEBOS']):
                with self.subTest(flags=flags):
                    subprocess.run(['cc', '-std=gnu99', '-Wall', '-Wextra', '-Werror', '-Ilib',
                                    *flags, '-x', 'c', '-', '-o', exe],
                                   input=STATE, text=True, cwd=ROOT, check=True)
                    subprocess.run([exe], check=True)

    def test_resume(self):
        flags = shlex.split(subprocess.check_output(
            ['pkg-config', '--cflags', '--libs', 'libplist-2.0'], text=True))
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / 'queue'
            subprocess.run(['cc', '-std=gnu99', '-Wall', '-Wextra', '-Werror', '-Ilib',
                            '-x', 'c', '-', *flags, '-o', exe],
                           input=PROBE, text=True, cwd=ROOT, check=True)
            position = 'Start-Position'
            seconds = 'Start-Position-Seconds'
            cm = dict(timescale=600, value=12150, flags=1, epoch=0)
            for item, perch, direct in [
                ({}, 0, 0),
                ({seconds: 13.125}, 13.125, 13.125),
                ({position: cm}, 20.25, 20.25),
                ({position: cm, seconds: 0}, 0, 0),
                ({position: cm, seconds: 6}, 6, 6),
                ({position: 2.5, seconds: 11.5}, 11.5, 11.5),
                ({position: 0.25}, 0.25, 0),
                ({position: cm, seconds: -1}, 20.25, 20.25),
                ({position: cm, seconds: float('nan')}, 20.25, 20.25),
                ({position: cm, seconds: 'invalid'}, 20.25, 20.25),
                ({position: dict(cm, timescale=0)}, 0, 0),
                ({position: dict(cm, value=-1)}, 0, 0),
                ({position: float('inf')}, 0, 0),
            ]:
                with self.subTest(item=item):
                    raw = plistlib.dumps(item, fmt=plistlib.FMT_BINARY)
                    values = subprocess.check_output([exe], input=raw)
                    self.assertEqual(list(map(float, values.split())), [perch, direct])
