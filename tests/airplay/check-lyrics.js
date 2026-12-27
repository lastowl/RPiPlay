// The lyrics panel: one lookup per press, a held Blue key counts once, and
// only text from a matching answer is shown. No network: the request is a stub.
const fs = require('fs'), vm = require('vm'), assert = require('assert');
const code = fs.readFileSync(__dirname + '/../../webos-build/app/lyrics.js', 'utf8');

function page() {
    const listeners = {}, requests = [], timers = [];
    function node() {
        return {style:{}, children:[], textContent:'', scrollTop:0, clientHeight:500,
            appendChild(child) { this.children.push(child); }};
    }
    const sandbox = {
        document: {
            createElement: node,
            addEventListener: (name, f) => { listeners[name] = f; },
            removeEventListener: (name, f) => { if (listeners[name] === f) delete listeners[name]; }
        },
        setTimeout: (f) => { timers.push(f); return timers.length; },
        clearTimeout: (id) => { if (id) timers[id - 1] = null; },
        XMLHttpRequest: function () {
            this.headers = {};
            this.open = (method, url) => { this.url = url; };
            this.setRequestHeader = (name, value) => { this.headers[name] = value; };
            this.getResponseHeader = () => null;
            this.send = () => { requests.push(this); };
            this.abort = () => { this.aborted = true; };
        },
        Date: Date, Math: Math, JSON: JSON, Number: Number, Array: Array, Infinity: Infinity,
        encodeURIComponent: encodeURIComponent
    };
    vm.runInNewContext(code, sandbox);
    const frame = node();
    const lyrics = sandbox.createMusicLyrics(frame);
    const panel = frame.children[0], view = panel.children[0];
    function run() { timers.splice(0).forEach(f => f && f()); }
    return {lyrics, panel, view, requests, listeners, run};
}
const blue = repeat => ({keyCode:406, repeat});

// Nothing is requested until Blue is pressed.
let p = page();
p.lyrics.update('Song', 'Artist', 'Album', 200000);
p.run();
assert.strictEqual(p.requests.length, 0);
assert.strictEqual(p.panel.style.display, 'none');

// One press opens the panel and asks once, with the track's details only.
assert.strictEqual(p.lyrics.keyDown(blue(undefined)), true);
p.run();
assert.strictEqual(p.panel.style.display, '');
assert.strictEqual(p.requests.length, 1);
assert.strictEqual(p.requests[0].url,
    'https://lrclib.net/api/get?track_name=Song&artist_name=Artist&album_name=Album&duration=200');

// A held key on a TV without KeyboardEvent.repeat must not close it again.
for (let i = 0; i < 5; i++) p.lyrics.keyDown(blue(undefined));
assert.strictEqual(p.panel.style.display, '');
// After the key is let go the next press closes it.
p.listeners.keyup({keyCode:406});
p.lyrics.keyDown(blue(undefined));
assert.strictEqual(p.panel.style.display, 'none');
assert.strictEqual(p.requests[0].aborted, true);

// The answer is shown as text; an oversized or odd answer is not.
p = page();
p.lyrics.update('Song', 'Artist', '', 0);
p.lyrics.keyDown(blue(false));
p.run();
let r = p.requests[0];
r.status = 200; r.responseText = JSON.stringify({plainLyrics:'<b>line one</b>\nline two'});
r.onload();
assert.strictEqual(p.view.textContent, '<b>line one</b>\nline two');   // set as text, never as HTML

p = page();
p.lyrics.update('Song', 'Artist', '', 0);
p.lyrics.keyDown(blue(false));
p.run();
r = p.requests[0];
r.status = 200; r.responseText = '[1,2,3]';
r.onload();
assert.strictEqual(p.view.textContent, 'Lyrics unavailable.');

// Not found on the exact lookup falls back to one search, then gives up.
p = page();
p.lyrics.update('Song', 'Artist', '', 0);
p.lyrics.keyDown(blue(false));
p.run();
p.requests[0].status = 404; p.requests[0].onload();
p.run();
assert.strictEqual(p.requests.length, 2);
assert.ok(p.requests[1].url.indexOf('https://lrclib.net/api/search?') === 0);
p.requests[1].status = 200; p.requests[1].responseText = '[]'; p.requests[1].onload();
p.run();
assert.strictEqual(p.view.textContent, 'No lyrics found for this track.');
assert.strictEqual(p.requests.length, 2);

// Stopping removes the key listener.
p.lyrics.stop();
assert.strictEqual(p.listeners.keyup, undefined);
console.log('lyrics checks passed');
