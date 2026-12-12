#!/bin/sh
# Early-boot auto-start for RPiPlay on the rooted LG 49UF850V (webOS 2.2).
#
# The boot hook lives at the top of start-devmode.sh, which upstart
# (/etc/init/devmode.conf) runs AS ROOT on every boot while devmode is
# enabled. The towelroot exploit is therefore NOT needed at boot - this
# script is already root; towelroot stays as the fallback for shells that
# arrive unrooted (the 9922 prisoner-ssh authorized_keys wrapper).
#
# What used to break the chain: devmode_enabled is a session-token FILE that
# LG's own script deletes when the session expires (start-devmode.sh then
# curls developer.lge.com and rm -rf s the flag on fail). devmode.conf then
# wipes all of /media/developer - hook, persist scripts, app, all gone.
# Defence, in the spirit of mvpd-autoroot / Homebrew Channel:
#   1. devmode_enabled becomes a DIRECTORY (existence checks still pass)
#   2. the real token is preserved inside it and start-devmode.sh is patched
#      to read it from there, so LG's check keeps succeeding (it currently
#      reports the session valid with hours to spare, and the dev-mode app
#      renews it whenever it is opened)
#   3. everything is self-healed on every boot, so even a wipe repairs itself
#
# Install: copied to /media/developer/persist/startup.sh by install-ipk.sh,
# called from the hook:  LD_PRELOAD="" nohup .../startup.sh & ...
#
# No apostrophes anywhere - the file is pushed through ssh heredocs.

# --- run in the real root filesystem ------------------------------------------
# The start-devmode.sh hook executes inside the dev-mode jail (chroot). NOTE:
# readlink /proc/self/root renders "/" even inside the chroot (procfs resolves
# it relative to the reader), so that test never fires. Use test -ef (device +
# inode compare done by the shell builtin): a $(stat ...) version DEADLOCKED
# this script at boot+3s on one wake (ash waited in a pipe_wait forever on the
# substitution's pipe - never fork anything this early over a pipe). sshd
# authentication gets its own context-proof fix below (AuthorizedKeysFile on
# /media, visible identically from both views); escaping merely keeps the rest
# (supervisor, /home, /opt) in one consistent real-root view, the same idiom
# tv-run.sh uses.
if [ -d /proc/1/root ] && ! [ / -ef /proc/1/root ]; then
    exec /proc/1/root/bin/busybox chroot /proc/1/root /bin/sh "$0" "$@"
fi

PERSIST=/media/developer/persist
APP_DIR=/media/developer/apps/usr/palm/applications/com.rpiplay.airplay
START_DEVMODE=/media/cryptofs/apps/usr/palm/services/com.palmdts.devmode.service/start-devmode.sh
PREFS=/var/luna/preferences
TOKEN_FILE=$PREFS/devmode_enabled/token
LOGF=/tmp/rpiplay-startup.log

log() {
    echo "$(date) startup: $*" >> "$LOGF"
}

# Exact port-22 listener check ("grep :22" also matches :9922).
port22_up() {
    netstat -tln 2>/dev/null | awk '{print $4}' | grep -Eq '[:.]22$'
}

# --- once per boot, and never twice at once ----------------------------------
once=/tmp/rpiplay_startup
exec 200>${once}.lock
if ! flock -x -n 200; then
    log "already running, exiting"
    exit 1
fi
trap "rm -f ${once}.lock" EXIT
[ -f "$once" ] && { log "already finished, exiting"; exit 2; }
touch "$once"
log "begin (uid=$(id -u))"

# --- permanent devmode flag ----------------------------------------------------
if [ ! -d "$PREFS/devmode_enabled" ]; then
    # preserve a live token before converting file -> directory
    if [ -f "$PREFS/devmode_enabled" ]; then
        tok=$(cat "$PREFS/devmode_enabled" 2>/dev/null)
        rm -f "$PREFS/devmode_enabled"
        mkdir -p "$PREFS/devmode_enabled"
        [ -n "$tok" ] && printf '%s' "$tok" > "$TOKEN_FILE"
    else
        mkdir -p "$PREFS/devmode_enabled"
    fi
    log "devmode_enabled converted to persistent directory"
fi
[ -f "$TOKEN_FILE" ] || {
    tok=$(ls -t "$PREFS"/devmode_enabled/* 2>/dev/null | head -1)
    [ -n "$tok" ] && cp -f "$tok" "$TOKEN_FILE" 2>/dev/null
}
# If the dev-mode app ever re-created a token file beside an old directory
# (jailer resets), adopt it instead of letting LG see a stale one.
if [ -f "$PREFS/devmode_enabled" ] && [ -f "$TOKEN_FILE" ]; then
    printf '%s' "$(cat "$TOKEN_FILE")" > "$PREFS/devmode_enabled"
fi
rm -f "$PREFS"/dc* 2>/dev/null    # devmode reboot/session counters

# --- dev mode never expires ------------------------------------------------------
# start-devmode.sh skips LG's online session check entirely when LG's own
# installer app dir exists ("If LGERP app (com.lgerp.appinstaller) is
# installed, devmode should be kept"). Without this an EXPIRED session still
# gets devmode_enabled rm -rf'd (directory or not) and /media/developer
# wiped at the next boot. An empty dir is enough; it survives the Dev Mode
# app re-extracting a pristine start-devmode.sh. Remove: rmdir it.
LGERP_DIR=/media/cryptofs/apps/usr/palm/applications/com.lgerp.appinstaller
if [ ! -d "$LGERP_DIR" ]; then
    mkdir -p "$LGERP_DIR" && log "LGERP keep-devmode dir created" || log "LGERP dir FAILED"
fi

# --- patch + self-heal start-devmode.sh ---------------------------------------
patch_start_devmode() {
    [ -f "$START_DEVMODE" ] || return 0
    # Uninstalled since this boot began (SAFETY.md): touch nothing
    [ -f "$PERSIST/startup.sh" ] || return 0
    # a) old towelroot-era hook block -> new one; add it when absent
    if ! grep -q "RPIPLAY BOOT HOOK" "$START_DEVMODE" 2>/dev/null; then
        sed -i "/=== AUTOROOT BOOT HOOK ===/,/=== END AUTOROOT ===/d" \
            "$START_DEVMODE" 2>/dev/null
        sed -i '1a\
# === RPIPLAY BOOT HOOK ===\
LD_PRELOAD="" nohup /media/developer/persist/startup.sh > /dev/null 2>\&1 < /dev/null \&\
# === END RPIPLAY HOOK ===' "$START_DEVMODE" 2>/dev/null
        chmod 700 "$START_DEVMODE" 2>/dev/null
        log "boot hook injected into start-devmode.sh"
    fi
    # b) point the session check at the preserved token, so an expired
    #    session can never rm -rf the flag directory (the dev-mode app keeps
    #    the token renewed; worst case this mirrors the old behaviour)
    #    NEVER point the check at a missing or empty copy: LG would read an
    #    empty token, fail the check and wipe /media/developer at next boot
    #    (nearly happened 2026-12-11, uninstall racing the +150 s re-patch).
    mkdir -p "$PERSIST"
    if [ -s "$TOKEN_FILE" ]; then
        cp -f "$TOKEN_FILE" "$PERSIST/devmode_token" 2>/dev/null
    elif [ -s "$PREFS/devmode_enabled" ] && [ -f "$PREFS/devmode_enabled" ]; then
        cp -f "$PREFS/devmode_enabled" "$PERSIST/devmode_token" 2>/dev/null
    fi
    [ -s "$PERSIST/devmode_token" ] || { log "no session token to preserve - check left unpatched"; return 0; }
    grep -q "cat /var/luna/preferences/devmode_enabled);" "$START_DEVMODE" 2>/dev/null && \
    ! grep -q "persist/devmode_token" "$START_DEVMODE" 2>/dev/null && {
        sed -i "s|cat /var/luna/preferences/devmode_enabled);|cat /media/developer/persist/devmode_token);|" \
            "$START_DEVMODE" 2>/dev/null
        log "session check pointed at persist/devmode_token"
    }
    return 0
}
patch_start_devmode

# --- root sshd on port 22 -------------------------------------------------------
# /opt/openssh only exists inside the dev-mode jail; in the real rootfs the
# sshd binary ships with the devmode service (mmcblk0p47, mounted ro) and
# needs its bundled libs on LD_LIBRARY_PATH.
SSHD=""
for cand in /opt/openssh/sbin/sshd \
    /media/cryptofs/apps/usr/palm/services/com.palmdts.devmode.service/binaries-armv71/opt/openssh/sbin/sshd \
    /media/cryptofs/apps/usr/palm/services/com.palmdts.devmode.service/binaries-i686/opt/openssh/sbin/sshd
do
    [ -x "$cand" ] && { SSHD=$cand; break; }
done

# A sshd mmapped from cryptofs at boot+20s crashes its per-connection
# children later ("undefined instruction" in dmesg): LG remounts cryptofs
# partitions while booting and the not-yet-faulted pages come back wrong.
# Copy the few megabytes of openssh to tmpfs (RAM, unmount-proof) instead.
if [ -n "$SSHD" ] && [ "${SSHD#/media/cryptofs}" != "$SSHD" ]; then
    RUNDIR=/tmp/openssh-run
    if [ ! -x "$RUNDIR/sbin/sshd" ]; then
        mkdir -p "$RUNDIR"
        cp -a "${SSHD%/sbin/sshd}/." "$RUNDIR/" 2>/dev/null
    fi
    if [ -x "$RUNDIR/sbin/sshd" ]; then
        SSHD=$RUNDIR/sbin/sshd
        log "sshd copied to RAM ($RUNDIR)"
    fi
fi

# Wait for a real network address (up to ~30s) so sshd binds once networking
# is actually up; skip if something already owns port 22.
start_sshd() {
    # /var/run is tmpfs-mounted around minimal-boot-done and can bury
    # a privsep dir created earlier; privsep is disabled (-o below) so the
    # children need none, and the mkdir stays as belt and braces for the
    # runtime-started case
    mkdir -p /var/run/sshd
    # Host key: /media/developer is remounted with a loosened mode mask
    # (~0775) while the Dev Mode app re-extracts mid-boot (~+2 min); sshd
    # then refuses the "too open" host key and exits (seen live: respawn
    # died "no hostkeys available" at +150s though the +3s start passed).
    # Keep a 0600 copy on tmpfs - RAM is immune to LG's mount mask games;
    # persist keeps the host identity across boots.
    HK=/tmp/rpiplay_host_rsa_key
    cp "$PERSIST/ssh_host_rsa_key" "$HK" 2>/dev/null && chmod 600 "$HK"
    [ -s "$HK" ] || HK="$PERSIST/ssh_host_rsa_key"
    # Auth keys are served from persist, NOT /home/root/.ssh: inside the
    # dev-mode jail /home is empty, so a boot-born jailed daemon denied our
    # key while an identical runtime one accepted it (proven both ways on
    # port 2228: Failed -> Accepted publickey with only this option added).
    # /media/developer is bind-mounted into the jail, so the file is the
    # same bytes from every context. Refresh it when /home is visible.
    AKF="$PERSIST/root_authorized_keys"
    [ -s /home/root/.ssh/authorized_keys ] && cp /home/root/.ssh/authorized_keys "$AKF" 2>/dev/null
    AKOPT=""
    if [ -s "$AKF" ]; then
        chmod 644 "$AKF" 2>/dev/null
        AKOPT="-o AuthorizedKeysFile=$AKF"
    fi
    LD_LIBRARY_PATH="${SSHD%/*}/../lib/openssh${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
        "$SSHD" \
        -f /dev/null \
        -o StrictModes=no \
        -o UsePrivilegeSeparation=no \
        -o PermitRootLogin=yes \
        -o PasswordAuthentication=no \
        -o PermitUserEnvironment=yes \
        -o UseDNS=no \
        $AKOPT \
        -h "$HK" \
        -p 22 2>> "$LOGF"
}
i=0
while [ $i -lt 30 ]; do
    port22_up && break
    n=$(ifconfig -a 2>/dev/null | grep "inet addr:" | grep -vc "addr:127\.\|addr:169\.254\.")
    [ "${n:-0}" -ge 1 ] && break
    sleep 1
    i=$((i + 1))
done
if ! port22_up; then
    if [ -n "$SSHD" ]; then
        mkdir -p /home/root/.ssh /var/run/sshd
        chmod 700 /home/root/.ssh 2>/dev/null
        chmod 600 "$PERSIST/ssh_host_rsa_key" 2>/dev/null
        attempt=0
        while [ $attempt -lt 3 ]; do
            attempt=$((attempt + 1))
            if start_sshd; then
                sleep 2
                if port22_up; then
                    log "root sshd listening on port 22 ($SSHD)"
                    break
                fi
                log "sshd exited 0 but is NOT listening (attempt $attempt)"
            else
                log "sshd FAILED to start, rc=$? (attempt $attempt)"
            fi
            sleep 10
        done
    else
        log "no sshd binary found - skipping"
    fi
else
    log "port 22 already in use, skipping sshd"
fi

# --- root fallback for unrooted shells (fire-and-forget) -------------------------
# Keeps /tmp/rootsh ready for the prisoner-ssh wrapper; autoroot.sh exits
# straight away when already rooted.
[ -x "$PERSIST/autoroot.sh" ] && "$PERSIST/autoroot.sh" >/dev/null 2>&1 &

# --- RPiPlay supervisor -----------------------------------------------------------
# Waits for the settings service (device name) itself and holds a lock dir, so
# concurrent or early invocations are harmless.
SUP=$APP_DIR/rpiplay-start.sh
[ -x "$SUP" ] || SUP=$PERSIST/rpiplay-start.sh    # pre-1.1 layout fallback
if [ -x "$SUP" ]; then
    LD_PRELOAD="" nohup "$SUP" >/dev/null 2>&1 </dev/null &
    log "rpiplay supervisor launched"
else
    log "no rpiplay-start.sh found - skipping"
fi

# Keep-awake watcher (TODO item 4 tier 1): forces autoPowerOff15Min off
# every minute so the panel stops powering itself off mid-session.
if [ -f "$PERSIST/powerwatch.sh" ]; then
    nohup sh "$PERSIST/powerwatch.sh" >/dev/null 2>&1 &
    log "powerwatch launched"
fi

# Homebrew-Channel-style boot scripts (e.g. Glasshouse's 50-tvweb, RPiPlay's
# 60-rpiplay). Each script backgrounds itself or exits quickly; run them
# detached so a slow one can never hold up the rest of the chain.
run_initd() {
    [ -d /var/lib/webosbrew/init.d ] || return 0
    for f in /var/lib/webosbrew/init.d/*; do
        case "${f##*/}" in .*|*~) continue ;; esac
        [ -f "$f" ] && [ -x "$f" ] || continue
        nohup sh "$f" >/dev/null 2>&1 </dev/null &
        log "init.d: started ${f##*/}"
    done
}

# With the Homebrew Channel installed, its own boot script runs init.d (with
# its failsafe): once opened, the Channel registers an activity-manager boot
# task that runs it ~8 s after this script on the 49UF850V. Running init.d
# here as well would start every script twice. If the Channel's marker has
# not appeared by HBC_WAIT seconds, its boot did not run: run init.d here.
HBC_WAIT=90
if [ -x /var/lib/webosbrew/startup.sh ] &&
   [ -d /media/developer/apps/usr/palm/services/org.webosbrew.hbchannel.service ]; then
    log "init.d: left to the Homebrew Channel (fallback after ${HBC_WAIT}s)"
    (
        i=0
        while [ ! -e /tmp/webosbrew_startup ] && [ $i -lt $HBC_WAIT ]; do
            sleep 1; i=$((i + 1))
        done
        if [ -e /tmp/webosbrew_startup ]; then
            log "init.d: the Homebrew Channel's boot script ran (${i}s)"
        else
            log "init.d: the Homebrew Channel's boot script did not run in ${HBC_WAIT}s - running init.d here"
            run_initd
        fi
    ) </dev/null >/dev/null 2>&1 &
else
    run_initd
fi

log "done"

# --- late maintenance -------------------------------------------------------------
# Two known late-boot effects, both seen on real boots:
#   1) the Dev Mode app re-extracts a pristine start-devmode.sh shortly AFTER
#      running it -> re-patch so next boot is hooked
#   2) a daemon spawned at boot+3s stays deaf to connections (children reset
#      before the banner) for reasons this TV has not disclosed - daemons
#      started once boot has settled have ALWAYS worked, including same
#      binary/env on the same port. So: respawn sshd once after boot settles.
(
    sleep 150
    patch_start_devmode
    p=$(cat /var/run/sshd.pid 2>/dev/null)
    if [ -n "$p" ]; then
        c=$(tr '\0' ' ' < "/proc/$p/cmdline" 2>/dev/null)
        case "$c" in
            *"sshd -f /dev/null"*)
                kill "$p" 2>/dev/null
                log "boot sshd (pid $p) replaced by post-boot respawn"
                # give the old daemon a moment to die AND release :22
                i=0
                while port22_up && [ $i -lt 4 ]; do sleep 2; i=$((i + 1)); done
                port22_up || start_sshd
                ;;
        esac
    fi
) &
