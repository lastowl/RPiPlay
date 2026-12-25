"""Exercise both webOS Forget implementations with disposable stores."""
from pathlib import Path
import subprocess as sp
import tempfile
import unittest

WEBOS = Path(__file__).resolve().parents[2] / 'webos-build'


class ForgetTests(unittest.TestCase):
    def test_supervisor_forget(self):
        script = (WEBOS / 'rpiplay-start.sh').read_text()
        # Run settings code alone. Exclude the supervisor and TV commands.
        settings = script[script.index('conf_get()'):script.index('settings_stamp()')]
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            identity = root / 'rpiplay-key.pem'
            legacy = root / 'rpiplay-paired'
            hap = root / 'hap-pairs'
            marker = root / 'rpiplay-forgot'
            for path in identity, legacy, hap:
                path.write_text('fixture')
            def forget(token, success=True):
                (root / 'rpiplay-app.conf').write_text('access=pin\nforget=%d\n' % token)
                result = sp.run(['sh', '-c', settings + '\nload_settings'], cwd=root,
                                env=dict(PATH='/bin:/usr/bin', PERSIST=tmp, PAIRED=str(legacy),
                                         CONF='rpiplay.conf', APPCONF='rpiplay-app.conf', LOG='log'),
                                capture_output=True, timeout=5)
                self.assertEqual(result.returncode == 0, success, result.stderr)
                self.assertEqual(identity.read_text(), 'fixture')
            forget(1)
            self.assertFalse(legacy.exists() or hap.exists())
            hap.write_text('new')
            forget(1)
            self.assertEqual(hap.read_text(), 'new')
            hap.unlink()
            hap.mkdir()
            forget(2, False)
            self.assertEqual(marker.read_text().strip(), '1')
            hap.rmdir()
            forget(2)
            self.assertEqual(marker.read_text().strip(), '2')

    def test_service_forget(self):
        sp.run(['node', '-e', """
const vm = require('vm'), assert = require('assert'), fs = require('fs');
const callbacks = {};
function Service() { this.register = (k,v) => { callbacks[k] = v; }; }
const store = new Set(['paired','hap-pairs','key.pem']);
let fail = false;
const mockFS = {
    readdirSync() { return []; },
    unlinkSync(path) {
        const name = path.split('/').pop();
        if (fail && name === 'hap-pairs') throw {code:'EACCES'};
        if (!store.delete(name)) throw {code:'ENOENT'};
    }
};
const sandbox = { __dirname: '.', require: name =>
    name === 'webos-service' ? Service : name === 'fs' ? mockFS : {} };
vm.runInNewContext(fs.readFileSync(process.argv[1], 'utf8'), sandbox);
const replies = [];
function forget() { callbacks.forget({payload:{}, respond:r => replies.push(r.returnValue)}); }
const child = sandbox.child = new (require('events').EventEmitter)();
child.kill = () => true;
forget();
assert.strictEqual(replies.length, 0);
assert.strictEqual(store.size, 3);
child.emit('exit');
sandbox.child = null;
assert.deepStrictEqual([...store], ['key.pem']);
forget();
store.add('hap-pairs');
fail = true;
forget();
assert.deepStrictEqual(replies, [true,true,false]);
""", WEBOS / 'service/service.js'], check=True, timeout=5)
