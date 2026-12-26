# What RPiPlay changes on your TV

RPiPlay can be installed with or without root, and the two are very different.
Read the part that applies to you before you install.

| | Without root | Rooted, with `install-ipk.sh` |
|---|---|---|
| The app and its service | Yes | Yes |
| Its own settings and pairing files | Yes | Yes |
| Changes to the TV's boot scripts | No | Yes |
| SSH server | No | Yes, as root on port 22 |
| Developer Mode kept on | No | Yes |
| Auto power-off and keep-awake changes | No | Yes |
| Starts by itself | No, open the app | Yes, at every boot |
| To remove it | Uninstall the app | Follow [section 6](#6-full-uninstall-in-one-go) |

Neither one writes to LG's firmware, NVRAM or service menu.

## Without root

This covers installing the `.ipk` with `ares-install`, another Developer Mode
installer, or the Homebrew Channel.

**What is added:**

- The app, in `/media/developer/apps/usr/palm/applications/com.rpiplay.airplay`
- Its service, in `/media/developer/apps/usr/palm/services/com.rpiplay.airplay.service`
- Pairing keys, paired devices and settings, in `/media/internal/.rpiplay/`

**What runs:** opening the app starts the receiver inside LG's own app sandbox.
It accepts connections from your network on the ports listed in
[section 3.2](#32-rpiplay-and-its-supervisor-rpiplay-startsh). It can open its own
player and change the volume. It stops when the TV is switched off or the app is
removed.

**Who can connect:** by default a new phone or Mac must type the code shown on the
TV. If you choose open access, anyone on your network can use it.

**To remove it:** uninstall the app. Its small `/media/internal/.rpiplay/` folder
can stay behind. It holds only the pairing keys and settings above.

You can stop reading here. Everything below is about rooted TVs.

## Rooted TVs

The rest of this page lists everything the root installer writes, patches, starts
or changes, and how to undo each item. Each one names the script that makes the
change, so you can check it against the source.

The root installer patches the Developer Mode boot chain, so don't use it on a TV
you can't afford to factory-reset.

The commands below run **on the TV, as root, in the real root filesystem** (not
inside the Developer Mode sandbox). From the root ssh session:

```sh
/proc/1/root/bin/busybox chroot /proc/1/root /bin/sh
```

Short names used below:

```sh
APP=/media/developer/apps/usr/palm/applications/com.rpiplay.airplay
P=/media/developer/persist
SD=/media/cryptofs/apps/usr/palm/services/com.palmdts.devmode.service/start-devmode.sh
PR=/var/luna/preferences
```

### What this does not cover

- **Rooting.** RPiPlay assumes root ssh is already in place. The root
  method (for example [lg-webos2-root](https://github.com/lastowl/lg-webos2-root))
  makes its own changes, such as `persist/autoroot.sh`, a towelroot
  exploit binary and the `prisoner@:9922` ssh wrapper. Those belong to
  that project; check its docs. `startup.sh` *runs* `persist/autoroot.sh`
  at boot if it exists, but never installs it.
- **Firmware.** Nothing here writes to LG's read-only partitions, the
  firmware, NVRAM or the service menu.

## 1. Installed by `install-ipk.sh` (and `tv-run.sh`)

`install-ipk.sh` is the supported install. `tv-run.sh` is the developer
equivalent: it copies the same files in place without an ipk and makes
the same boot-chain changes.

### 1.1 The app `com.rpiplay.airplay`

| What | Where |
|---|---|
| Web app (player page, icon, clock page) | `$APP/` |
| RPiPlay binary | `/media/developer/apps/usr/palm/services/com.rpiplay.airplay.service/rpiplay` (`$APP/bin/rpiplay` before 1.3) |
| JS service (runs RPiPlay without root) | `/media/developer/apps/usr/palm/services/com.rpiplay.airplay.service/` |
| Supervisor script | `$APP/rpiplay-start.sh` |

Installed through the TV's own package manager
(`luna://com.webos.appInstallService/dev/install`), the same route as any
dev-mode app. Then `chmod 755` on the binary, the script and the app dir.

The service is part of the package and goes with it. On a rooted TV it only
answers the app's "start" with "already running". Without root it is the
only thing that runs: see [Without root](#without-root).

**Undo:**

```sh
$APP/rpiplay-start.sh stop
luna-send -n 1 -w 30000 luna://com.webos.appInstallService/dev/remove '{"id":"com.rpiplay.airplay"}'
```

The removal finishes in the background a few seconds after the call
returns.

### 1.2 Persistent scripts in `/media/developer/persist/`

| File | Written by | Purpose |
|---|---|---|
| `startup.sh` | `install-ipk.sh`, `tv-run.sh` | Boot chain (section 2) |
| `powerwatch.sh` | `install-ipk.sh` | Keep-awake loop (section 3.3) |
| `powerwatch.log` | `powerwatch.sh` | One line per minute, trimmed at ~100 KB |
| `devmode_token` | `startup.sh` | Copy of the dev-mode session token (section 2.2) |
| `root_authorized_keys` | `startup.sh` | Copy of `/home/root/.ssh/authorized_keys` for the root sshd (section 3.1) |
| `rpiplay-key.pem` | `rpiplay` | The receiver's AirPlay identity key (root only, 600); paired phones remember it |
| `rpiplay-paired` | `rpiplay` | Paired devices: public key, date, device id (600) |
| `rpiplay-app.conf` | `rpiplay-start.sh` | Settings from the app menu: `access`, `password`, `forget`, `idleoff` (600; the app leaves them in `/tmp/rpiplay-app.req`, 0600, and the script takes valid lines only) |
| `rpiplay-forgot` | `rpiplay-start.sh` | Last "Forget paired devices" request handled |
| `rpiplay.conf` | you (optional) | Same keys as `rpiplay-app.conf`; overrides the app |

From 1.6, `rpiplay-start.sh` also leaves an empty file,
`/media/internal/.rpiplay-rooted`. It tells the app to wait for the rooted
receiver while the TV starts.

`install-ipk.sh` and `tv-run.sh` also delete `persist/rpiplay` and
`persist/rpiplay-start.sh` (left over from installs before 1.1).

**Undo** (do section 2 first, or `startup.sh` puts things back):

```sh
rm -f $P/startup.sh $P/powerwatch.sh $P/powerwatch.log $P/devmode_token $P/root_authorized_keys
rm -f $P/rpiplay-key.pem $P/rpiplay-paired $P/rpiplay-app.conf $P/rpiplay-forgot $P/rpiplay.conf
rm -f /media/internal/.rpiplay-rooted
```

Without root, the app keeps its key and paired list in
`/media/internal/.rpiplay/` (700): `rm -rf` it after uninstalling.

`persist/ssh_host_rsa_key` is read but never created by RPiPlay; it comes
with your root setup.

## 2. Boot-chain changes (made by `startup.sh`)

`startup.sh` runs once when installed and then on every boot. It
re-applies everything in this section each time, and once more 150 s
after boot, because the Dev Mode app sometimes re-extracts a clean copy of
its files mid-boot. **Before undoing anything else, stop any running
copy of `startup.sh` (including that delayed step) and remove it, then
remove the hook (2.1):**

```sh
for p in /proc/[0-9]*; do
    case "$(tr '\0' ' ' < $p/cmdline 2>/dev/null)" in
        *persist/startup.sh*) kill "${p#/proc/}" 2>/dev/null ;;
    esac
done
rm -f $P/startup.sh
```

If you skip this, an uninstall in the first few minutes after boot can be
undone 150 s after boot. Versions before 2026-12-11 could also point LG's
session check at a token file that no longer exists, which would make the
TV wipe `/media/developer` at the next boot.

### 2.1 Hook in LG's `start-devmode.sh`

Three lines are inserted after line 1 of `$SD`, which upstart runs as root
on every boot while dev mode is on:

```sh
# === RPIPLAY BOOT HOOK ===
LD_PRELOAD="" nohup /media/developer/persist/startup.sh > /dev/null 2>&1 < /dev/null &
# === END RPIPLAY HOOK ===
```

It also deletes an older `=== AUTOROOT BOOT HOOK ===` block if one is
there, and sets the file to mode 700.

**Undo:**

```sh
sed -i '/=== RPIPLAY BOOT HOOK ===/,/=== END RPIPLAY HOOK ===/d' $SD
```

### 2.2 Dev-mode session flag and session check

Normally `$PR/devmode_enabled` is a file holding your dev-mode session
token. When the session expires, LG's script deletes it, and the TV then
wipes all of `/media/developer`, which removes every dev-mode app and file.
To stop that, `startup.sh`:

1. turns `$PR/devmode_enabled` into a **directory**, keeping the token
   inside it as `$PR/devmode_enabled/token`
2. copies the token to `persist/devmode_token` and edits one line of `$SD`
   so LG's online session check reads the token from there:
   `cat /var/luna/preferences/devmode_enabled);` becomes
   `cat /media/developer/persist/devmode_token);`
3. deletes `$PR/dc*` (LG's dev-mode reboot and session counters)

The result is that dev mode no longer lapses on its own. LG's check still
runs with your real token.

**Undo**, in this order, after 2.1:

```sh
sed -i 's|cat /media/developer/persist/devmode_token);|cat /var/luna/preferences/devmode_enabled);|' $SD
if [ -d $PR/devmode_enabled ]; then
    tok=$(cat $PR/devmode_enabled/token 2>/dev/null)
    rm -rf $PR/devmode_enabled
    printf '%s' "$tok" > $PR/devmode_enabled
fi
```

> **Warning:** if the token is empty or has expired, LG's next check fails
> and the TV wipes `/media/developer` at the next boot. That is LG's normal
> behaviour when dev mode expires: it removes all dev-mode apps, including
> RPiPlay and the root setup. Open the Dev Mode app first to renew the
> session if you want to keep other dev-mode apps.
>
> The `dc*` counters can't be restored. LG's service recreates them.

### 2.3 Dev mode kept on indefinitely

`startup.sh` creates an empty directory
`/media/cryptofs/apps/usr/palm/applications/com.lgerp.appinstaller`.
LG's `start-devmode.sh` checks for it: when it exists, LG skips the online
session check, so dev mode never expires and the TV never wipes
`/media/developer` for an expired session. It is LG's own exception for its
installer app. Nothing else on the TV refers to that directory (checked on
the 49UF850V). The Dev Mode app then shows no remaining time.

**Undo** (after removing the hook, 2.1):

```sh
rmdir /media/cryptofs/apps/usr/palm/applications/com.lgerp.appinstaller
```

After that, the dev-mode session expires normally again: renew it in the
Dev Mode app or LG wipes all dev-mode apps at the next boot after expiry.

## 3. Things running on the TV

### 3.1 Root sshd on port 22 (`startup.sh`)

`startup.sh` starts the OpenSSH server that ships with LG's Dev Mode
service, **as root, on port 22, on all network interfaces**:

- `PermitRootLogin=yes`, `PasswordAuthentication=no`: public-key login only
- keys from `persist/root_authorized_keys`
- `StrictModes=no`, `UsePrivilegeSeparation=no`, `PermitUserEnvironment=yes`
- host key from `persist/ssh_host_rsa_key`

Anyone whose public key is in `root_authorized_keys` has full root on the
TV from your network. The sshd is restarted once, 150 s after boot (a
workaround for a webOS quirk; see `startup.sh`).

Runtime files, all in RAM and gone after power-off: `/tmp/openssh-run/`
(the sshd copied to RAM), `/tmp/rpiplay_host_rsa_key`, `/var/run/sshd/`.
It also creates `/home/root/.ssh/` (mode 700) if missing.

**Undo:** remove the hook (2.1) and `root_authorized_keys` (1.2), then
reboot. Or stop it now: `kill $(cat /var/run/sshd.pid)`. Doing that
**ends your root ssh access** unless your root method provides another way in.

### 3.2 RPiPlay and its supervisor (`rpiplay-start.sh`)

Runs as root, outside the dev-mode jail (it needs `luna-send`). It
restarts RPiPlay 2 s after any exit.

| Port | Proto | Bound to | Purpose |
|---|---|---|---|
| 5353 | UDP | all interfaces | mDNS: advertises the AirPlay receiver under the TV's network name |
| random | TCP | all interfaces | AirPlay control (RTSP) and mirroring data |
| random | UDP | all interfaces | AirPlay timing, control and audio |
| 7737 | TCP | 127.0.0.1 only | Player-page events (all interfaces in latency-test mode, 3.4) |
| (5000) | UDP | sends to 127.0.0.1 | Video stream to the TV's own media pipeline |

Who can mirror is set in the app's settings menu (open the app from the
TV). The default asks for a 4-digit code shown on the TV the first time a
device mirrors, and remembers that device after. The other choices are a
code every time, a fixed password (never sent in the
clear), or **anyone on your network**. A device that never paired
is refused even if it skips the code step. After 3 wrong codes a new code
is shown.

System calls it makes (`luna-send`):

- `com.webos.service.tvpower/power/turnOffScreen`, `turnOnScreen`,
  `getPowerState`: screen off from the app menu or after the idle time
  (off by default), back on when a phone connects; the idle timer reads
  remote-key events from `/dev/input` (never grabbed, nothing stored)
- `com.webos.notification/createToast`: the warning a minute before the
  idle screen-off
- `reboot`, once by `install-ipk.sh` after an install (not with
  `--no-reboot`), and when you press OK on the "video player didn't start"
  message (rooted; the request is ignored unless that message is showing)

- `com.webos.applicationManager/launch` and `closeByAppId` for
  `com.rpiplay.airplay`, to show and hide the player when a phone connects
  and disconnects
- `com.rpiplay.airplay.service/stop` when the supervisor starts, so the
  app's own no-root RPiPlay (3.6) is never running beside it
- `com.webos.settingsservice/getSystemSettings` (network `deviceName`),
  read once at start for the AirPlay name
- `com.webos.audio/getVolume`, `setVolume`, `setMuted`: **the iPhone's
  volume slider sets the TV's master volume** during a mirroring session

Runtime files, in RAM: `/tmp/rpiplay.log`, `/tmp/rpiplay-start.lock`,
`/tmp/rpiplay_startup`, `/tmp/rpiplay_startup.lock`,
`/tmp/rpiplay-startup.log`.

**Undo:** `$APP/rpiplay-start.sh stop` stops everything until the next
boot. Uninstalling the app (1.1) and the hook (2.1) makes it permanent.

### 3.3 Keep-awake loop (`powerwatch.sh`)

Every 60 s it sends:

```sh
luna-send -n 1 -w 3000 luna://com.webos.settingsservice/setSystemSettings '{"category":"time","settings":{"autoOff15Min":"off"}}'
luna-send -n 1 -w 3000 luna://com.webos.settingsservice/setSystemSettings '{"settings":{"autoPowerOff15Min":false}}'
```

The first is the setting webOS 2.2 actually reads. The second is the
key earlier versions wrote by mistake; it has no effect on this TV and
is kept only so older installs and this one leave the same traces.
Together they turn off LG's "power off after 15 minutes without remote input"
setting, so the TV doesn't switch off during a long mirroring session.
**It does not save your previous value.** The remote's power button
still works normally.

**Undo:**

```sh
kill $(cat /tmp/powerwatch.pid)
rm -f $P/powerwatch.sh $P/powerwatch.log
```

Then turn auto-power-off back on in the TV's settings if you use it
(General → Timers / Eco, depending on model), or:

```sh
luna-send -n 1 luna://com.webos.settingsservice/setSystemSettings '{"category":"time","settings":{"autoOff15Min":"on"}}'
```

(Versions before 2026-12-11 also wrote a top-level `autoPowerOff15Min`
key. It does nothing on webOS 2.2, so it needs no undo.)

### 3.4 Debug modes (only when you ask for them)

These run only when you set an environment variable for `tv-run.sh`:

- `RPIPLAY_LATENCY_TEST=1`: port 7737 listens on **all interfaces** and
  serves a clock page and RPiPlay's clock to the LAN
- `RPIPLAY_DUMP_DIR=<dir>`: writes the H.264 video after each rotation to
  that directory (default suggestion `/tmp/rpdump`)
- `RPIPLAY_NO_AUDIO=1`, `RPIPLAY_ARGS=...`: change RPiPlay's options only

### 3.5 Homebrew-style boot scripts

`/var/lib/webosbrew/init.d/` is the folder of boot scripts the Homebrew
Channel runs at each boot. Tools such as Glasshouse put theirs there.

- `install-ipk.sh` and `tv-run.sh` add **`60-rpiplay`**, a link to
  `$APP/rpiplay-boot.sh`, which starts the supervisor (3.2) in the
  background. It does nothing once the app is removed.
- **Without the Homebrew Channel**, `startup.sh` runs every executable script
  in that folder at the end of each boot, each detached in the background.
- **With the Homebrew Channel installed**, `startup.sh` leaves the folder to
  the Channel's own boot script, which runs it about 8 s later on the
  49UF850V. If the Channel's marker (`/tmp/webosbrew_startup`) hasn't
  appeared 90 s after `startup.sh` finishes, `startup.sh` runs the folder
  itself, and says so in `/tmp/rpiplay-startup.log`.

**Undo:** `rm -f /var/lib/webosbrew/init.d/60-rpiplay`; remove other scripts
you don't want from that folder, or remove the hook (2.1).

### 3.6 The app's service

The service that runs the receiver without root is installed here too. On a rooted
TV it only answers the app and never starts a second receiver. See
[Without root](#without-root).

## 4. On your computer, not the TV

- `install-ipk.sh` and `tv-run.sh` connect over ssh with legacy `ssh-rsa`
  options (the TV's OpenSSH is old). These are passed per command and
  don't change your ssh config.
- If ssh doesn't answer, they run `wake-tv.sh`, which broadcasts a
  Wake-on-LAN packet on UDP 9 and 7. It only works if you enabled
  *Mobile TV On* in the TV's network settings; nothing turns that on for you.

## 5. Developer tools: never run by the install

Don't run these unless you know what they do.

- `snapshot.sh`: a forensics snapshot into `/tmp/snapshot-*.tgz`.
  **It collects your Wi-Fi configuration (which can include the password)
  and the TV browser's bookmarks.** Don't share its output.
- Experiments live on the separate `experiments` branch, not here:
  graphics-plane register tools (`gop_probe.c`, `gop_transparent.c`), the
  wedge forensics, and the direct-decoder (SMP) boot slot. Older installs
  from that branch's `startup.sh` may bind-mount `persist/smpslot` at boot
  if that folder exists; `rm -rf /media/developer/persist/smpslot` and a
  reboot remove it.
- Direct-decoder (SMP) experiments: **on 2026-10-31 these left the
  developer's TV unable to play any video until it was unplugged from the
  mains** (see TODO.md, open issue 0). They talk to the same hardware mailbox the TV's own player uses,
  which the dev-mode sandbox doesn't isolate. Only try them on a TV you
  can afford to factory-reset.

## 6. Full uninstall, in one go

The sections above in the right order. Each step is the same as the undo
above. Tested on the 49UF850V on 2026-12-11 without the final reboot (every
item verified gone, then reinstalled with `install-ipk.sh`); the reboot
step itself has not been run yet.

```sh
APP=/media/developer/apps/usr/palm/applications/com.rpiplay.airplay
P=/media/developer/persist
SD=/media/cryptofs/apps/usr/palm/services/com.palmdts.devmode.service/start-devmode.sh
PR=/var/luna/preferences

# stop the boot script (and its delayed re-patch), RPiPlay and the keep-awake loop
for p in /proc/[0-9]*; do
    case "$(tr '\0' ' ' < $p/cmdline 2>/dev/null)" in
        *persist/startup.sh*) kill "${p#/proc/}" 2>/dev/null ;;
    esac
done
rm -f $P/startup.sh
[ -x $APP/rpiplay-start.sh ] && $APP/rpiplay-start.sh stop
kill $(cat /tmp/powerwatch.pid 2>/dev/null) 2>/dev/null

# boot hook and session check (2.1, 2.2)
sed -i '/=== RPIPLAY BOOT HOOK ===/,/=== END RPIPLAY HOOK ===/d' $SD
sed -i 's|cat /media/developer/persist/devmode_token);|cat /var/luna/preferences/devmode_enabled);|' $SD
if [ -d $PR/devmode_enabled ]; then
    tok=$(cat $PR/devmode_enabled/token 2>/dev/null)
    rm -rf $PR/devmode_enabled
    printf '%s' "$tok" > $PR/devmode_enabled
fi

# the app and persistent files (1.1, 1.2; smpslot only exists on experiment TVs)
luna-send -n 1 -w 30000 luna://com.webos.appInstallService/dev/remove '{"id":"com.rpiplay.airplay"}'
rm -f $P/startup.sh $P/powerwatch.sh $P/powerwatch.log $P/devmode_token $P/root_authorized_keys
rm -f $P/rpiplay-key.pem $P/rpiplay-paired $P/rpiplay-app.conf $P/rpiplay-forgot $P/rpiplay.conf
rm -rf /media/internal/.rpiplay
rm -f /media/internal/.rpiplay-rooted
rm -f /var/lib/webosbrew/init.d/60-rpiplay   # 3.5
rm -rf $P/smpslot
rmdir /media/cryptofs/apps/usr/palm/applications/com.lgerp.appinstaller 2>/dev/null   # 2.3: session expires normally again
sleep 5; [ -d $APP ] && echo "app still present: run the dev/remove line again"

# optional: turn auto-power-off back on (3.3)
# luna-send -n 1 luna://com.webos.settingsservice/setSystemSettings '{"category":"time","settings":{"autoOff15Min":"on"}}'

reboot
```

After the reboot, port 22 is closed (no RPiPlay sshd). Your root method's
own access, if it has one, is unaffected.
