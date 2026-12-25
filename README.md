# RPiPlay for LG webOS TVs

AirPlay screen mirroring from an iPhone or iPad to older LG TVs, with no
Apple TV and no Raspberry Pi. This is a fork of
[FD-/RPiPlay](https://github.com/FD-/RPiPlay) that runs directly on the TV.

> **Status: not ready for general use yet.** The rooted install was tested
> on an LG 49UF850V (webOS 2.2.3). That install patches the
> TV's developer-mode boot script. Please don't install it on a TV you
> depend on until the
> [beta-readiness gate](webos-build/TODO.md#beta-readiness-gate-before-any-other-persons-tv-runs-this)
> is done.
>
> It can also run **without root**, in plain Developer Mode: install the
> package with your usual dev-mode tool and open the app once after each
> time the TV is switched on. See [Without root](webos-build/INSTALL.md#without-root-developer-mode-only).

## What works

- Screen mirroring with sound at 1080p, from Control Centre → Screen Mirroring
- Low delay: **~50 ms** with audio, ~24 ms video only (measured from phone
  screen to TV picture)
- Rotation, handled automatically
- The iPhone's volume slider controls the TV's volume
- Rooted: starts at boot and appears under the TV's own network name
- Without root: starts when you open the app, as "LG TV"
- Uses ~20% of one CPU core (the TV has four)

It speaks AirPlay 1 mirroring, which every current iPhone still supports.

The first time an iPhone or Mac mirrors, the TV shows a 4-digit code to
type in; after that the device connects straight away. You can change this
in the app's settings (open it from the TV): a code every time, a fixed
password, or anyone on your network. On a rooted TV the same menu turns
the screen off with AirPlay left on, now or after a chosen idle time.

After installing or updating, restart the TV once: on webOS 2 installing
an app leaves LG's video player stuck (a black screen) until a restart.

## Who it's for

LG TVs that lack AirPlay 2, roughly 2014–2018 models (webOS 1.x–4.0).
Sets with webOS 4.5 or later already have AirPlay 2 built in.

| webOS | Root method | Status |
|---|---|---|
| 2.x | [lg-webos2-root](https://github.com/lastowl/lg-webos2-root) | **Tested** (49UF850V) |
| 3.5–4.x | [DejaVuln](https://github.com/throwaway96/dejavuln-autoroot) / [RootMyTV](https://rootmy.tv) | iPhone mirroring picture confirmed in Developer Mode on LG 43UJ634V (webOS 3.9, firmware 06.10.75, RPiPlay 1.4.0). Other models and rooted installs are unverified. |
| 1.x–3.4 | Hardware NVM mod only | No software root available |
| 4.5+ | — | AirPlay 2 built in |

The video path uses the TV's internal Miracast player.

### Standalone AirPlay audio (experimental)

Choose **LG TV** from the iPhone's audio output picker while the TV receiver
is running. The standalone player accepts ALAC at 44.1 kHz, 16-bit stereo,
with 352 samples per packet. The TV app plays the decoded PCM with Web Audio.
This path is available in Developer Mode. Screen mirroring continues to use
the existing Miracast player and AAC audio.
AirPlay Music displays the supplied cover artwork in a full-screen view,
with the track title, artist and album overlaid.
The Miracast pipeline runs during screen mirroring and releases its media
queues when the last mirroring session ends. Standalone audio uses Web Audio.

Standalone audio from an iPhone was verified on an LG 43UJ634V running
webOS 3.9 (firmware 06.10.75) in Developer Mode, using the TV's speakers.

The webOS build includes the ALAC decoder from
[FFmpeg 8.1.4](https://ffmpeg.org/releases/ffmpeg-8.1.4.tar.xz). The pinned
source and static build configuration are in
[`webos-build/Dockerfile`](webos-build/Dockerfile).

## Install

Rooted TVs:

1. **Read [SAFETY.md](webos-build/SAFETY.md).** It lists everything the
   install changes on the TV, including a root ssh server on port 22 and a
   patch to the dev-mode boot script, and gives an undo command for each.
2. Download `com.rpiplay.airplay_<version>_all.ipk` from the
   [releases page](https://github.com/lastowl/RPiPlay/releases).
3. With root ssh to the TV set up:

   ```sh
   git clone https://github.com/lastowl/RPiPlay.git
   cd RPiPlay
   ./webos-build/install-ipk.sh com.rpiplay.airplay_<version>_all.ipk <tv-ip> [ssh-key]
   ```

Without root, install the same `.ipk` with the webOS SDK's `ares-install`
or a dev-mode installer, and open **RPiPlay AirPlay Mirror** on the TV.

With the [Homebrew Channel](https://www.webosbrew.org), add the repository
`https://lastowl.github.io/RPiPlay/apps.json` in its settings (capitals
matter: `rpiplay` gives "404") and install RPiPlay AirPlay Mirror from there.

Full instructions, including building from source with Docker, are in
[webos-build/INSTALL.md](webos-build/INSTALL.md).

## Documentation

| | |
|---|---|
| [INSTALL.md](webos-build/INSTALL.md) | Requirements, rooting links, build, install, usage, logs |
| [SAFETY.md](webos-build/SAFETY.md) | Every change made to the TV, and how to undo it |
| [WEBOS-PORT.md](webos-build/WEBOS-PORT.md) | How it works: the Miracast pipeline, rotation, audio, build system |
| [TODO.md](webos-build/TODO.md) | Status, open issues, research on other TVs |
| [LATENCY-MEASUREMENTS.md](webos-build/LATENCY-MEASUREMENTS.md) | How the delay figures were measured |

## Related projects

- **[danlflh/uxplay-webos](https://github.com/danlflh/uxplay-webos)**: an
  AirPlay **2** receiver for rooted webOS 3.9+ TVs, built on UxPlay, with
  a native app. If your TV runs webOS 3.5 or later, try
  that one. This fork focuses on older sets (webOS 2.2), 1080p, low
  measured delay and starting at boot.

## Credits and license

Built on [RPiPlay](https://github.com/FD-/RPiPlay) by FD- and its sources:
dsafa22's AirPlay mirroring server, Juho Vähä-Herttua's
[ShairPlay](https://github.com/juhovh/shairplay), EstebanKubata's
[PlayFair](https://github.com/EstebanKubata/playfair), and others. Upstream's
README, with the full author list and the original Raspberry Pi
instructions, is kept as [README.upstream.md](README.upstream.md). The webOS
build uses the [webosbrew native toolchain](https://github.com/webosbrew/native-toolchain).

AirPlay code pairing (SRP pair-setup-pin, `lib/srp.c` and the pairing
changes in `lib/crypto.c`, `lib/pairing.c` and `lib/raop_handlers.h`) is
ported from [UxPlay](https://github.com/FDH2/UxPlay) (GPL v3), which uses
Tom Cocagne's [csrp](https://github.com/cocagne/csrp) (MIT).

Licensed under the GNU GPL v3, like upstream. See [LICENSE](LICENSE).

Not affiliated with Apple or LG. AirPlay is a trademark of Apple Inc.
