from pathlib import Path
import subprocess as sp
import tempfile
import unittest


class TimingHeaders(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.binary = Path(cls.tmp.name)/'timing'
        sp.run(['cc', '-std=c99', '-Wall', '-Wextra', '-Werror', '-I',
                Path(__file__).resolve().parents[2]/'webos-build', '-x', 'c', '-',
                '-o', cls.binary], input=b"""
#include "hevc_timing.h"
#include <stdio.h>
int main(int argc, char **argv) {
    int rate = argc==2 && !strcmp(argv[1],"42") ? 42 :\n               argc==2 && !strcmp(argv[1],"51") ? 51 : 59;
    unsigned char in[4096], out[8192];
    int len = fread(in,1,sizeof in,stdin);
    if (argc==2 && !strcmp(argv[1],"adaptive")) {
        int n = ht_adaptive_config(in,len,out,sizeof out,&rate);
        if (!n) return rate != 0;
        if (rate != 42 && rate != 51 && rate != 59) return 1;
        fwrite(out,1,n,stdout);
        return 0;
    }
    int n = ht_config(in,len,out,sizeof out,rate);
    if (n) {
        for (int i=0; i<n; i++)
            if (ht_config(in,len,out,i,rate)) return 1;
        n = ht_config(in,len,out,sizeof out,rate);
        fwrite(out,1,n,stdout);
    }
    return 0;
}
""", check=True)

    def fixture(self, size='3200x1474', rate='60', extra=''):
        return sp.check_output(['ffmpeg','-v','error','-f','lavfi','-i',
            f'testsrc2=size={size}:rate={rate}', '-frames:v','3','-c:v','libx265',
            '-preset','ultrafast','-tune','zerolatency','-x265-params',
            'log-level=error:pools=4:repeat-headers=1'+extra,'-f','hevc','pipe:1'])

    def filter(self, data, types):
        return sp.check_output(['ffmpeg','-v','error','-f','hevc','-i','pipe:0',
            '-c','copy','-bsf:v','filter_units=pass_types='+types,
            '-f','hevc','pipe:1'], input=data)

    def rewrite(self, data, rate=59):
        return sp.check_output([self.binary,str(rate)],input=data)

    def test_retime(self):
        for width, target, extra in [('3200x1474',59,''), ('3200x1474',59,':no-vui-timing-info=1'),
                                     ('3456x1590',51,''), ('3456x1590',51,':no-vui-timing-info=1'),
                                     ('3840x1768',42,''), ('3840x1768',42,':min-cu-size=8')]:
            raw = self.fixture(width, extra=extra)
            cfg = self.filter(raw,'32-34')
            for other in {42,51,59} - {target}:
                self.assertFalse(self.rewrite(cfg,other))
            changed = self.rewrite(cfg,target)
            self.assertTrue(changed, cfg.hex())
            self.assertEqual(self.rewrite(cfg,'adaptive'), changed)
            self.assertTrue(raw.startswith(cfg))
            result = changed + raw[len(cfg):]
            rate = sp.check_output(['ffprobe','-v','error','-f','hevc','-show_entries',
                'stream=r_frame_rate','-of','csv=p=0','pipe:0'],input=result)
            self.assertEqual(rate.strip(), f'{target}/1'.encode())
            self.assertEqual(self.filter(raw,'0-31'), self.filter(result,'0-31'))
            sp.run(['ffmpeg','-v','error','-xerror','-f','hevc','-i','pipe:0','-f','null','-'],
                   input=result,check=True)

    def test_unchanged(self):
        for raw in [self.fixture('896x1944'), self.fixture('3200x1472'), self.fixture(rate='30'), self.fixture('3840x2160'),
                    self.fixture('3840x1766'), self.fixture('3840x1768',rate='30')]:
            cfg = self.filter(raw,'32-34')
            for rate in (42,51,59,"adaptive"):
                self.assertFalse(self.rewrite(cfg,rate))
        cfg = self.filter(self.fixture(),'32-34')
        for n in range(cfg.index(bytes.fromhex('000000014401'))+7):
            self.assertFalse(self.rewrite(cfg[:n]))
            self.assertFalse(self.rewrite(cfg[:n],'adaptive'))
