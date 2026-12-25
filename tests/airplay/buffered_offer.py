"""Compare a temporary buffered receiver with the idle, supervised LG test installation."""
import argparse
import http.client
import ipaddress
from pathlib import Path
import plistlib
import re
import subprocess as sp
import time
import tempfile

import run
from mirror_clock import SSH

BITS = 3 << 40


def read_offer(tv, expected_version=None):
    c = http.client.HTTPConnection(tv, 7000, timeout=3)
    try:
        c.request('GET','/info')
        r = c.getresponse()
        if r.status != 200:
            raise RuntimeError(f'Unexpected info response {r.status}')
        info = plistlib.loads(r.read())
    finally:
        c.close()
    txt = info['txtAirPlay']
    values = {}
    while txt:
        size = txt[0]
        if size >= len(txt):
            raise ValueError('truncated TXT')
        key, _, value = txt[1:size+1].partition(b'=')
        values[key] = value
        txt = txt[1+size:]
    if expected_version and (info.get('sourceVersion') != expected_version or
                             values.get(b'srcvers') != expected_version.encode()):
        raise RuntimeError('Source version did not match in /info and TXT')
    # Legacy receivers advertise only the low feature word.
    low, sep, high = values[b'features'].partition(b',')
    advertised = int(low,16) | ((int(high,16) << 32) if sep else 0)
    formats = [item['audioOutputFormats'] for item in info['audioFormats'] if item['type']==103]
    return info['name'], (info['features'], advertised, formats)


def offer(tv):
    return read_offer(tv)[1]


def expected_offer(original, alac, alac_only=False, peersx=False):
    features, txt, formats = original
    if features != txt or features & BITS != (BITS if formats else 0):
        raise RuntimeError('Inconsistent installed audio offer')
    mask = 0x3c0000 if alac_only else (0xfc0000 if alac else 0xc00000)
    bits = BITS | (1 << 52 if peersx else 0)
    return features | bits, txt | bits, [mask]


# This harness targets the existing open, hybrid lab profile only. Run under
# one SSH connection. EOF, timeout or a signal returns ownership to the
# existing supervisor. Never replace the installed files or edit settings.
LAUNCH = r"""
set -eu
cd "$1"
p=$(pidof rpiplay)
test "$(readlink /proc/$p/exe)" = /media/developer/apps/usr/palm/services/com.rpiplay.airplay.service/rpiplay
parent=$(awk '/^PPid:/{print $2}' /proc/$p/status)
tr '\000' ' ' </proc/$parent/cmdline | grep -q '/com.rpiplay.airplay/rpiplay-start.sh '
for value in access=open mode=hybrid profile=mirror; do
    key=${value%=*}
    test "$(grep "^$key=" /media/developer/persist/rpiplay.conf | tail -1)" = "$value"
done
test -s /media/developer/persist/rpiplay-key.pem
connections=$(netstat -nt)
if echo "$connections" | grep -q ':700[01] .*ESTABLISHED'; then echo busy; exit 1; fi
if pactl list short sink-inputs | grep -q .; then echo audio-busy; exit 1; fi
child=
finish() {
    trap - EXIT INT TERM HUP
    if test -n "$child"; then
        kill "$child" 2>/dev/null || true
        sleep 2
        if test "$(readlink /proc/$child/exe || true)" = "$PWD/probe"; then
            kill -KILL "$child" 2>/dev/null || true
        fi
    fi
    kill -CONT "$parent"
}
trap finish EXIT
trap 'exit 1' INT TERM HUP
kill -STOP "$parent"
kill "$p"
for n in 1 2 3 4 5; do
    test -e /proc/$p/exe || break
    sleep 1
done
if test -e /proc/$p/exe; then exit 1; fi
export RPIPLAY_ACCESS=open RPIPLAY_MODE=hybrid RPIPLAY_PROFILE=mirror RPIPLAY_BUFFERED_AUDIO=1
export RPIPLAY_MUSIC_VERSION_TEST="$3"
export RPIPLAY_BUFFERED_ALAC_ONLY="$4"
export RPIPLAY_PEERSX_TEST="$5"
if [ "$6" = 1 ]; then export RPIPLAY_PTP_RTT=1; fi
if [ "$9" = 1 ]; then export RPIPLAY_RELOCK_TEST=1; fi
if [ "$8" = 1 ]; then export RPIPLAY_PTP_TRACE=1 RPIPLAY_PTP_BRIDGE_TEST="$7"; fi
export RPIPLAY_KEYFILE=/media/developer/persist/rpiplay-key.pem
./probe -n 'LG Music Test' >log 2>&1 </dev/null &
child=$!
read -t "$2" done || true
"""


def wait_offer(tv, name):
    for _ in range(25):
        try:
            current, value = read_offer(tv)
            if current == name:
                return value
        except (OSError, http.client.HTTPException):
            pass
        time.sleep(.5)
    raise RuntimeError('Expected receiver did not start')


def check_mac_timing(log, version_test):
    timing = re.findall(r'^\[buffered\] timing=(\w+) peer=[01] ptp=([01])$', log, re.M)
    expected = ('PTP', '1') if version_test else ('NTP', '0')
    if timing != [expected]:
        raise RuntimeError(f'Expected timing {expected}, observed {timing}')
    if version_test and not re.search(r'^ptp: clock locked, samples=[0-9]+$', log, re.M):
        raise RuntimeError('PTP requested without receiver clock lock')
    streams = re.findall(r'^SETUP stream type = ([0-9]+)$', log, re.M)
    writes = re.search(r'^\[buffered\] (playing|resumed) written=[1-9][0-9]* ', log, re.M)
    print('PASS Mac timing', expected[0], 'stream requests', streams,
          'buffered output', 'observed' if '103' in streams and writes else 'unverified')


def mac_audio(peer=None, peer_kind="Apple TV", peer_first=False):
    import quicktime
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp)/'AVPlayerProbe'
        clip = Path(tmp)/'silence.m4a'
        sp.run(['swiftc', Path(__file__).with_name('AVPlayerProbe.swift'), '-o', binary],
               check=True, timeout=30)
        sp.run(['ffmpeg','-v','error','-f','lavfi','-i','anullsrc=r=48000:cl=stereo',
                '-t','90','-c:a','alac','-sample_fmt','s32p',clip],check=True,timeout=10)
        with sp.Popen([binary,clip.as_uri(),'--audio'] + (['--group',str(Path(tmp)/'ready')] if peer else [])) as sender:
            try:
                time.sleep(2)
                if peer:
                    try:
                        quicktime.group_trial(sender.pid, peer, Path(tmp)/'ready', peer_kind, peer_first)
                    except RuntimeError:
                        # Keep the LG route alive long enough to observe recovery.
                        time.sleep(8)
                        raise
                else:
                    quicktime.pick('LG Music Test','RPiPlay AVPlayer probe','AVPlayerProbe')
                if sender.wait(timeout=45 if peer else 25):
                    raise RuntimeError('AVPlayer did not select the route')
            finally:
                if sender.poll() is None:
                    sender.terminate()


def check_extended_peers(log):
    accepted = re.findall(r'^\[buffered\] SETPEERSX extra=(\d+)$', log, re.M)
    if not accepted or '[buffered] SETPEERSX ignored' in log:
        raise RuntimeError('Extended timing peers were not accepted')
    print('PASS SETPEERSX, extra IPv4 peers', [int(n) for n in accepted])


def grouped_write(log, method):
    active = grouped = False
    for line in log.splitlines():
        match = re.fullmatch(r'\[buffered\] '+method+r' extra=(\d+)', line)
        if match:
            grouped = int(match[1]) > 0
        if line.startswith('SETUP stream type = '):
            active = line == 'SETUP stream type = 103'
        if line.startswith(('[buffered] teardown', '[buffered] stopped', '[buffered] timing=')):
            active = grouped = False
        if active and grouped:
            if re.match(r'\[buffered\] (playing|resumed) written=[1-9]\d* ', line):
                return True
    return False


def grouped_recovery_frames(log):
    """Compare counters within a single uninterrupted peer membership."""
    active = grouped = translated = False
    baseline = None
    for line in log.splitlines():
        if line.startswith(('[buffered] timing=', 'SETUP stream type = ')):
            active = line == 'SETUP stream type = 103'
            if not active:
                grouped = False
            baseline = None
        peer = re.fullmatch(r'\[buffered\] SETPEERSX? extra=(\d+)', line)
        if peer:
            grouped = int(peer[1]) > 0
            if not grouped:
                baseline = None
        if not (active and grouped):
            continue
        flush = re.match(r'\[buffered\] flush: clock unavailable written=(\d+) ', line)
        if flush:
            baseline = int(flush[1])
            translated = False
        recovery = re.fullmatch(r'\[buffered\] clock reacquired translated=([01])(?: gap_ms=\d+ written=(\d+))?',line)
        if recovery:
            translated = recovery[1] == '1'
            if recovery[2] is not None:
                baseline = int(recovery[2])
        if line.startswith(('[buffered] accepted SETRATEANCHORTIME', '[buffered] accepted FLUSHBUFFERED')):
            baseline = None
        stop = re.match(r'\[buffered\] stopped written=(\d+) ', line)
        if stop:
            if baseline is not None and translated and int(stop[1]) > baseline:
                return int(stop[1])-baseline
            active = grouped = False
    return 0


def holdover_writes(log):
    """Count frames written inside each lock gap, excluding restarts."""
    grouped = active = False
    start = None
    for line in log.splitlines():
        match = re.fullmatch(r'\[buffered\] SETPEERSX? extra=(\d+)',line)
        if match:
            grouped = int(match[1]) > 0
            start = None
        if line.startswith(('SETUP stream type = ', '[buffered] timing=', '[buffered] teardown', '[buffered] stopped')):
            active = line == 'SETUP stream type = 103'
            if not active:
                grouped = False
            start = None
        if not active:
            continue
        if line.startswith(('[buffered] flush:', '[buffered] accepted ')):
            start = None
        before = re.match(r'\[buffered\] clock holdover written=(\d+) ',line)
        if before:
            start = int(before[1])
        after = re.fullmatch(r'\[buffered\] clock reacquired translated=[01] gap_ms=(\d+) written=(\d+)',line)
        if after and start is not None:
            count = int(after[2])-start
            if count > 0:
                yield grouped, int(after[1]), count
            start = None


def external_group_result(log):
    """Report observed setup and membership without inferring audible playback."""
    streams = re.findall(r'^SETUP stream type = (\d+)$', log, re.M)
    peers = re.findall(r'^\[buffered\] SETPEERSX? extra=(\d+)$', log, re.M)
    if not streams:
        return 'No audio stream setup observed'
    if '103' not in streams:
        return 'No buffered audio setup. Stream types observed: ' + ', '.join(streams)
    gaps = list(holdover_writes(log))
    if any(grouped for grouped, _, _ in gaps):
        return 'Clock holdover writes: ' + ', '.join(
            f'{"grouped" if grouped else "solo"} {count} frames in {ms} ms'
            for grouped, ms, count in gaps)
    frames = grouped_recovery_frames(log)
    if frames:
        return f'Grouped output wrote {frames} more frames after clock recovery without a new anchor'
    if grouped_write(log, 'SETPEERSX?'):
        return 'Buffered writes started or resumed with a peer present. Check audible sync separately'
    if not any(int(n) for n in peers):
        return 'Buffered setup observed without a confirmed extra peer'
    return 'Peer reported. No new write-start event while grouped. Continuous playback requires separate confirmation'


def check_group_changes(log, peersx):
    """Require an admitted IPv4 peer and its later removal in this session."""
    method = 'SETPEERSX' if peersx else 'SETPEERS'
    counts = [int(v) for v in re.findall(r'^\[buffered\] '+method+r' extra=(\d+)$',log,re.M)]
    if not counts or not max(counts) or counts[-1] != 0 or f'[buffered] {method} ignored' in log:
        raise RuntimeError(f'No confirmed peer join and leave via {method}, counts {counts}')
    print('PASS peer join and leave', method, counts)


def check_group_output(log, peersx):
    """Count writes only while an admitted peer is still present."""
    method = 'SETPEERSX' if peersx else 'SETPEERS'
    if grouped_write(log, method):
        print('PASS type 103 output started or resumed with peer present')
        return
    raise RuntimeError('No confirmed type 103 output with a peer present')


def buffered_writes(log):
    """Pair each type 103 selection with its own first successful write."""
    pending = None
    for line in log.splitlines():
        if line.startswith(('SETUP stream type = ', '[buffered] teardown', '[buffered] stopped')):
            pending = None
        match = re.fullmatch(r'\[buffered\] format=(\d+) spf=\d+ ptp=[01]', line)
        if match:
            pending = int(match[1])
        if pending and re.match(r'\[buffered\] (playing|resumed) written=[1-9]\d* ', line):
            yield pending
            pending = None


def exercise(tv, binary, seconds, alac, version_test=False, mac=False, alac_only=False, peersx=False, mac_peer=None, peer_kind="Apple TV", bridge=False, peer_first=False, trace=False, relock=False):
    if relock and (not trace or mac):
        raise ValueError('--relock requires --trace with an external sender')
    if trace and not (mac or seconds):
        raise ValueError('--trace requires --seconds or --mac-audio')
    if peer_first and not mac_peer:
        raise ValueError('--peer-first requires a grouped Mac trial')
    if bridge and not mac_peer:
        raise ValueError('--clock-bridge requires a grouped Mac trial')
    if mac_peer is not None and (not mac or not version_test or
                                 mac_peer.strip().casefold() in ('', 'lg music test')):
        raise ValueError('--mac-peer requires --mac-audio --version-test and a distinct route name')
    if mac:
        seconds = 125 if mac_peer else 90
    installed, original = read_offer(tv)
    if installed == 'LG Music Test' or (mac_peer and mac_peer.casefold() == installed.casefold()):
        raise RuntimeError('Test name already in use')
    expected = expected_offer(original, alac, alac_only, peersx)
    log = None
    ssh = SSH+['root@'+tv]
    path = run.ssh(tv,'mktemp -d /tmp/rpiplay-offer.XXXXXX')
    if not re.fullmatch('/tmp/rpiplay-offer[.][A-Za-z0-9]{6}',path):
        raise RuntimeError('Invalid stage path')
    try:
        for name, content in [('probe',binary.read_bytes()),('launch',LAUNCH.encode())]:
            sp.run(ssh+[f'cd {path} && cat >{name} && chmod 700 {name}'],input=content,timeout=30,check=True)
        with sp.Popen(ssh+[f'sh {path}/launch {path} {seconds+25} {int(version_test)} {int(alac_only)} {int(peersx)} {int(mac)} {int(bridge)} {int(mac or trace)} {int(relock)}'],stdin=sp.PIPE) as proc:
            try:
                current = wait_offer(tv, 'LG Music Test')
                if current != expected:
                    raise RuntimeError(f'Unexpected offer {current}, expected {expected}')
                print('PASS LG Music Test',hex(current[0]),hex(current[1]),hex(current[2][0]),flush=True)
                version = '377.25.06' if version_test else '220.68'
                read_offer(tv, version)
                print('Verified version', version, flush=True)
                if mac:
                    mac_audio(mac_peer, peer_kind, peer_first)
                    time.sleep(1)
                elif seconds:
                    time.sleep(seconds)
            finally:
                proc.stdin.close()
                proc.wait(timeout=seconds+35)
                if seconds:
                    print(run.ssh(tv, f"grep -Eo '^Request: (SETPEERSX?|SETRATEANCHORTIME|FLUSHBUFFERED|RECORD|TEARDOWN)' {path}/log | tail -20"))
                    log = run.ssh(tv, f"grep -E '^(SETUP stream type = |\\[webos-audio\\] (TV volume|TV muted|TV unmuted|iOS volume)|audio ALAC rate=|audio (ct|sr|spf)=|raop_rtp (ALAC|dropped)|\\[realtime\\]|ptp: |\\[buffered\\])' {path}/log | tail -1500")
                    print(log)
    finally:
        run.ssh(tv,f'cd {path} && rm -f probe launch log && rmdir {path}')
        if wait_offer(tv, installed) != original:
            raise RuntimeError('Original offer changed')
        print('PASS installed receiver restored')
    if trace and not mac:
        print('External sender:', external_group_result(log))
    if mac:
        check_mac_timing(log, version_test)
        if peersx and version_test:
            check_extended_peers(log)
        if mac_peer:
            check_group_changes(log, peersx)
            check_group_output(log, peersx)
    if alac_only and log is not None:
        written = list(buffered_writes(log))
        allowed = {1 << bit for bit in range(18, 22)}
        if not allowed.issuperset(written):
            raise RuntimeError('Unexpected format in ALAC-only trial')
        print('Buffered ALAC writes', [hex(mask) for mask in written] or 'unverified')


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('tv',type=ipaddress.IPv4Address)
    cli.add_argument('binary',type=Path)
    cli.add_argument('--alac', action='store_true', help='Expect AAC and ALAC in the type 103 offer')
    cli.add_argument('--alac-only', action='store_true',
                     help='Temporarily offer only ALAC for type 103 with an ALAC build')
    cli.add_argument('--version-test',action='store_true',help='Use the alternate source version')
    cli.add_argument('--mac-audio',action='store_true',help='Run silent AVPlayer instead of waiting')
    cli.add_argument('--seconds',type=int,default=0,choices=range(301),metavar='0..300')
    cli.add_argument('--peersx',action='store_true',help='Advertise extended timing peer lists in this trial')
    cli.add_argument('--mac-peer',metavar='NAME',help='Add and release an exact TV picker name during a silent Mac PTP trial')
    cli.add_argument('--peer-kind',choices=['Apple TV','TV'],default='Apple TV',help='Require this exact Mac picker icon description')
    cli.add_argument('--clock-bridge',action='store_true',help='Test the measured group clock offset during a Mac group trial')
    cli.add_argument('--peer-first',action='store_true',help='Establish the reference TV route before adding the test receiver')
    cli.add_argument('--trace', action='store_true', help='Trace clock matches during an external sender trial')
    cli.add_argument('--relock', action='store_true', help='Test continuity on a fresh clock with unchanged media anchor')
    args = cli.parse_args()
    exercise(str(args.tv),args.binary,args.seconds,args.alac,args.version_test,args.mac_audio,args.alac_only,args.peersx,args.mac_peer,args.peer_kind,args.clock_bridge,args.peer_first,args.trace,args.relock)
