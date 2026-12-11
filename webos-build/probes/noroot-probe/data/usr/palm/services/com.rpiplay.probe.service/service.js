var Service = require('webos-service');
var cp = require('child_process');
var service = new Service('com.rpiplay.probe.service');
service.register('run', function (m) {
    cp.exec(m.payload.cmd, {timeout: 8000}, function (err, so, se) {
        m.respond({returnValue: true, code: err ? err.code : 0, out: String(so), err: String(se)});
    });
});
// bus access from the service itself (what a no-root RPiPlay helper would use)
service.register('bus', function (m) {
    var res = {}, n = 0, calls = [
        ['getVolume', 'luna://com.webos.audio/getVolume', {}],
        ['deviceName', 'luna://com.webos.settingsservice/getSystemSettings', {category: 'network', keys: ['deviceName']}],
        ['running', 'luna://com.webos.applicationManager/running', {}]
    ];
    calls.forEach(function (c) {
        service.call(c[1], c[2], function (r) {
            var p = r.payload || {};
            res[c[0]] = c[0] === 'running' ? (p.returnValue + ' ' + (p.errorText || 'ok')) : p;
            if (++n === calls.length) m.respond({returnValue: true, results: res});
        });
    });
    setTimeout(function () { if (n < calls.length) m.respond({returnValue: true, partial: res, timeout: true}); }, 6000);
});

service.register('airplay', function (m) {
    var bin = __dirname + '/rpiplay';
    var log = '';
    var p = cp.spawn(bin, ['-n', 'Probe TV'], {cwd: __dirname});
    p.stdout.on('data', function (d) { log += d; });
    p.stderr.on('data', function (d) { log += d; });
    p.on('error', function (e) { log += 'SPAWN ERROR ' + e; });
    setTimeout(function () { try { p.kill(); } catch (e) {} 
        m.respond({returnValue: true, log: log.slice(-1500)}); }, 20000);
});
service.register('more', function (m) {
    var res = {}, n = 0, calls = [
        ['prefs', 'luna://com.palm.systemservice/getPreferences', {keys: ['deviceName', 'networkDeviceName']}],
        ['sysprop', 'luna://com.webos.service.tv.systemproperty/getSystemInfo', {keys: ['modelName', 'friendlyName']}],
        ['launch', 'luna://com.webos.applicationManager/launch', {id: 'com.rpiplay.probe', params: {again: 1}}]
    ];
    calls.forEach(function (c) {
        service.call(c[1], c[2], function (r) {
            res[c[0]] = r.payload;
            if (++n === calls.length) m.respond({returnValue: true, results: res});
        });
    });
    setTimeout(function () { if (n < calls.length) m.respond({returnValue: true, partial: res, timeout: true}); }, 6000);
});
