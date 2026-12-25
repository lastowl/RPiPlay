// Preloaded by test_https.py: public servers and curl, without a network.
'use strict';
var cp = require('child_process'), dns = require('dns'), fs = require('fs'), events = require('events'), stream = require('stream');
var web = JSON.parse(fs.readFileSync(process.env.FAKE_WEB)), real = cp.spawn;
dns.resolve4 = function (host, cb) {
    fs.appendFileSync(process.env.FAKE_LOG, 'dns ' + host + '\n');
    setImmediate(function () { web.dns[host] ? cb(null, web.dns[host]) : cb(Error('no host')); });
};
cp.spawn = function (cmd, args, options) {
    if (!/curl$/.test(cmd)) return real(cmd, args, options);
    var c = new events.EventEmitter(), text = '';
    c.stdout = new stream.PassThrough();
    c.kill = function () {};
    var input = new stream.PassThrough();
    c.stdio = [input];
    input.on('data', function (d) { text += d; });
    input.on('end', function () {
        var src = /url = "(.*)"/.exec(text)[1], page = web.pages[src] || {code: 404, body: 'no'};
        fs.appendFileSync(process.env.FAKE_LOG, 'get ' + src + ' ' + args[args.indexOf('--resolve') + 1] + '\n');
        var body = page.file ? fs.readFileSync(page.file) : new Buffer(page.body || '');
        c.stdout.end(Buffer.concat([body, new Buffer('\n' + (page.code || 200) + ' ' + (page.to || ''))]));
        c.stdout.on('end', function () { c.emit('close', 0); });
    });
    return c;
};
