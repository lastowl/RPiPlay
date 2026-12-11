#!/bin/sh
# Keep-awake watcher for the LG 49UF850V (webOS 2.2) - TODO item 4 tier 1.
#
# The TV's 15-minute no-use switch-off powers the panel off mid-session and
# has eaten countless test sessions; while this runs it is forced off every
# minute (idempotent setSettings, no read-back needed on 2.2's service).
# The setting that does it on webOS 2.2 is autoOff15Min in the "time"
# category ("on"/"off"); the top-level autoPowerOff15Min written before
# 2026-12-11 is not what the TV reads, and is kept only as harmless.
# Powering off with the remote still works; this only stops the *automatic*
# sleep. Started by startup.sh at boot; single-instance by /proc check.
#
# Log: /media/developer/persist/powerwatch.log (TICK lines; one per minute).

LOG=/media/developer/persist/powerwatch.log
PIDF=/tmp/powerwatch.pid

# single instance via pidfile (/tmp wipes at power-off, so stale files
# only possible within one boot; kill -0 still catches those)
if [ -f "$PIDF" ] && kill -0 "$(cat "$PIDF" 2>/dev/null)" 2>/dev/null; then
    exit 0
fi
echo $$ > "$PIDF"

while true; do
    echo "TICK $(date) up=$(cut -d. -f1 /proc/uptime)" >> "$LOG"
    luna-send -n 1 -w 3000 luna://com.webos.settingsservice/setSystemSettings \
        '{"category":"time","settings":{"autoOff15Min":"off"}}' \
        < /dev/null >> "$LOG" 2>&1
    luna-send -n 1 -w 3000 luna://com.webos.settingsservice/setSystemSettings \
        '{"settings":{"autoPowerOff15Min":false}}' \
        < /dev/null >> "$LOG" 2>&1
    # keep the log tiny (rotate at ~100 KB)
    [ "$(wc -c < "$LOG" 2>/dev/null || echo 0)" -gt 102400 ] && \
        { tail -100 "$LOG" > "$LOG.t"; mv "$LOG.t" "$LOG"; }
    sleep 60
done
