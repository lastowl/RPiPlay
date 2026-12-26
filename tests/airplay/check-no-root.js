// The app's service on a TV without root, and on a rooted TV that is starting.
const fs = require('fs'), vm = require('vm'), assert = require('assert');
const {EventEmitter} = require('events');
const code = fs.readFileSync(__dirname+'/../../webos-build/service/service.js','utf8');

function tv({marker=null, uptime=30, rooted=false}={}) {
    const methods = {}, spawned = [];
    const fake = {
        readdirSync: () => rooted ? ['555'] : [],
        lstatSync: p => {
            if (p === '/media/internal/.rpiplay-rooted' && marker) return {uid:marker.uid, isFile:()=>!marker.link};
            throw Object.assign(new Error('ENOENT'),{code:'ENOENT'});
        },
        readFileSync: p => {
            if (p === '/proc/uptime') return uptime + ' 1.00\n';
            if (p === '/proc/555/comm') return 'rpiplay\n';
            if (p === '/proc/555/status') return 'Name:\trpiplay\nUid:\t0\t0\t0\t0\n';
            throw new Error('ENOENT');
        },
        mkdirSync(){}, statSync: () => ({isDirectory:()=>true}), unlinkSync(){}, writeFileSync(){}, renameSync(){}
    };
    const cp = {spawn(bin,args,opts) {
        const p = new EventEmitter();
        const stream = () => Object.assign(new EventEmitter(),{setEncoding(){},write(){}});
        p.stdout = stream(); p.stderr = stream(); p.stdio = [null,p.stdout,p.stderr,stream()];
        p.pid = 900 + spawned.length; p.kill = () => { p.killed = true; return true; };
        spawned.push({env:opts.env,process:p});
        return p;
    }};
    const box = {__dirname:'/svc', process:{env:{},pid:1}, setTimeout:fn=>{box.restart=fn;return 1;}, clearTimeout(){},
        require: n => n === 'fs' ? fake : n === 'child_process' ? cp :
            function () { this.register = (name,fn) => { methods[name] = fn; }; }};
    vm.runInNewContext(code,box);
    return {spawned, box, call(name,payload) { let r; methods[name]({payload,respond:x=>{r=x;}}); return r; }};
}

let t = tv();
let r = t.call('start',{mode:'hybrid'});
assert(r.returnValue && r.mode === 'service' && r.airplayMode === 'hybrid');
assert.strictEqual(t.spawned[0].env.RPIPLAY_MODE,'hybrid');
r = t.call('start',{mode:'ap1'});
assert.strictEqual(r.airplayMode,'ap1');
assert(t.spawned[0].process.killed);
t.spawned[0].process.emit('exit',0,null); t.box.restart();
assert.strictEqual(t.spawned[1].env.RPIPLAY_MODE,'ap1');
console.log('PASS starts without root in the mode that was picked');

t = tv({marker:{uid:0}});
r = t.call('start',{mode:'hybrid'});
assert(!r.returnValue && r.waitingForRoot && !t.spawned.length);
assert(tv({marker:{uid:0},uptime:121}).call('start',{}).returnValue);
assert(tv({marker:{uid:5000}}).call('start',{}).returnValue);
assert(tv({marker:{uid:0,link:true}}).call('start',{}).returnValue);
t = tv({marker:{uid:0},rooted:true});
r = t.call('start',{mode:'hybrid'});
assert(r.returnValue && r.mode === 'root' && r.airplayMode === 'hybrid' && !t.spawned.length);
console.log('PASS waits for the root receiver only while a rooted TV starts');
