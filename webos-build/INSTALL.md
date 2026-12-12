# Installing RPiPlay on an LG webOS TV

AirPlay mirroring on your LG TV — no Apple TV, no Raspberry Pi.

**Tested on:** LG 49UF850V (webOS 2.2.3). Should work on other rooted webOS
2.x TVs. See [Compatibility](#compatibility) for other versions.

**Before installing, read [SAFETY.md](SAFETY.md):** it lists everything the
install changes on the TV (including a root ssh server and a patch to the
dev-mode boot script) and how to undo each item.

## What you need

- A rooted LG webOS TV with SSH access
- A Mac or Linux machine on the same network (for building and deploying)
- Docker (for the cross-compiler)

### Rooting your TV

For webOS 2.x TVs, see
[lg-webos2-root](https://github.com/lastowl/lg-webos2-root) — persistent root
via CVE-2014-3153, tested on the 49UF850V.

For webOS 3.5-4.x, see [RootMyTV](https://rootmy.tv) /
[DejaVuln](https://github.com/throwaway96/dejavuln-autoroot).

You need:
- Root SSH access (port 22)
- An SSH key pair for the TV (e.g. `~/.ssh/uf850v_webos`)

## Quick start

```sh
# Clone the repo
git clone -b webos-port https://github.com/lastowl/RPiPlay.git
cd RPiPlay

# Build (first run downloads the webOS SDK image - takes ~10 minutes)
./webos-build/build.sh

# Deploy and start on the TV
./webos-build/tv-run.sh 192.168.50.99
```

Replace `192.168.50.99` with your TV's IP address.

RPiPlay will appear on your iPhone/iPad as an AirPlay receiver using the TV's
network name. Open Control Centre, tap Screen Mirroring, and select it.

## Install the prebuilt package

If you only want to run it (no Docker, no building): download
`com.rpiplay.airplay_<version>_all.ipk` from the
[releases page](https://github.com/lastowl/RPiPlay/releases) (or build your
own with `./webos-build/build.sh && ./webos-build/package-app.sh`) and run:

```sh
./webos-build/install-ipk.sh com.rpiplay.airplay_<version>_all.ipk 192.168.50.99
```

That one command installs the app and binary through the TV's package
manager, makes them executable, sets up autostart at boot and starts
RPiPlay right away. It needs the same root SSH access and key as above
(different key: pass it as a third argument).

## Without root (Developer Mode only)

The same package runs on a TV that is only in LG's Developer Mode, with no
root and no changes outside the app:

1. Install `com.rpiplay.airplay_<version>_all.ipk` the way you install any
   dev-mode app, e.g. with the webOS SDK:
   `ares-install --device <your-tv> com.rpiplay.airplay_<version>_all.ipk`.
2. Open **RPiPlay AirPlay Mirror** from the TV's apps. It says "AirPlay is on as
   "LG TV"" and the TV appears in Screen Mirroring on your iPhone.
3. Press Back or Home: AirPlay stays on until the TV is switched off. After
   switching the TV on, open the app once more.

How it works: the app's JS service runs the bundled RPiPlay as the
dev-mode user and makes its system calls for it (show and close the player,
volume, mute), since an app's own processes can't. Differences from a
rooted install:

- No start at boot: Developer Mode has no way to start an app by itself.
- The AirPlay name is "LG TV": reading the TV's own network name needs root.
- Developer Mode's session still expires unless you extend it in LG's
  Developer Mode app, and LG removes dev-mode apps when it does.

On a rooted TV the service sees the boot chain's RPiPlay and starts nothing,
so opening the app never makes the TV appear twice.

### From the Homebrew Channel

In the Homebrew Channel's settings, add the repository
`https://lastowl.github.io/RPiPlay/apps.json` (the capitals in `RPiPlay`
matter: lowercase gives "404"), then install **RPiPlay AirPlay Mirror**. Selecting
a repository in that settings list removes it. It runs as above: open it once after switching the TV on.

Tested on the 49UF850V (webOS 2.2.3) with Homebrew Channel 0.8.0: the
Channel installs, its service runs as root after its `elevate-service`, and
launching the app from it and mirroring works.

**On a webOS 2 TV rooted with lg-webos2-root**, the first time you open the
Channel it runs its boot script, and registers it with the TV's activity
manager to run at every power-on after that. By default that script starts a
**root telnet server with no password** on port 23, and sets the root password to `alpine` if
`/home/root/.ssh/authorized_keys` is missing. Before opening the Channel the
first time, over root ssh:

```sh
touch /var/luna/preferences/webosbrew_telnet_disabled     # the Channel's Telnet switch, off
mkdir -p /home/root/.ssh && chmod 700 /home/root/.ssh
cp /media/developer/persist/root_authorized_keys /home/root/.ssh/authorized_keys
chmod 600 /home/root/.ssh/authorized_keys
```

Releasing: after a release is published, regenerate the repository from the
release's own `.ipk` (its size and SHA-256 go in the manifest) with
`webos-build/hbc-repo.py <ipk> <dir>` and commit the result to the
`gh-pages` branch.

## Setup details

### SSH key

`tv-run.sh` expects the SSH key at `~/.ssh/uf850v_webos`. To use a different
key, edit the `KEY=` line in `tv-run.sh`; `install-ipk.sh` takes the key path
as its third argument.

The TV's sshd is an old OpenSSH (from LG's Dev Mode service), so your SSH
client needs legacy algorithm flags. `tv-run.sh` handles this, but if you SSH manually:

```sh
ssh -o HostKeyAlgorithms=+ssh-rsa -o PubkeyAcceptedAlgorithms=+ssh-rsa \
    -i ~/.ssh/uf850v_webos -p 22 root@<tv-ip>
```

### Toolchain

The build is fully contained in Docker: `build.sh` pulls the pinned
[webosbrew native SDK](https://github.com/webosbrew/native-toolchain)
(buildroot-nc4, glibc 2.12), so nothing from the TV is needed to compile.
The resulting binary requires only `GLIBC_2.4`/`GLIBC_2.7` symbols and
should run on any webOS version. (Older checkouts linked against a
`tv-sysroot/` copy of the TV's glibc 2.19 - no longer required; the
`ci-sysroot` branch keeps it for reference.)

### Install the app

The package (web app + `rpiplay` binary + start script) is built with:

```sh
./webos-build/package-app.sh              # -> webos-build/output/*.ipk
./webos-build/package-app.sh install <tv-ip>   # build and install in one go
```

Installing through the package manager (rather than copying files over the
app dir) makes the application manager re-read appinfo.json. `tv-run.sh`
deploys the same layout directly, without building an ipk.

### Auto-start at boot

`install-ipk.sh` and `tv-run.sh` install `/media/developer/persist/startup.sh`
and register it as a hook at the top of the dev-mode service's
`start-devmode.sh`, which upstart runs as root on every boot. `startup.sh`
then brings up everything RPiPlay needs, and repairs the chain if LG's code
ever resets part of it:

- escapes the dev-mode **jail** (the hook runs chrooted; `test -ef` against
  `/proc/1/root` detects it — a `$(...)` probe once deadlocked the whole
  chain on a substitution pipe, hence the shell builtin)
- keeps `/var/luna/preferences/devmode_enabled` a **directory** (a session
  token file gets deleted when the dev-mode session expires, and the TV then
  wipes all of `/media/developer` — a directory survives, same trick as
  mvpd-autoroot/Homebrew Channel). The real session token is preserved in
  `persist/devmode_token` and `start-devmode.sh` is pointed at it, so LG's
  own session check keeps passing
- starts the **root sshd on port 22**. Four webOS quirks shaped this: LG
  remounts `/media/developer` mid-boot loosening its mode mask (so sshd's
  host key is copied to `/tmp` with 0600 — sshd refuses "too open" host
  keys), the jail's `/home/root/.ssh` is empty (so keys come from
  `persist/root_authorized_keys` via `AuthorizedKeysFile`, bind-mounted and
  identical from every context), binaries mmapped off cryptofs at boot
  execute garbage when LG remounts it (the openssh tree is copied to
  `/tmp/openssh-run`), and a daemon born in the first minutes of boot stops
  answering connections (one deterministic respawn at boot+150 s replaces
  it; daemons born later have always worked). Root pubkey auth works hands-
  off within ~1-3 minutes of power-on.
- starts the towelroot fallback (so `prisoner@:9922` still escalates) and the
  RPiPlay supervisor

It is flock-guarded once-per-boot and safe to re-run at any time:

```sh
ssh <tv> /proc/1/root/bin/busybox chroot /proc/1/root \
    /media/developer/persist/startup.sh
```

The older towelroot-based chain (`start-devmode.sh` hook ->
`persist/autoroot-boot.sh` -> `boot-root.sh`) raced the exploit against boot
and often missed; it is no longer used. If the hook is ever lost (Dev Mode
app re-extracting its service files), the next successful boot re-injects it.

### Waking the TV

The TV can be powered on from the Mac with a Wake-on-LAN magic packet
(`wake-tv.sh`; requires Settings -> Network -> *Mobile TV On*, which keeps
the NIC live in standby). `tv-run.sh` and `install-ipk.sh` do this
automatically when ssh is silent, so a sleeping TV is a ~40 s detour rather
than a trip to the remote. The UI sleep timer reads zero
(`luna-send luna://com.webos.service.tv.time/setSleepTimeInfo
'{"sleepTimeMinute":0}'`); the periodic power-offs are LG's panel-usage
auto-off (`autoPowerOff15Min` in the Settings app), whose key no luna API
on webOS 2.2 exposes for reading. `install-ipk.sh` therefore installs
`persist/powerwatch.sh`, which sets `autoPowerOff15Min` to off once a
minute (see [SAFETY.md](SAFETY.md#33-keep-awake-loop-powerwatchsh)). In the
TV UI: General -> Timer -> *Sleep Timer* off, and if it still powers off by
itself after ~15 min of remote inactivity, turn off the auto-off there.

`rpiplay-start.sh` (installed by the ipk) handles the respawn loop and
reads the TV's name for AirPlay discovery.

## Usage

### Basic

```sh
./webos-build/tv-run.sh <tv-ip>           # deploy and start
./webos-build/tv-run.sh <tv-ip> stop      # stop RPiPlay
```

### Options (environment variables)

```sh
# Video only (lower latency, no audio)
RPIPLAY_NO_AUDIO=1 ./webos-build/tv-run.sh <tv-ip>

# Latency test mode (serves a clock page for measurement)
RPIPLAY_LATENCY_TEST=1 ./webos-build/tv-run.sh <tv-ip>

# Save H.264 after each rotation (debugging)
RPIPLAY_DUMP_DIR=/tmp/rpdump ./webos-build/tv-run.sh <tv-ip>

# Pass extra RPiPlay flags
RPIPLAY_ARGS="-d" ./webos-build/tv-run.sh <tv-ip>
```

### Logs

On the TV: `/tmp/rpiplay.log`

```sh
ssh <tv> 'tail -f /tmp/rpiplay.log'
```

## Compatibility

| webOS | Root method | Status |
|-------|-----------|--------|
| 2.x | [lg-webos2-root](https://github.com/lastowl/lg-webos2-root) | **Tested** (49UF850V) |
| 3.5-4.x | DejaVuln / RootMyTV | Should work (untested) |
| 1.x-3.4 | Hardware NVM mod only | No software root available |
| 4.5+ | Various | Has AirPlay 2 built in |

The current video path uses the TV's Miracast pipeline (`miracast://`), which is
undocumented and may behave differently on other webOS versions. A more portable
path using StarfishMediaAPIs (direct H.264 feed) is planned — see
[WEBOS-PORT.md](WEBOS-PORT.md) for details.

## Performance

- **Latency:** ~50 ms with audio, ~24 ms video-only
- **CPU:** ~20% of one core (RPiPlay) + ~29% (TV pipeline) — the TV has four cores
- Volume control: iPhone slider drives TV volume (0-100, custom curve)
- Rotation: handled automatically (app relaunch + GOP replay, ~0.3-1 s)

## After installing or updating: restart the TV

On webOS 2 installing or updating any app that has a background service
(this one, the Homebrew Channel) makes the system reload its permissions,
which leaves LG's video player stuck until the TV restarts: mirroring
connects but the screen stays black. Restart the TV once after installing.
If you forget, the app says so when you mirror and, on a rooted TV, offers
to restart it with OK.

## Related projects

- **[danlflh/uxplay-webos](https://github.com/danlflh/uxplay-webos)** — an
  AirPlay **2** receiver for rooted webOS TVs (3.9+), built on UxPlay: PIN
  pairing, native app, direct hardware-decoder feed. If you want AirPlay 2
  or your TV runs webOS 3.5+, that is the one to use; ours focuses
  on older sets (tested on webOS 2.2) with AirPlay 1 mirroring, 1080p,
  measured low latency and boot autostart. The two projects are complementary
  — worth a star.

## Technical documentation

See [WEBOS-PORT.md](WEBOS-PORT.md) for the full technical deep-dive: how the
Miracast trick works, rotation handling, audio transcode, build system
internals, latency measurements, and cross-TV research.
