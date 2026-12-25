"""Exercise the rooted app preference handoff with a disposable folder."""
from pathlib import Path
import subprocess
import tempfile
import unittest

WEBOS = Path(__file__).resolve().parents[2] / 'webos-build'


class BackendPreferences(unittest.TestCase):
    def test_auto_recovery_policy(self):
        with tempfile.TemporaryDirectory() as folder:
            probe = Path(folder) / 'policy'
            subprocess.run(['cc', '-std=gnu99', '-I', WEBOS, '-x', 'c', '-', '-o', probe],
                           check=True, text=True, input="""
#include <assert.h>
#include "audio_backend.h"
#include "audio_profile.h"
int main(void) {
    assert(webos_auto_recovery("auto", 1, 1));
    assert(!webos_auto_recovery("auto", 0, 1));
    assert(!webos_auto_recovery("auto", 1, 0));
    assert(!webos_auto_recovery("pulse", 1, 1));
    assert(!webos_auto_recovery("omx", 1, 1));
    assert(!webos_auto_recovery("omx24", 1, 1));
    assert(webos_backend_bits("auto", 1) == 0);
    assert(webos_backend_bits("omx", 1) == 16);
    assert(webos_backend_bits("omx24", 0) == 16);
    assert(webos_backend_bits("omx24", 1) == 24);
    /* The family matches at any screen size and region. */
    assert(audio_profile_prefers_omx("49UF850V-ZB"));
    assert(audio_profile_prefers_omx("49UF850V"));
    assert(audio_profile_prefers_omx("65UF8507"));
    const char *other[] = {NULL, "", "49", "UF85", "49UF770V", "55TEST000"};
    for (int i = 0; i < 6; i++) assert(!audio_profile_prefers_omx(other[i]));
}
""")
            subprocess.run([probe], check=True)

    def test_omx_depth_fallback(self):
        """24-bit music stays 24-bit unless the TV refuses it."""
        with tempfile.TemporaryDirectory() as folder:
            probe = Path(folder) / 'depth'
            subprocess.run(['cc', '-std=gnu99', '-I', WEBOS, '-DRPIPLAY_OMX_AUDIO', '-x', 'c', '-', '-o', probe],
                           check=True, text=True, cwd=Path(probe).parent, input="""
/* Stand in for omx_audio.h, which needs the TV's GStreamer. */
#define RPIPLAY_OMX_AUDIO_H
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
typedef struct { int unused; } omx_audio_t;
static omx_audio_t device;
static unsigned deepest, opened, tries;
static omx_audio_t *omx_open(unsigned rate, unsigned bits, unsigned bytes) {
    tries++;
    if (bits > deepest) return NULL;
    opened = bits;
    return &device;
}
static void omx_stop(omx_audio_t *o) {}
static int omx_flush(omx_audio_t *o) { return 0; }
static int omx_poll(omx_audio_t *o, size_t *n, uint64_t *t) { return 0; }
static int omx_write(omx_audio_t *o, const void *p, size_t n, unsigned b) { return 0; }
#include "buffered_sink.c"
static void check(unsigned limit, int wide, unsigned bits, unsigned want, unsigned count) {
    deepest = limit; opened = tries = 0;
    buffered_sink_t *s = buffered_sink_open_omx(48000, wide, bits);
    assert(!s == !want && opened == want && tries == count);
    buffered_sink_close(s);
}
int main(void) {
    check(24, 1, 24, 24, 1);
    check(16, 1, 24, 16, 2);
    check(16, 0, 16, 16, 1);
    check(0, 1, 24, 0, 2);
    check(0, 0, 16, 0, 1);
}
""")
            subprocess.run([probe], check=True)

    def test_opened_up_choice_is_kept(self):
        """webOS resets these files to 775. The start script closes them again."""
        script = (WEBOS / 'rpiplay-start.sh').read_text()
        start = script.index('for choice_file in')
        loop = script[start:script.index('done\n', start)+5]
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            for name in ('audio-backend', 'mirror-quality', 'target'):
                (root/name).write_text('pulse\n')
                (root/name).chmod(0o775)
            (root/'audio-delay').symlink_to(root/'target')
            subprocess.run(['sh','-c','PERSIST=.\n'+loop],cwd=root,check=True)
            self.assertEqual((root/'audio-backend').stat().st_mode & 0o777, 0o644)
            self.assertEqual((root/'mirror-quality').stat().st_mode & 0o777, 0o644)
            self.assertEqual((root/'target').stat().st_mode & 0o777, 0o775)

    def test_audio_output_between_sessions(self):
        script = (WEBOS / 'rpiplay-start.sh').read_text()
        functions = script[script.index('take_request()'):script.index('settings_stamp()')]
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            reader = root / 'choice'
            subprocess.run(['cc','-I',WEBOS,'-x','c','-','-o',reader],check=True,text=True,
                           input='#include <stdio.h>\n#include "audio_backend.h"\n'
                                 'int main(void) { puts(webos_audio_backend()); }\n')
            settings = root/'app'
            settings.write_text('mode=hybrid\nquality=auto\n')
            before = settings.stat().st_mtime_ns
            def choose(value):
                (root/'request').write_text(settings.read_text()+'audio='+value+'\n')
                cmd = ('PERSIST=. CONF=root APPCONF=app REQ=request PAIRED=paired\n' +
                       functions + 'take_request\nload_settings\n./choice')
                return subprocess.check_output(['sh','-c',cmd],cwd=root,text=True).strip()
            for value in ('omx','pulse','auto','omx','omx24'):
                self.assertEqual(choose(value),value)
            self.assertEqual(choose('invalid'),'omx24')
            self.assertEqual(before,settings.stat().st_mtime_ns)
            backend = root/'audio-backend'
            backend.chmod(0o666)
            self.assertEqual(choose('invalid'),'auto')
            backend.unlink()
            (root/'unsafe').write_text('omx\n')
            backend.symlink_to(root/'unsafe')
            self.assertEqual(choose('invalid'),'auto')
