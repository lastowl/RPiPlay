/*
 * com.rpiplay.airplay.service - runs RPiPlay without root.
 *
 * In plain Developer Mode an app's processes have no luna bus access, but its
 * JS service does. This service starts the bundled rpiplay with a socket on
 * fd 3 (RPIPLAY_BUS_FD=3); rpiplay sends each bus call it needs (launch or
 * close the player, volume, mute) as "<id> <uri> <json>" lines, and the
 * service makes the call and answers "<id> <json reply>" (webos_bus.c).
 *
 * On a rooted TV the boot chain already runs rpiplay as root; the service
 * then starts nothing, so AirPlay is never advertised twice.
 *
 * Methods: start {name}, stop, status. The app calls start when it opens.
 *
 * Strict ES5: node 0.10 on webOS 2.
 */
var Service = require('webos-service');
var cp = require('child_process');
var fs = require('fs');

var SERVICE_ID = 'com.rpiplay.airplay.service';
var BIN = __dirname + '/rpiplay';
var DEFAULT_NAME = 'LG TV';
var LOG_LINES = 200;
var RESTART_MS = 2000;

var service = new Service(SERVICE_ID);
var child = null;
var wanted = false;         // start was asked for and stop was not
var name = DEFAULT_NAME;
var pin = '';           /* RPIPLAY_PIN: '' none, 'random', or a fixed password */
var log = [];
var calls = 0;
var keepAlive = null;
var restartTimer = null;

function note(line) {
    log.push(new Date().toISOString() + ' ' + line);
    if (log.length > LOG_LINES) log.splice(0, log.length - LOG_LINES);
}

/* rpiplay run by the boot chain as root: its process is not ours. */
function rootedRpiplay() {
    var found = null;
    fs.readdirSync('/proc').forEach(function (pid) {
        if (found || !/^\d+$/.test(pid)) return;
        if (child && String(child.pid) === pid) return;
        try {
            var comm = fs.readFileSync('/proc/' + pid + '/comm', 'utf8').trim();
            if (comm !== 'rpiplay') return;
            var status = fs.readFileSync('/proc/' + pid + '/status', 'utf8');
            var uid = /^Uid:\s+(\d+)/m.exec(status);
            if (uid && uid[1] === '0') found = pid;
        } catch (e) {}
    });
    return found;
}

function answer(stream, id, payload) {
    try { stream.write(id + ' ' + JSON.stringify(payload) + '\n'); } catch (e) {}
}

/* One "<id> <uri> <json>" line from rpiplay: make the call, answer by id. */
function busRequest(stream, line) {
    var m = /^(\d+) (luna:\/\/\S+) (.*)$/.exec(line);
    if (!m) return note('bus: unreadable request ' + line.slice(0, 120));
    var params;
    try { params = JSON.parse(m[3]); } catch (e) {
        return answer(stream, m[1], { returnValue: false, errorText: 'bad JSON from rpiplay' });
    }
    calls++;
    service.call(m[2], params, function (r) {
        answer(stream, m[1], (r && r.payload) || { returnValue: false, errorText: 'no reply' });
    });
}

function readLines(stream, onLine) {
    var buf = '';
    stream.on('data', function (d) {
        buf += d;
        var nl;
        while ((nl = buf.indexOf('\n')) !== -1) {
            onLine(buf.slice(0, nl));
            buf = buf.slice(nl + 1);
        }
        if (buf.length > 65536) buf = '';
    });
}

function holdOpen() {
    // A service with nothing in progress is stopped after a few seconds; an
    // activity keeps it running while rpiplay does.
    if (keepAlive || !service.activityManager) return;
    service.activityManager.create('rpiplay', function (activity) { keepAlive = activity; });
}

function letGo() {
    if (keepAlive && service.activityManager) service.activityManager.complete(keepAlive, function () {});
    keepAlive = null;
}

function spawnRpiplay() {
    restartTimer = null;
    if (!wanted || child) return;
    var env = {};
    for (var k in process.env) env[k] = process.env[k];
    env.RPIPLAY_BUS_FD = '3';
    if (pin) env.RPIPLAY_PIN = pin; else delete env.RPIPLAY_PIN;
    note('starting rpiplay as "' + name + '"');
    var p;
    try {
        p = cp.spawn(BIN, ['-n', name], { cwd: __dirname, env: env, stdio: ['ignore', 'pipe', 'pipe', 'pipe'] });
    } catch (e) {
        note('could not start rpiplay: ' + e.message);
        return;
    }
    child = p;
    p.stdio[3].setEncoding('utf8');
    readLines(p.stdio[3], function (line) { busRequest(p.stdio[3], line); });
    readLines(p.stdout, note);
    readLines(p.stderr, note);
    p.on('error', function (e) { note('rpiplay error: ' + e.message); });
    p.on('exit', function (code, signal) {
        note('rpiplay exited (' + (signal || code) + ')');
        if (child === p) child = null;
        if (wanted) restartTimer = setTimeout(spawnRpiplay, RESTART_MS);
        else letGo();
    });
}

function status() {
    var rooted = rootedRpiplay();
    return {
        returnValue: true,
        mode: rooted ? 'root' : (child ? 'service' : 'off'),
        running: !!(rooted || child),
        name: rooted ? null : name,
        pid: rooted ? Number(rooted) : (child ? child.pid : null),
        busCalls: calls
    };
}

service.register('start', function (message) {
    var asked = message.payload && message.payload.name;
    if (typeof asked === 'string' && asked.trim()) name = asked.trim().slice(0, 63);
    var askedPin = message.payload && message.payload.pin;
    if (typeof askedPin === 'string' && /^(random|[A-Za-z0-9]{0,32})$/.test(askedPin)) {
        if (askedPin !== pin && child) child.kill();   /* restarts with the new setting */
        pin = askedPin;
    }
    if (rootedRpiplay()) return message.respond(status());
    wanted = true;
    holdOpen();
    if (!child && !restartTimer) spawnRpiplay();
    message.respond(status());
});

service.register('stop', function (message) {
    wanted = false;
    if (restartTimer) { clearTimeout(restartTimer); restartTimer = null; }
    if (child) child.kill();
    else letGo();
    message.respond({ returnValue: true });
});

service.register('status', function (message) {
    var s = status();
    if (message.payload && message.payload.log) s.log = log.slice(-60);
    message.respond(s);
});
