"""Simulate Miracast bind races without a TV or GStreamer."""
from pathlib import Path
import subprocess
import tempfile
import unittest


class MirrorReady(unittest.TestCase):
    def test_bind_recovery(self):
        webos = Path(__file__).resolve().parents[2] / 'webos-build'
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / 'ready'
            subprocess.run(['cc', '-std=c99', '-Wall', '-Wextra', '-Werror',
                            '-I', webos, '-x', 'c', '-', '-o', exe],
                           text=True, input=r"""
#include "mirror_ready.h"
#include <assert.h>
int main(void) {
    mirror_ready_t state = {0};
    /* Rotation: the first socket vanishes before the cached IDR is due.
     * Another replacement must settle independently, even without a gap. */
    assert(mirror_check_socket(&state, 10, 0, 100, 0, 1) == MIRROR_WAIT);
    assert(mirror_check_socket(&state, 0, 0, 450, 0, 1) == MIRROR_WAIT);
    assert(mirror_check_socket(&state, 11, 0, 600, 0, 1) == MIRROR_WAIT);
    assert(mirror_check_socket(&state, 12, 0, 950, 0, 1) == MIRROR_WAIT);
    assert(mirror_check_socket(&state, 12, 0, 1249, 0, 1) == MIRROR_WAIT);
    assert(mirror_check_socket(&state, 12, 0, 1250, 0, 1) == MIRROR_READY);

    /* During overlap, the old decoder might receive the replay. */
    assert(mirror_check_socket(&state, 13, 1, 2000, 1900, 1) == MIRROR_WAIT);
    assert(mirror_check_socket(&state, 13, 1, 5299, 1900, 1) == MIRROR_WAIT);
    assert(mirror_check_socket(&state, 13, 1, 5300, 1900, 1) == MIRROR_READY);
    assert(mirror_check_socket(&state, 14, 1, 6000, 5900, 1) == MIRROR_WAIT);
    assert(mirror_check_socket(&state, 14, 0, 6300, 5900, 1) == MIRROR_READY);

    /* No new socket: exactly one retry. Normal binding restores the budget. */
    assert(mirror_check_socket(&state, 0, 1, 16999, 7000, 0) == MIRROR_WAIT);
    assert(mirror_check_socket(&state, 0, 1, 17000, 7000, 0) == MIRROR_RELAUNCH);
    assert(mirror_check_socket(&state, 0, 0, 30000, 17000, 0) == MIRROR_WAIT);
    assert(mirror_check_socket(&state, 15, 0, 31000, 17000, 0) == MIRROR_WAIT);
    assert(mirror_check_socket(&state, 15, 0, 31999, 17000, 0) == MIRROR_WAIT);
    assert(mirror_check_socket(&state, 15, 0, 32000, 17000, 0) == MIRROR_READY);
    assert(mirror_check_socket(&state, 0, 0, 43000, 33000, 0) == MIRROR_RELAUNCH);
    return 0;
}
""", check=True)
            subprocess.run([exe], check=True)
