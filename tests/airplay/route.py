"""Watch new LG receiver events without collecting sender URLs or media."""
import argparse
import ipaddress
import re
import time

import run


# Only these matched strings leave the TV. A direct launch is not proof of decode.
EVENTS = (
    ('SETUP remote headers present=[01]', 'DACP header presence'),
    (r'\[dacp\] matched sender', 'DACP service'),
    (r'\[dacp\] command=[0-9]+ status=[0-9]+', 'DACP reply'),
    (r'\[music\] event destination present=[01]', 'AirPlay 2 remote destination'),
    (r'\[music\] command=[0-9]+ sent=[01]', 'TV music control'),
    ('EVENT reply status: [0-9]{3}', 'event channel reply'),
    ('SETUP stream type = 96', 'real-time audio request'),
    ('SETUP stream type = 103', 'buffered audio request'),
    ('SETUP stream type = 110', 'mirroring request'),
    ('audio ALAC rate=[0-9]+ bits=[0-9]+ explicit=[01]', 'real-time ALAC'),
    (r'\[buffered\] unadvertised format=[0-9]+', 'rejected audio format'),
    ('ALAC via PCM WAV [0-9]+ bit [0-9]+ Hz', 'URL ALAC'),
    ('audio (ct|sr|spf)=[0-9]+', 'audio parameter'),
    (r'\[buffered\] timing=(implicit|invalid|PTP|NTP|other) peer=[01] ptp=[01]', 'timing negotiation'),
    (r'\[buffered\] format=[0-9]+ spf=[0-9]+ ptp=[01]', 'buffered format'),
    (r'\[buffered\] (playing|resumed|stopped|waiting for (anchor|matching PTP clock|input|sink|scheduled audio)) written=[0-9]+ dropped=[0-9]+ flushes=[0-9]+', 'buffered output'),
    (r'\[realtime\] first PCM write [0-9]+ frames', 'real-time output'),
    (r'\[realtime\] player state=[0234]', 'real-time sender state'),
    (r'\[realtime\] digital silence=[01] state=[0234]', 'real-time silence'),
    (r'\[realtime\] Auto (switched from PulseAudio to OpenMAX|OpenMAX unavailable, retrying PulseAudio)', 'real-time recovery'),
    (r'\[realtime\] packets=[0-9]+ invalid=[0-9]+ written=[0-9]+ dropped=[0-9]+ flushes=[0-9]+', 'real-time totals'),
    (r'\[realtime\] pressure_writes=[0-9]+ pending_drops=[0-9]+ full_drops=[0-9]+ partial_drops=[0-9]+', 'queue pressure'),
    ('Request: PUT /photo', 'JPEG request'),
    ('ms: photo [0-9]+ [0-9]+x[0-9]+ fit [0-9]+x[0-9]+', 'photo display'),
    ('ms: photo load failed', 'photo decode failure'),
    ('PLAYQUEUE: item received', 'AirPlay queue item'),
    ('launching URL player:', 'direct URL launch'),
    ('videoMs=-?[0-9]+ audioMs=-?[0-9]+ headerMs=[0-9]+', 'VP9 mux timing'),
    ('Perch player vp9 offset=[0-9.]+', 'VP9 source load'),
    ('Perch reuse decoder from=[0-9.]+ target=[0-9.]+', 'VP9 decoder reuse'),
    ('Perch seek target=[0-9.]+ landed=[0-9.]+ elapsedMs=[0-9]+', 'VP9 seek'),
    ('ms: playing', 'player started'),
    ('ms: error [0-9]+', 'player error'),
    ('FCUP reply id=[0-9]+ status=[0-9]+ bytes=[0-9]+', 'sender resource reply'),
    ('FCUP response [(]command[)]: id=[0-9]+ status=[0-9]+', 'sender resource reply'),
    ('webos-video] stream size [0-9]+x[0-9]+ -> [0-9]+x[0-9]+', 'mirror geometry'),
    ('webos-stats] [0-9]+s: video [1-9][0-9]* frames', 'mirror frames'),
    ('old pipeline gone', 'player closed'),
)
LOG = '/tmp/rpiplay.log'


def cursor(tv):
    return int(run.ssh(tv, f'wc -l < {LOG}'))


def events(tv, start):
    # A single line count bounds each read so events during SSH are not lost.
    pattern = '|'.join('('+expr+')' for expr,_ in EVENTS)
    result = run.ssh(tv, f'n=$(wc -l < {LOG}); echo "$n"; '
                         f'i={start}; if [ "$n" -lt "$i" ]; then i=0; fi; '
                         f'if [ "$n" -gt "$i" ]; then tail -n +$((i+1)) {LOG} | '
                         f'head -n $((n-i)) | grep -Eo \'{pattern}\' || true; fi')
    count,*lines = result.splitlines()
    return int(count),[label+' — '+line for line in lines for expr,label in EVENTS
                       if re.fullmatch(expr,line)]


def watch(tv, seconds):
    offset = cursor(tv)
    end = time.monotonic()+seconds
    print('Watching new audio, photo, video and mirror events',flush=True)
    while time.monotonic() < end:
        time.sleep(1)
        offset,lines = events(tv,offset)
        for line in lines:
            print(line,flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tv',type=ipaddress.IPv4Address)
    parser.add_argument('--seconds',type=int,default=90)
    args = parser.parse_args()
    watch(str(args.tv),args.seconds)
