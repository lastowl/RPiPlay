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
 * Methods: start {name, access, password, idleOff}, forget, screenOff,
 * restartTv, stop, status. The app
 * calls start when it opens.
 *
 * Access (who may mirror): open, pin (a code on the TV, once per device),
 * pin-always (a code every session) or password. This service runs in a
 * jail: of the real filesystem it sees only /tmp, /media/internal and its own
 * folder. Rooted, the settings go to /tmp/rpiplay-app.req (0600, renamed into
 * place); the boot chain's rpiplay-start.sh takes it, keeps only valid lines,
 * and moves them to persist/rpiplay-app.conf. Without root they go to
 * rpiplay's environment, and its pairing key and paired-devices list live in
 * /media/internal/.rpiplay (0700).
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
var CLASSIC_AVAILABLE = false; // Enabled only in the integrated package.
/* Left by the root boot script. While the TV starts, wait for that receiver
 * instead of briefly advertising a second one under another name. */
var ROOT_MARKER = '/media/internal/.rpiplay-rooted';
var ROOT_WAIT_S = 120;

var service = new Service(SERVICE_ID);
var child = null;
var wanted = false;         // start was asked for and stop was not
var name = DEFAULT_NAME;
var access = 'pin';
var mode = 'ap1';            /* ap1 | ap2 | hybrid (RPIPLAY_MODE) */
var classicMusic = false;
var mirrorQuality = 'auto';
var audioBackend = 'auto';
var password = '';
var idleOff = 0;            /* minutes; rooted only (the screen calls are private) */
var SCREEN_REQUEST = '/tmp/rpiplay-screen-off';   /* rooted rpiplay polls for it */
var REQUEST = '/tmp/rpiplay-app.req';
var DATA = '/media/internal/.rpiplay';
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

function waitingForRoot() {
    try {
        var st = fs.lstatSync(ROOT_MARKER);
        return st.isFile() && st.uid === 0 &&
            parseFloat(fs.readFileSync('/proc/uptime', 'utf8')) < ROOT_WAIT_S;
    } catch (e) { return false; }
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
    env.RPIPLAY_ACCESS = access;
    env.RPIPLAY_MODE = mode;
    env.RPIPLAY_MIRROR_QUALITY = mirrorQuality;
    env.RPIPLAY_MIRROR_QUALITY_FILE = DATA + '/mirror-quality';
    env.RPIPLAY_AUDIO_BACKEND_FILE = DATA + '/audio-backend';
    env.RPIPLAY_AUDIO_DELAY_FILE = DATA + '/audio-delay';
    if (password) env.RPIPLAY_PASSWORD = password; else delete env.RPIPLAY_PASSWORD;
    env.RPIPLAY_HAP_PAIRS = DATA + '/hap-pairs';
    if (dataDir()) {
        env.RPIPLAY_KEYFILE = DATA + '/key.pem';
        env.RPIPLAY_PAIRED = DATA + '/paired';
    }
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

function dataDir() {
    try { fs.mkdirSync(DATA, 448); } catch (e) {}   /* 0700 */
    try { return fs.statSync(DATA).isDirectory(); } catch (e2) { return false; }
}

/* RPiPlay reads these files itself: the audio output for each session, the
 * mirroring quality while it runs. */
function writeAudioBackend() { return writeChoice('audio-backend', audioBackend); }

function writeChoice(file, value) {
    if (!dataDir()) return value === 'auto';
    var path = DATA + '/' + file, tmp = path + '.' + process.pid;
    try {
        try { fs.unlinkSync(tmp); } catch (e) {}
        fs.writeFileSync(tmp, value + '\n', { mode: 384, flag: 'wx' });
        fs.renameSync(tmp, path);
        return true;
    } catch (e) {
        note('cannot save ' + file + ': ' + e.message);
        return false;
    }
}

function confText(forget) {
    return 'access=' + access + '\n' + 'mode=' + mode + '\n' +
        (CLASSIC_AVAILABLE ? 'classic=' + (classicMusic ? '1' : '0') + '\n' : '') +
        'quality=' + mirrorQuality + '\n' +
        'audio=' + audioBackend + '\n' +
        (password ? 'password=' + password + '\n' : '') +
        'idleoff=' + idleOff + '\n' +
        (forget ? 'forget=' + forget + '\n' : '');
}

/* Rooted: hand the settings to rpiplay-start.sh, which restarts RPiPlay
 * only if they differ from what it has. */
function writeRootedConf(forget) {
    var tmp = REQUEST + '.' + process.pid;
    try {
        try { fs.unlinkSync(tmp); } catch (e) {}
        fs.writeFileSync(tmp, confText(forget), { mode: 384, flag: 'wx' });   /* 0600 */
        fs.renameSync(tmp, REQUEST);
    } catch (e2) {
        note('cannot write ' + REQUEST + ': ' + e2.message);
        return false;
    }
    return true;
}

function takeSettings(payload) {
    var a = payload && payload.access;
    var pw = payload && payload.password;
    var changed = false;
    if (typeof a === 'string' && /^(open|pin|pin-always|password)$/.test(a) && a !== access) {
        access = a;
        changed = true;
    }
    var audio = payload && payload.audioBackend;
    if (['auto', 'pulse', 'omx', 'omx24'].indexOf(audio) >= 0) audioBackend = audio;
    var quality = payload && payload.mirrorQuality;
    if (['auto', 'hd60', 'qhd60', 'fit60', 'uhd30', 'hevc60', 'wide59', 'hevc51', 'full42', 'adaptive', 'hevc30'].indexOf(quality) >= 0 && quality !== mirrorQuality)
        mirrorQuality = quality;
    var md = payload && payload.mode;
    if (CLASSIC_AVAILABLE && payload && typeof payload.classicMusic === 'boolean')
        classicMusic = payload.classicMusic;
    if (typeof md === 'string' && /^(ap1|ap2|hybrid)$/.test(md) && md !== mode) {
        mode = md;
        changed = true;
    }
    if (typeof pw === 'string' && /^[A-Za-z0-9]{0,32}$/.test(pw) && pw !== password) {
        password = pw;
        changed = true;
    }
    var m = payload && payload.idleOff;
    if (typeof m === 'number' && [0, 15, 30, 60, 120, 240].indexOf(m) >= 0 && m !== idleOff) {
        idleOff = m;
        changed = true;
    }
    return changed;
}

var HOME_APPS = '/tmp/rpiplay-homekit-apps.json';
function homeCatalog() {
    try {
        var st = fs.lstatSync(HOME_APPS);
        if (!st.isFile() || st.uid !== 0 || st.size > 262144) return null;
        var apps = JSON.parse(fs.readFileSync(HOME_APPS, 'utf8'));
        return Array.isArray(apps) ? apps : null;
    } catch (e) { return null; }
}
service.register('homekitApps', function (message) {
    function fail() { message.respond({returnValue:false}); }
    if (message.sender !== 'com.rpiplay.airplay') return fail();
    var apps = homeCatalog();
    if (!apps) return fail();
    var path = DATA + '/homekit-apps.json', tmp = path + '.' + process.pid;
    var selected = message.payload && message.payload.selected;
    try {
        if (selected !== undefined) {
            if (!Array.isArray(selected) || selected.length > 32 || !dataDir()) return fail();
            var allowed = apps.map(function (a) { return a.AppID; });
            if (selected.some(function (id) { return allowed.indexOf(id) === -1; })) return fail();
            try { fs.unlinkSync(tmp); } catch (ignore) {}
            fs.writeFileSync(tmp, JSON.stringify(selected), {mode:384,flag:'wx'});
            fs.renameSync(tmp, path);
        } else {
            selected = fs.existsSync(path) ? JSON.parse(fs.readFileSync(path,'utf8')) : [];
        }
        if (!Array.isArray(selected)) return fail();
        message.respond({returnValue:true,apps:apps.map(function (a) {
            return {id:a.AppID,title:a.Name,enabled:selected.indexOf(a.AppID) >= 0};
        })});
    } catch (e) { fail(); }
});

function rootPolicy(pid) {
    if (!pid) return null;
    try {
        var path = '/tmp/rpiplay-policy', st = fs.lstatSync(path);
        if (!st.isFile() || st.uid !== 0 || st.size > 80) return null;
        var fields = /^(\d+) (open|pin|pin-always|password|-) (ap1|ap2|hybrid|-) ([01])(?: ([01x-]))?$/.exec(
            fs.readFileSync(path, 'utf8').trim());
        if (fields && fields[1] === String(pid)) return {
            access: fields[2] === '-' ? null : fields[2],
            mode: fields[3] === '-' ? null : fields[3],
            passwordLocked: fields[4] === '1',
            classic: fields[5] === '1' || fields[5] === '0' ? fields[5] === '1' : null,
            classicUnavailable: fields[5] === 'x'
        };
    } catch (ignore) {}
    return null;
}

function status() {
    var rooted = rootedRpiplay();
    return {
        returnValue: true,
        mode: rooted ? 'root' : (child ? 'service' : 'off'),
        running: !!(rooted || child),
        rootPolicy: rootPolicy(rooted),
        homekit: !!rooted && !!homeCatalog(),
        name: rooted ? null : name,
        pid: rooted ? Number(rooted) : (child ? child.pid : null),
        busCalls: calls,
        access: access,
        airplayMode: mode,
        mirrorQuality: mirrorQuality,
        audioBackend: audioBackend
    };
}

service.register('start', function (message) {
    var asked = message.payload && message.payload.name;
    if (typeof asked === 'string' && asked.trim()) name = asked.trim().slice(0, 63);
    var changed = takeSettings(message.payload);
    if (rootedRpiplay()) {
        if (!writeRootedConf(null))
            return message.respond({ returnValue: false, errorText: 'Could not save receiver settings.' });
        return message.respond(status());
    }
    if (!child && waitingForRoot())
        return message.respond({ returnValue: false, waitingForRoot: true, errorText: 'Waiting for the root receiver.' });
    var saved = writeAudioBackend();
    if (!writeChoice('mirror-quality', mirrorQuality)) saved = false;
    if (changed && child) child.kill();   /* restarts with the new settings */
    wanted = true;
    holdOpen();
    if (!child && !restartTimer) spawnRpiplay();
    if (!saved) return message.respond({ returnValue: false, errorText: 'Could not save receiver settings.' });
    message.respond(status());
});

/* Forget every paired device: each must enter a code again */
service.register('forget', function (message) {
    takeSettings(message.payload);     /* the app's current settings, kept */
    if (rootedRpiplay()) {
        var ok = writeRootedConf(String(Date.now()));
        return message.respond({ returnValue: ok });
    }
    function clearPairings() {
        var cleared = true;
        ['paired', 'hap-pairs'].forEach(function (file) {
            try { fs.unlinkSync(DATA + '/' + file); } catch (e) {
                if (e.code !== 'ENOENT') cleared = false;
            }
        });
        note(cleared ? 'paired devices forgotten' : 'could not clear all paired devices');
        message.respond({ returnValue: cleared });
    }
    // Let the current writer exit before clearing its records. The normal
    // exit handler schedules a restart with the existing settings.
    if (!child) return clearPairings();
    var current = child;
    current.once('exit', clearPairings);
    if (!current.kill()) {
        current.removeListener('exit', clearPairings);
        message.respond({ returnValue: false });
    }
});

/* Screen off now, AirPlay stays on. Only the rooted rpiplay can do it. */
service.register('screenOff', function (message) {
    if (!rootedRpiplay())
        return message.respond({ returnValue: false, errorText: 'Turning the screen off needs a rooted TV.' });
    try {
        fs.writeFileSync(SCREEN_REQUEST, '1', { flag: 'wx' });
    } catch (e) {
        if (e.code !== 'EEXIST')
            return message.respond({ returnValue: false, errorText: 'Could not ask AirPlay: ' + e.message });
    }
    message.respond({ returnValue: true });
});

/* Restart the TV, offered when LG's media pipeline is stuck. rpiplay (root)
 * honours the request only while it is showing that message. */
service.register('restartTv', function (message) {
    if (!rootedRpiplay())
        return message.respond({ returnValue: false, errorText: 'Restarting the TV needs a rooted TV.' });
    try {
        fs.writeFileSync('/tmp/rpiplay-reboot', '1', { flag: 'wx' });
    } catch (e) {
        if (e.code !== 'EEXIST') return message.respond({ returnValue: false, errorText: e.message });
    }
    message.respond({ returnValue: true });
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
