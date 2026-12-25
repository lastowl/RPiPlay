#!/bin/sh
# Install a com.rpiplay.airplay .ipk on a rooted webOS TV and get it running:
#
#   1. installs the package through appinstalld (dev-mode install)
#   2. makes the bundled binary and start script executable (appinstalld may
#      strip the exec bits when extracting)
#   3. installs persist/startup.sh (the boot auto-start chain: permanent
#      devmode flag, root sshd, RPiPlay supervisor) and runs it once - it
#      self-patches the start-devmode.sh boot hook, so it also repairs older
#      installs that used the towelroot-based boot-root.sh chain
#   4. removes leftovers of the pre-1.1 layout (binary and script in persist/)
#   5. starts RPiPlay now
#   6. restarts the TV and waits for RPiPlay to come back: after an update
#      LG's video player shows a black screen until the TV restarts
#
# Usage: ./webos-build/install-ipk.sh [--no-reboot] <file.ipk> [tv-ip] [ssh-key]
set -e

REBOOT=1
[ "$1" = "--no-reboot" ] && { REBOOT=0; shift; }

IPK=$1
TV=${2:-192.168.1.50}
KEY=${3:-$HOME/.ssh/uf850v_webos}
[ -f "$IPK" ] || { echo "usage: $0 [--no-reboot] <file.ipk> [tv-ip] [ssh-key]"; exit 1; }

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
APP_ID=com.rpiplay.airplay
APP_DIR=/media/developer/apps/usr/palm/applications/$APP_ID
SSH="ssh -o BatchMode=yes -o ConnectTimeout=8 -o HostKeyAlgorithms=+ssh-rsa -o PubkeyAcceptedAlgorithms=+ssh-rsa -i $KEY -p 22 root@$TV"
REMOTE=/media/developer/temp/$APP_ID.ipk
PKG_INFO=/media/developer/apps/usr/palm/packages/$APP_ID/packageinfo.json
# The version the ipk carries, from its name (package-app.sh names it so)
VERSION=$(basename "$IPK" | sed -n 's/^'"$APP_ID"'_\([^_]*\)_.*\.ipk$/\1/p')
[ -n "$VERSION" ] || { echo "can't read the version from $(basename "$IPK")"; exit 1; }

# Wake the TV from standby if ssh is not answering (see wake-tv.sh; the
# boot chain may need until +150s for the sshd respawn before auth works)
if ! $SSH true >/dev/null 2>&1; then
    echo "=== ssh to $TV not answering; sending Wake-on-LAN ==="
    "$SCRIPT_DIR/wake-tv.sh" "$TV" >/dev/null || true
    i=0
    until $SSH true >/dev/null 2>&1; do
        i=$((i + 1))
        [ $i -ge 30 ] && { echo "tv still unreachable 5 min after wake"; exit 1; }
        sleep 10
    done
fi

# Remember the address wake-tv.sh needs (kept on this computer only)
MAC=$($SSH 'cat "/sys/class/net/$(route -n | awk "\$1 == \"0.0.0.0\" {print \$8; exit}")/address"' 2>/dev/null || true)
if [ -n "$MAC" ]; then
    mkdir -p "$HOME/.config/rpiplay" && echo "$MAC" > "$HOME/.config/rpiplay/mac-$TV"
fi

echo "=== Installing $(basename "$IPK") on $TV ==="
$SSH "cat > $REMOTE" < "$IPK"
# The boot scripts go to temp first and replace the live copies only once
# they arrived whole and parse: an empty startup.sh in persist leaves the TV
# with no root sshd and no RPiPlay at the next boot.
for f in startup.sh powerwatch.sh; do
    want=$(wc -c < "$SCRIPT_DIR/$f" | tr -d ' ')
    $SSH "cat > /media/developer/temp/$f.new" < "$SCRIPT_DIR/$f"
    $SSH "f=/media/developer/temp/$f.new; [ \"\$(wc -c < \$f)\" = $want ] && sh -n \$f && mv \$f /media/developer/persist/$f" ||
        { echo "FAILED: $f did not arrive whole; the TV's copy is unchanged"; exit 1; }
done
$SSH '/proc/1/root/bin/busybox chroot /proc/1/root /bin/sh -s' <<EOF
luna-send -n 1 -w 3000 luna://com.webos.applicationManager/closeByAppId '{"id":"$APP_ID"}' < /dev/null > /dev/null 2>&1
# Kill any supervisor regardless of where its copy lives (the new app files
# may not exist yet, so rpiplay-start.sh itself cannot be asked to stop)
for p in /proc/[0-9]*; do
    case "\$(tr '\0' ' ' < \$p/cmdline 2>/dev/null)" in
        *rpiplay-start.sh*) kill "\${p#/proc/}" 2>/dev/null ;;
    esac
done
pids=\$(pidof rpiplay); [ -n "\$pids" ] && kill \$pids 2>/dev/null
# Install, retrying once: appinstalld sometimes stalls in "ipk parsing"
# while it is still busy closing the previous session
i=0
while [ \$i -lt 2 ]; do
    i=\$((i + 1))
    # Followed to the end: with the service the install takes ~18 status
    # messages, and stopping early left the old version in place.
    luna-send -n 40 -w 90000 luna://com.webos.appInstallService/dev/install '{"id":"$APP_ID","ipkUrl":"$REMOTE","subscribe":true}' < /dev/null |
        grep -o '"state": *"[^"]*"' | tail -1
    grep -q '"version": *"$VERSION"' $PKG_INFO 2>/dev/null && break
    sleep 3
done
if ! grep -q '"version": *"$VERSION"' $PKG_INFO 2>/dev/null; then echo "FAILED: $VERSION not installed (see $PKG_INFO)"; exit 1; fi
rm -f $REMOTE

# The package manager can drop the exec bits from data.tar
chmod 755 $APP_DIR/rpiplay-start.sh $APP_DIR/rpiplay-boot.sh $APP_DIR/bin/rpiplay \
    $APP_DIR/../../services/com.rpiplay.airplay.service/rpiplay 2>/dev/null
chmod 755 $APP_DIR

# The boot entry the Homebrew Channel runs (startup.sh runs it too when the
# Channel is not installed). A link, so it goes when the app does.
mkdir -p /var/lib/webosbrew/init.d
ln -sf $APP_DIR/rpiplay-boot.sh /var/lib/webosbrew/init.d/60-rpiplay

# Boot auto-start: install and exercise the startup chain. It converts the
# devmode flag to a permanent directory, patches the start-devmode.sh hook,
# ensures root sshd and the supervisor, and is once-per-boot guarded itself.
chmod 755 /media/developer/persist/startup.sh
# Pre-1.1 layout had the binary and script in persist/
rm -f /media/developer/persist/rpiplay /media/developer/persist/rpiplay-start.sh
# Stop first, then let startup.sh start the one supervisor: it starts one in
# the background, and a stop and start here straight after could miss it
# while it was still starting, leaving two RPiPlays advertising.
$APP_DIR/rpiplay-start.sh stop
# startup.sh runs once per boot; clear its marker so a reinstall after an
# uninstall in the same boot really re-applies everything
rm -f /tmp/rpiplay_startup
# The supervisor it starts must not hold this connection open.
/media/developer/persist/startup.sh < /dev/null > /dev/null 2>&1
i=0; while [ \$i -lt 15 ] && ! pidof rpiplay >/dev/null; do sleep 1; i=\$((i + 1)); done
sleep 2
pidof rpiplay >/dev/null && echo "rpiplay running (pid \$(pidof rpiplay)) - AirPlay should show the TV's name" || { echo "rpiplay failed to start:"; cat /tmp/rpiplay.log; }
EOF
echo
if [ $REBOOT = 0 ]; then
    echo "NOTE: restart the TV before mirroring. Until then mirroring can connect"
    echo "but show a black screen. Power it off and on, or as root: reboot"
    exit 0
fi

echo "=== Restarting the TV (mirroring shows a black screen until it does) ==="
BOOT=$($SSH 'cat /proc/sys/kernel/random/boot_id')
[ -n "$BOOT" ] || { echo "can't read the TV's boot id; restart it by hand"; exit 1; }
$SSH 'sync; (sleep 1; reboot) > /dev/null 2>&1 < /dev/null &' || true
i=0
while [ $i -lt 60 ]; do
    i=$((i + 1))
    sleep 4
    # A new boot id means it really restarted, not that it is still going down
    now=$($SSH 'pidof rpiplay > /dev/null && cat /proc/sys/kernel/random/boot_id' 2>/dev/null || true)
    if [ -n "$now" ] && [ "$now" != "$BOOT" ]; then
        echo "TV restarted, rpiplay $VERSION is running"
        exit 0
    fi
done
echo "FAILED: rpiplay is not back 4 minutes after the restart; check the TV"
exit 1
