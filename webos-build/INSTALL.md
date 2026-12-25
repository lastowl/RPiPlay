# Installing RPiPlay on an LG webOS TV

AirPlay mirroring on your LG TV — no Apple TV, no Raspberry Pi.

**Choose a package before installing.** These results apply to the LG
49UF850V-ZB running webOS 2.2.3. Other models may differ.

- **Stable 1.4.0** does AirPlay 1 mirroring, with or without root. For an
  unrooted TV, go directly to [Developer Mode](#without-root-developer-mode-only).
- **Beta 1.5.40** needs root. It adds AirPlay 2 music, playing in step with
  other speakers, video links and larger mirroring.

Both use the app ID `com.rpiplay.airplay`, so installing one replaces the
other.

**Access.** Settings in `/media/developer/persist/rpiplay.conf` win over those
made in the app. The app marks them `(root)` and locks them. If password access
is chosen without a valid password, the TV shows a PIN instead.

Read [SAFETY.md](SAFETY.md) before using the root installer. It describes
the SSH server, boot script changes and how to undo them.

## What you need for the root installer

- A rooted LG webOS TV with SSH access
- A Mac or Linux machine on the same network (for building and deploying)
- Docker (for the cross-compiler)

### Rooting your TV

For webOS 2.x TVs, see
[lg-webos2-root](https://github.com/lastowl/lg-webos2-root), tested on the
49UF850V.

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
own, see [building the beta](#building-the-beta)) and run:

```sh
./webos-build/install-ipk.sh com.rpiplay.airplay_<version>_all.ipk 192.168.50.99
```

That one command installs the app and binary through the TV's package
manager, makes them executable, sets up autostart at boot and starts
RPiPlay right away. It needs the same root SSH access and key as above
(different key: pass it as a third argument).

### Going back to 1.4.0

Remove the beta as described in [SAFETY.md](SAFETY.md), then install the 1.4.0
`.ipk` with the command above.

## Building the beta

Run these from the repository, in this order. The first step makes the Docker
image and takes about 10 minutes. The others download FFmpeg, Opus, popt and
Shairport Sync, and check each against a fixed SHA-256.

```sh
docker build -t rpiplay-webos-builder webos-build
./webos-build/build-media.sh
./webos-build/buffered_alac_build.sh
./webos-build/build-classic.sh
RPIPLAY_PACKAGE_INTEGRATED=1 ./webos-build/build.sh
RPIPLAY_PACKAGE_INTEGRATED=1 ./webos-build/package-app.sh
```

The package lands in `webos-build/output/integrated/`.

## Without root (Developer Mode only)

Use **stable 1.4.0** for AirPlay 1 mirroring. Skip the root installation
script and boot setup.

1. Install the stable package using your Developer Mode installer or the SDK.

   ```sh
   ares-install --device <your-tv> com.rpiplay.airplay_1.4.0_all.ipk
   ```

2. Open **RPiPlay AirPlay Mirror** and select **LG TV** in Screen Mirroring
   on the iPhone.
3. Press Back or Home to leave the app. The receiver stays available until
   the TV powers off. Reopen the app after the next power-on.

Renew the session in LG’s Developer Mode app before it expires. LG removes
Developer Mode apps when the session expires.

The app cannot start with the TV, read the TV's own name or turn the screen off
without root. AirPlay 2 music needs network ports 319 and 320, which webOS does
not let ordinary apps open.

On a rooted TV the app service detects the existing receiver and avoids
starting a second copy.

### From the Homebrew Channel

In the Homebrew Channel's settings, add the repository
`https://lastowl.github.io/RPiPlay/apps.json` (the capitals in `RPiPlay`
matter: lowercase gives "404"), then install **RPiPlay AirPlay Mirror**. Selecting
a repository in that settings list removes it.

This installs **1.4.0**. Open the app once after switching the TV on, as above.
To get the 1.5 beta or to start with the TV, use
[install-ipk.sh](#install-the-prebuilt-package) instead: the Channel installs
the app but not the boot script. Restart the TV once after installing.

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

Releasing: betas stay off the Channel. After a stable release is published, regenerate the repository from the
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

### Music controls (1.5)

Choose Hybrid for a single TV entry in the Mac Music app's AirPlay picker.
In AirPlay 1 mode, use the [separate Music entry](#optional-airplay-1-music-speaker)
if the main TV entry fails to start audio.
With Spotify Desktop, keep Spotify on This computer and select the TV
in macOS System Settings → Sound → Output. The Magic Remote pointer can
click Previous, Rewind, Play/Pause, Forward or Next on the music screen.
Clicking the cover or title also controls playback.

Use OK to play or pause. Left and right request a seek in the current
track. Up and down change tracks. Seek distance depends on the sender.
Use the sender's timeline for precise positioning or if a seek does
nothing. If there is no return channel the screen directs you to the
sending device. AirPlay 1 can also control a compatible sender via DACP.
If the screen shows System audio, elapsed time is an estimate.

### Optional AirPlay 1 music speaker

**Separate AirPlay 1 music speaker** adds an audio-only destination, off by default. It accepts playback from
anyone on the network. Use it only on a trusted network. A PIN or password
disables it.

1. In the receiver settings, choose **Hybrid** or **AirPlay 1** for
   **AirPlay mode** and **Anyone on the network** for access.
2. Turn on **Separate AirPlay 1 music speaker**. Changing this setting
   restarts AirPlay and interrupts active playback.
3. In Music on the Mac, select only the entry ending in **Music**.
   For example, a TV called **Living Room** adds **Living Room Music**.
   Use the sender for playback controls. Keep using **Living Room**
   for photos, mirroring, video and AirPlay 2 in Hybrid.

The speaker requires the default `mirror` profile. The root configuration
can force the setting with `classic=0` or `classic=1`. Access, profile
and AirPlay mode restrictions still apply.

### Music recovery

Leave **Music output** on **Auto**. On rooted 49UF850V and 49UF850V-ZB sets it
plays through OpenMAX, which takes 24-bit sound and keeps steady time with other
speakers. Other sets start with PulseAudio. If the output fails or stops taking
music, Auto switches to the other one, at most once per session. You may hear a
gap while playback catches up. Your choice stays after a restart.

The delay of the TV's own speakers is corrected. For a soundbar, put the extra
delay in milliseconds (0 to 500) in `/media/developer/persist/audio-delay`.

### Screen mirroring quality

Open RPiPlay on the TV while idle. Select **Mirroring quality** and press
**OK** to cycle through the choices. Allow a few seconds for the receiver
to restart before reconnecting. The phone chooses the actual encoded
size and may use a smaller image to preserve its aspect ratio.

| Menu choice | Receiver offer | Configuration value |
| --- | --- | --- |
| Auto | Balanced on the tested 49UF850V or 49UF850V-ZB with AirPlay 2 or Hybrid, otherwise Standard | `auto` |
| Standard | 1080p60 H.264 | `hd60` |
| Balanced | 1440p60 with HEVC available | `qhd60` |
| Wide | 3168×1782 at 60 fps with HEVC available. Tested at 3168×1458 in iPhone landscape without timing changes or a Mac helper | `fit60` |
| High resolution, HEVC | 4K30 HEVC with AirPlay 2 or Hybrid | `hevc30` |
| High resolution, H.264 | 4K30 H.264 | `uhd30` |
| Experimental | 4K60 with HEVC available. Can produce coloured bands on the 49UF850V | `hevc60` |
| Adaptive | Experimental 4K60 HEVC offer with timing adjustments on 49UF850V-ZB | `adaptive` |

Adaptive requires AirPlay 2 or Hybrid on this exact model. Other combinations
use Auto. For matching 60 fps HEVC streams, it changes decoder timing metadata
for 3200×1474 (59), 3456×1590 (51) and 3840×1768 (42). Frame timestamps and
encoded pictures stay intact. Other streams pass through unchanged. If the
picture breaks up after rotation, return to Auto and reconnect.

Auto queries the TV model at startup. It uses previously measured results
and does not benchmark the decoder. An unavailable model query falls
back to Standard. AirPlay 1 falls back to Standard for HEVC choices.

In Auto, an LG playback error 100 during active HEVC mirroring switches
the next connection to 1080p60 H.264 after the player closes. Restarting
the receiver re-evaluates the model. Manual choices and temporary probes
do not trigger the fallback. A scrambled picture without a decoder error
cannot trigger it either. Select Standard manually in that case.

For rooted installations, `quality` in `/media/developer/persist/rpiplay.conf`
overrides the app preference. The supervisor passes the validated value
as `RPIPLAY_MIRROR_QUALITY`. Install the app page, service, supervisor
and receiver together. A binary-only test deployment cannot upgrade
the settings path on its own.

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
connects but the screen stays black. `install-ipk.sh` restarts the TV for
you and waits for the receiver to come back (`--no-reboot` skips that).
If you install any other way, restart the TV once yourself.
If you forget, the app says so when you mirror and, on a rooted TV, offers
to restart it with OK.

## Related projects

- **[danlflh/uxplay-webos](https://github.com/danlflh/uxplay-webos)** — an
  AirPlay **2** receiver for rooted webOS TVs (3.9+), built on UxPlay: PIN
  pairing, native app, direct hardware-decoder feed. This fork targets the
  older 49UF850V on webOS 2.2, with AirPlay 1 mirroring in 1.4.0 and AirPlay 2
  in the 1.5 beta.

## Technical documentation

See [WEBOS-PORT.md](WEBOS-PORT.md) for the full technical deep-dive: how the
Miracast trick works, rotation handling, audio transcode, build system
internals, latency measurements, and cross-TV research.
