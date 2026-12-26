#!/bin/sh
# Start RPiPlay on the TV and keep it running (restarted if it exits).
#
# Lives in the com.rpiplay.airplay app dir (installed by the ipk from
# package-app.sh) and runs the bundled binary from bin/ there. Must run in
# the TV's real root filesystem, outside the dev-mode jail, because luna-send
# (used to show the player app) only works there. From a jailed root shell:
#   /proc/1/root/bin/busybox chroot /proc/1/root /bin/sh \
#       /media/developer/apps/usr/palm/applications/com.rpiplay.airplay/rpiplay-start.sh
#
# Called at boot from persist/startup.sh and by tv-run.sh and install-ipk.sh.
#
# Usage: rpiplay-start.sh [stop]
# RPIPLAY_ARGS in the environment adds RPiPlay options (e.g. -d for debug logs).

DIR=$(cd "$(dirname "$0")" && pwd)
# 1.3 and later: the binary is in the app's service, which needs it inside its
# own folder to run RPiPlay without root.
BIN=$DIR/../../services/com.rpiplay.airplay.service/rpiplay
[ -x "$BIN" ] || BIN=$DIR/bin/rpiplay
[ -x "$BIN" ] || BIN=$DIR/rpiplay    # pre-1.1 layout: binary next to the script
LOG=/tmp/rpiplay.log
LOCK=/tmp/rpiplay-start.lock    # held (as a directory) by the running supervisor

# Stops every supervisor and RPiPlay, not just the last one started: copies
# left over from older installs or debug runs all advertise AirPlay and fight
# over the player app.
stop() {
    for p in /proc/[0-9]*; do
        pid=${p#/proc/}
        [ "$pid" = "$$" ] && continue
        case "$(tr '\0' ' ' < $p/cmdline 2>/dev/null)" in
            *rpiplay-start.sh*) kill "$pid" 2>/dev/null ;;
        esac
    done
    pids=$(pidof rpiplay)
    [ -n "$pids" ] && kill $pids && sleep 1
    rm -rf $LOCK
    luna-send -n 1 -w 3000 luna://com.webos.applicationManager/closeByAppId \
        '{"id":"com.rpiplay.airplay"}' < /dev/null > /dev/null 2>&1
}

if [ "$1" = "stop" ]; then
    stop
    exit 0
fi

# One supervisor at a time; tv-run.sh stops the old one first
if ! mkdir $LOCK 2>/dev/null; then
    echo "rpiplay-start.sh is already running (rpiplay-start.sh stop to restart)"
    exit 0
fi

# Tells the app's service to wait for this script when the TV starts. The
# service's jail sees /media/internal but not persist.
marker=/media/internal/.rpiplay-rooted
[ -L "$marker" ] && rm -f "$marker"
[ -f "$marker" ] || : > "$marker"
chown root:root "$marker" 2>/dev/null
chmod 644 "$marker"

# The app's service may run its own RPiPlay without root (opened before this
# started, or restarted by it during an install): two would both advertise.
luna-send -n 1 -w 5000 luna://com.rpiplay.airplay.service/stop '{}' \
    < /dev/null > /dev/null 2>&1

# Advertise under the TV's own network name (Settings > Network > TV Name).
# At boot the settings service may not be up yet, so keep asking for a while.
i=0
while [ $i -lt 60 ]; do
    name=$(luna-send -n 1 -w 3000 luna://com.webos.settingsservice/getSystemSettings \
        '{"category":"network","keys":["deviceName"]}' < /dev/null 2>/dev/null |
        sed -n 's/.*"deviceName": *"\([^"]*\)".*/\1/p')
    [ -n "$name" ] && break
    sleep 2
    i=$((i + 1))
done
[ -n "$name" ] || name="LG TV"
echo "AirPlay name: $name"

# Access settings (who may mirror), read as data and never run:
#   /tmp/rpiplay-app.req      left by the app's service (its jail sees /tmp
#       but not persist); taken within 3 s, valid lines only
#   persist/rpiplay-app.conf  where they are kept (root only); RPiPlay
#       restarts when it changes
#   persist/rpiplay.conf      root-only; any key set here wins
# Keys: access=open|pin|pin-always|password  password=<letters, digits>
#       quality=auto|hd60|qhd60|fit60|uhd30|hevc60|wide59|hevc51|full42|adaptive|hevc30 (screen mirroring only)
#       mode=ap1|ap2|hybrid  (AirPlay dialect; default ap1)
#       classic=0|1  (extra AirPlay 1 music speaker, integrated beta only)
#       forget=<number>  (a new value empties the paired-devices list)
#       idleoff=<minutes>  (screen off after this long with no key or AirPlay; 0 = never)
#       ipv6=0|1  (rpiplay.conf only: also listen on IPv6 and advertise it; default 0)
PERSIST=/media/developer/persist
CLASSIC_AVAILABLE=0
APPCONF=$PERSIST/rpiplay-app.conf
CONF=$PERSIST/rpiplay.conf
PAIRED=$PERSIST/rpiplay-paired
REQ=/tmp/rpiplay-app.req
[ -f "$APPCONF" ] || : > "$APPCONF"
chown root:root "$APPCONF" 2>/dev/null
chmod 600 "$APPCONF"
# webOS opens up modes in this folder (775 after a restart), and the receiver
# ignores a choice that others could write.
for choice_file in audio-backend audio-delay mirror-quality; do
    [ -f "$PERSIST/$choice_file" ] && [ ! -L "$PERSIST/$choice_file" ] && chmod 644 "$PERSIST/$choice_file"
done

take_request() {   # the app's settings, if it left any
    [ -f "$REQ" ] && [ ! -L "$REQ" ] || return 0
    new=$(head -c 1024 "$REQ" | grep -E '^(access|mode|profile|quality|audio|password|forget|idleoff|classic)=[A-Za-z0-9-]{0,40}$' | head -9)
    rm -f "$REQ"
    # Keep live output preferences outside the receiver restart stamp.
    choice=$(printf '%s\n' "$new" | grep -E '^audio=(auto|pulse|omx|omx24)$' | cut -d= -f2 | tail -1)
    new=$(printf '%s\n' "$new" | grep -v '^audio=')
    if [ -n "$choice" ] && { [ -L "$PERSIST/audio-backend" ] || [ ! -f "$PERSIST/audio-backend" ] ||
        [ "$choice" != "$(head -c 8 "$PERSIST/audio-backend" 2>/dev/null)" ]; }; then
        audio_tmp=$(mktemp "$PERSIST/.audio-backend.XXXXXX") || return 1
        printf '%s\n' "$choice" > "$audio_tmp" && mv -f "$audio_tmp" "$PERSIST/audio-backend" || return 1
    fi
    [ "$new" = "$(cat "$APPCONF" 2>/dev/null)" ] || printf '%s\n' "$new" > "$APPCONF"
}

conf_get() {   # conf_get key pattern: last valid value, rpiplay.conf first
    v=$(grep -E "^$1=($2)[[:space:]]*$" "$CONF" 2>/dev/null | tail -1 | sed 's/^[^=]*=//;s/[[:space:]]*$//')
    if [ "${3:-}" != root ] && [ -z "$v" ]; then
        v=$(grep -E "^$1=($2)[[:space:]]*$" "$APPCONF" 2>/dev/null | tail -1 | sed 's/^[^=]*=//;s/[[:space:]]*$//')
    fi
    echo "$v"
}

# Only expose root-controlled choices. Never copy password text into /tmp.
publish_policy() {
    policy_tmp=$(mktemp /tmp/rpiplay-policy.XXXXXX) || return 1
    printf '%s %s %s %s%s\n' "$1" "${root_access:--}" "${root_mode:--}" "$root_password" "$classic_policy" > "$policy_tmp" &&
        chmod 644 "$policy_tmp" && mv -f "$policy_tmp" /tmp/rpiplay-policy && return 0
    rm -f "$policy_tmp"
    return 1
}

save_quality() {   # RPiPlay reads this while it runs
    quality=$(conf_get quality '[a-z0-9]*')
    case "$quality" in auto|hd60|qhd60|fit60|uhd30|hevc60|wide59|hevc51|full42|adaptive|hevc30) ;; *) quality=auto ;; esac
    export RPIPLAY_MIRROR_QUALITY="$quality" RPIPLAY_MIRROR_QUALITY_FILE="$PERSIST/mirror-quality"
    [ ! -L "$PERSIST/mirror-quality" ] && [ "$quality" = "$(head -c 9 "$PERSIST/mirror-quality" 2>/dev/null)" ] && return 0
    quality_tmp=$(mktemp "$PERSIST/.mirror-quality.XXXXXX") || return 1
    printf '%s\n' "$quality" > "$quality_tmp" && mv -f "$quality_tmp" "$PERSIST/mirror-quality" && return 0
    rm -f "$quality_tmp"
    return 1
}

restart_settings() {   # everything that needs a restart: all but the quality
    grep -v '^quality=' "$APPCONF" 2>/dev/null
    echo --
    grep -v '^quality=' "$CONF" 2>/dev/null
}

load_settings() {
    access=$(conf_get access 'open|pin|pin-always|password')
    mode=$(conf_get mode 'ap1|ap2|hybrid')
    export RPIPLAY_AUDIO_BACKEND_FILE="$PERSIST/audio-backend"
    export RPIPLAY_AUDIO_DELAY_FILE="$PERSIST/audio-delay"
    root_access=$(conf_get access 'open|pin|pin-always|password' root)
    root_mode=$(conf_get mode 'ap1|ap2|hybrid' root)
    root_password=0
    if [ -n "$(conf_get password '[A-Za-z0-9]{1,32}' root)" ]; then root_password=1; fi
    save_quality || unset RPIPLAY_MIRROR_QUALITY_FILE
    profile=$(conf_get profile 'mirror|tv|video')
    password=$(conf_get password '[A-Za-z0-9]{1,32}')
    if [ "$access" = password ] && [ -z "$password" ]; then
        access=pin
        [ -z "$root_access" ] || root_access=pin
    fi
    forget=$(conf_get forget '[0-9]{1,20}')
    idleoff=$(conf_get idleoff '[0-9]{1,4}')
    dial=$(conf_get dial '0|1')
    export RPIPLAY_ACCESS="${access:-pin}" RPIPLAY_MODE="${mode:-ap1}" RPIPLAY_PROFILE="${profile:-mirror}" RPIPLAY_PASSWORD="$password" RPIPLAY_IDLE_OFF="${idleoff:-0}" RPIPLAY_DIAL="${dial:-0}"
    ipv6=$(conf_get ipv6 '0|1' root)
    export RPIPLAY_IPV6="${ipv6:-0}"
    export RPIPLAY_KEYFILE=$PERSIST/rpiplay-key.pem RPIPLAY_PAIRED=$PAIRED RPIPLAY_HAP_PAIRS=$PERSIST/hap-pairs
    # The extra speaker has no PIN/password support. Gate it on the
    # effective policy, including overrides applied above.
    export RPIPLAY_CLASSIC_MUSIC=0
    classic_policy=
    if [ "${CLASSIC_AVAILABLE:-0}" = 1 ]; then
        root_classic=$(conf_get classic '0|1' root)
        classic_policy=" ${root_classic:--}"
        if [ "$RPIPLAY_PROFILE" != mirror ]; then
            classic_policy=" x"
        elif [ "$RPIPLAY_ACCESS" = open ] && [ "$RPIPLAY_MODE" != ap2 ] &&
             [ "$(conf_get classic '0|1')" = 1 ]; then
            export RPIPLAY_CLASSIC_MUSIC=1
        fi
    fi
    if [ -n "$forget" ] && [ "$forget" != "$(cat $PERSIST/rpiplay-forgot 2>/dev/null)" ]; then
        # Both generations have a controller list. Keep the receiver identity.
        if ! rm -f "$PAIRED" "$RPIPLAY_HAP_PAIRS" ||
           ! echo "$forget" > "$PERSIST/rpiplay-forgot"; then
            echo "=== cannot forget paired devices, retrying ===" >> "$LOG"
            return 1
        fi
        echo "=== paired devices forgotten ===" >> "$LOG"
    fi
}

settings_stamp() { stat -c %Y "$APPCONF" "$CONF" 2>/dev/null | tr '\n' .; }

: > $LOG
(
    trap 'exit 0' TERM
    while true; do
        take_request
        load_settings || { sleep 3; continue; }
        echo "=== rpiplay starting $(date) (access: $RPIPLAY_ACCESS) ===" >> $LOG
        stamp=$(settings_stamp)
        running=$(restart_settings)
        $BIN -n "$name" $RPIPLAY_ARGS >> $LOG 2>&1 &
        rp=$!
        publish_policy "$rp" || echo "Cannot report root policy" >> "$LOG"
        # restart RPiPlay when the settings change
        while kill -0 $rp 2>/dev/null; do
            sleep 3
            take_request
            now=$(settings_stamp)
            if [ "$now" != "$stamp" ]; then
                if [ "$(restart_settings)" = "$running" ] && [ -n "$RPIPLAY_MIRROR_QUALITY_FILE" ] && save_quality; then
                    stamp=$now
                    echo "=== mirroring quality: $quality ===" >> $LOG
                    continue
                fi
                echo "=== settings changed, restarting ===" >> $LOG
                kill $rp 2>/dev/null
                break
            fi
        done
        wait $rp 2>/dev/null
        echo "=== rpiplay exited, restarting in 2s ===" >> $LOG
        sleep 2
    done
) < /dev/null > /dev/null 2>&1 &
