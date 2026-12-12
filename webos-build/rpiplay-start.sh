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
#       forget=<number>  (a new value empties the paired-devices list)
#       idleoff=<minutes>  (screen off after this long with no key or AirPlay; 0 = never)
PERSIST=/media/developer/persist
APPCONF=$PERSIST/rpiplay-app.conf
CONF=$PERSIST/rpiplay.conf
PAIRED=$PERSIST/rpiplay-paired
REQ=/tmp/rpiplay-app.req
[ -f "$APPCONF" ] || : > "$APPCONF"
chown root:root "$APPCONF" 2>/dev/null
chmod 600 "$APPCONF"

take_request() {   # the app's settings, if it left any
    [ -f "$REQ" ] && [ ! -L "$REQ" ] || return 0
    new=$(head -c 1024 "$REQ" | grep -E '^(access|password|forget|idleoff)=[A-Za-z0-9-]{0,40}$' | head -8)
    rm -f "$REQ"
    [ "$new" = "$(cat "$APPCONF" 2>/dev/null)" ] || printf '%s\n' "$new" > "$APPCONF"
}

conf_get() {   # conf_get key pattern: last valid value, rpiplay.conf first
    v=$(sed -n "s/^$1=\($2\)[[:space:]]*\$/\1/p" "$CONF" 2>/dev/null | tail -1)
    [ -n "$v" ] || v=$(sed -n "s/^$1=\($2\)[[:space:]]*\$/\1/p" "$APPCONF" 2>/dev/null | tail -1)
    echo "$v"
}

load_settings() {
    access=$(conf_get access 'open\|pin\|pin-always\|password')
    password=$(conf_get password '[A-Za-z0-9]\{1,32\}')
    forget=$(conf_get forget '[0-9]\{1,20\}')
    idleoff=$(conf_get idleoff '[0-9]\{1,4\}')
    export RPIPLAY_ACCESS="${access:-pin}" RPIPLAY_PASSWORD="$password" RPIPLAY_IDLE_OFF="${idleoff:-0}"
    export RPIPLAY_KEYFILE=$PERSIST/rpiplay-key.pem RPIPLAY_PAIRED=$PAIRED
    if [ -n "$forget" ] && [ "$forget" != "$(cat $PERSIST/rpiplay-forgot 2>/dev/null)" ]; then
        : > "$PAIRED"
        echo "$forget" > $PERSIST/rpiplay-forgot
        echo "=== paired devices forgotten ===" >> $LOG
    fi
}

settings_stamp() { stat -c %Y "$APPCONF" "$CONF" 2>/dev/null | tr '\n' .; }

: > $LOG
(
    trap 'exit 0' TERM
    while true; do
        take_request
        load_settings
        echo "=== rpiplay starting $(date) (access: $RPIPLAY_ACCESS) ===" >> $LOG
        stamp=$(settings_stamp)
        $BIN -n "$name" $RPIPLAY_ARGS >> $LOG 2>&1 &
        rp=$!
        # restart RPiPlay when the settings change
        while kill -0 $rp 2>/dev/null; do
            sleep 3
            take_request
            if [ "$(settings_stamp)" != "$stamp" ]; then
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
