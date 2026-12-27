# RPiPlay for LG webOS TVs

Turns an older LG TV into an AirPlay receiver. Play music, send videos and
mirror your screen from an iPhone, iPad or Mac, with no Apple TV and no extra
box. It runs on the TV itself.

This is a fork of [FD-/RPiPlay](https://github.com/FD-/RPiPlay), extended from
AirPlay 1 mirroring to AirPlay 2.

> **Which version?** On the
> [releases page](https://github.com/lastowl/RPiPlay/releases):
>
> - **1.4.0** is the stable version: AirPlay 1 screen mirroring, with or without
>   root.
> - **1.5.40 beta** adds everything marked **1.5** below. It needs a rooted TV.
>
> They are the same app, so installing one replaces the other.

## What it does

| | |
|---|---|
| **Screen mirroring** | Picture and sound up to 1080p at 60 fps, with rotation. About 50 ms behind the phone. **1.5** adds HEVC and larger sizes where the TV can decode them. |
| **Music** (1.5) | AirPlay 2 with title, artwork, progress and lossless up to 24-bit/48 kHz. The sender picks the format, and Macs usually send AAC. |
| **Lyrics** (1.6) | In the music view the Blue button shows the song's lyrics from [LRCLIB](https://lrclib.net). Nothing is sent until you press it. Then the title, artist, album and length go to that site. Contributed by lonpetrov. |
| **Several speakers** (1.5) | Plays in step with other AirPlay 2 speakers. |
| **Video** (1.5) | Plays a video link from an app or Safari on the TV itself, with seeking, subtitles and audio tracks. |
| **Remote control** | The phone's volume slider sets the TV's volume. **1.5**: the TV remote can play, pause, skip and seek. |
| **Access** | A code the first time, a code every time, a password, or open to your network. |
| **Apple Home** (1.5) | Screen on and off, inputs, apps and volume, through a separate companion program, which is not in the beta yet. |

## AirPlay features

This table is for **1.5 on a rooted TV**. Apple does not publish the receiver
specification, so the list comes from public research and from watching what
Apple devices send.

✅ works with an Apple device · 🧪 built and tested with our own sender, but no
Apple device has used it yet · ❌ not added · 🔒 needs a licence or certificate
from Apple · 📺 limited by the TV · – not part of that version

This is about the protocol only. What the TV itself can and cannot do is in
[TV limits](#tv-limits).

| Feature | AirPlay 1 | AirPlay 2 | Notes |
|---|:-:|:-:|---|
| **Connecting** | | | |
| Found on the network | ✅ | ✅ | |
| Open access | ✅ | ✅ | |
| Code on the TV | ✅ | ✅ | The first time, or every time |
| Fixed password | 🧪 | ✅ | |
| Encrypted control connection | – | ✅ | HomeKit-style pairing |
| FairPlay setup for mirroring | ✅ | ✅ | |
| FairPlay setup for Mac Music | ✅ | – | |
| Unencrypted audio | 🧪 | – | Open access only |
| IPv6 | 🧪 | ✅ | Music from an iPhone. Off by default |
| RSA-encrypted audio | ❌ | – | Used by old, non-Apple senders |
| Apple device authentication (MFi) | – | 🔒 | Tested and working with a valid certificate. We do not provide certificates or support for this |
| Connecting without shared Wi-Fi | ❌ | ❌ | Optional |
| **Sound** | | | |
| Sound while mirroring (AAC-ELD) | ✅ | ✅ | |
| Live lossless, 16-bit/44.1 kHz | ✅ | ✅ | |
| Live lossless, 24-bit or 48 kHz | – | 🧪 | A Mac's Sound output sends 16-bit/44.1 kHz even if only 24-bit/48 kHz is offered. Music's own AirPlay button uses the buffered formats below |
| Buffered AAC | – | ✅ | What Macs normally send |
| Buffered lossless, up to 24-bit/48 kHz | – | ✅ | Macs need a hidden setting |
| PCM and AAC music | 🧪 | – | A Mac sent lossless even when only PCM was offered |
| 5.1 music | – | ✅ | Mixed down to stereo. Macs need a hidden setting |
| 7.1 and Dolby Digital Plus music | – | 🧪 | Mixed down to stereo |
| Asking again for lost sound | ✅ | ✅ | Tested with a Mac by dropping packets on purpose |
| Apple's spatial audio format (APAC) | – | ❌ | We have no decoder for it |
| **Timing and groups** | | | |
| Clock sync with the sender | ✅ | ✅ | NTP for AirPlay 1 and mirroring, PTP for AirPlay 2 music |
| Playing in step with other speakers | – | ✅ | |
| Joining and leaving a group | – | ✅ | |
| Stereo pairs | – | ❌ | Optional |
| **Controls** | | | |
| Volume and mute from the phone | ✅ | ✅ | |
| TV volume shown on the phone | ✅ | ✅ | |
| Title, artwork and progress | ✅ | ✅ | |
| Play, pause, skip and seek from the TV remote | ✅ | ✅ | Seeking was tried with a Mac |
| **Mirroring** | | | |
| H.264 up to 1080p60 | ✅ | ✅ | |
| HEVC and larger sizes | – | ✅ | See [TV limits](#tv-limits) |
| Rotation | ✅ | ✅ | |
| Changing quality during a session | – | 🧪 | Macs accept the change but keep their picture size |
| **Video and photos** | | | |
| Video links: play, pause, seek, stop | ✅ | ✅ | AirPlay 1 needs open access |
| HLS streams, H.264 | ✅ | ✅ | On-demand, in `.ts` form, with adaptive quality, captions and seeking |
| HLS streams, HEVC up to 4K | ✅ | ✅ | From the sending device, or from a server named in the `hls-origin` file. 4K takes several seconds to start |
| HLS live streams | ✅ | ✅ | H.264 in `.ts` form. Rewinding within the stream works |
| Fragmented MP4, as HLS streams or single files | ✅ | ✅ | H.264 and HEVC. LG's player cannot read these, so they are repackaged on the TV without re-encoding. Live streams in this form do not play yet |
| HEVC video links, up to 4K | ✅ | ✅ | Played from an iPhone and a Mac |
| Video held on the sending device | – | ✅ | Tried with Safari on a Mac |
| Queues and next item | – | ✅ | |
| Subtitles and audio tracks | – | ✅ | On H.264 and HEVC streams. Chosen on the sender, or with the yellow and green buttons |
| Photos | 🧪 | 🧪 | The iPhone Photos app uses mirroring instead |
| Slideshows | 🧪 | – | |
| HDR10 and Dolby Vision | – | ❌ | Optional |
| Protected video (FairPlay Streaming) | 🔒 | 🔒 | Netflix, bought films and similar |

## TV limits

These come from the TV, not from AirPlay. They were measured on the LG 49UF850V
(2015, webOS 2.2.3), and another model may do better or worse.

**If 60 fps is too much, a lower frame rate often works at the same size.** For
example, VP9 plays in 4K at 24 and 30 fps, but too slowly at 60.

| | On this TV | Limited by |
|---|---|---|
| Mirroring in H.264 | 1080p at 60 fps. Above that, 30 fps: 3456×1590 played at 30 and failed at 60 | Video decoder |
| Mirroring in HEVC | 1440p at 60 fps by default. Wider pictures at 60 fps need the experimental Adaptive setting, or they break up | Video decoder |
| HEVC video | 4K at 24 and 60 fps both played | – |
| VP9 video | 4K at 24 and 30 fps. At 60 fps, 1080p works, 1440p is experimental and 4K plays too slowly | Processor and video driver |
| 24-bit music | Decoded and sent to the TV's sound system at 24 bits. If you choose the PulseAudio sound route, the TV plays it at 16 | PulseAudio on webOS 2 |
| Switching on over AirPlay | Works from screen-off, not from a full power-off | Nothing runs when the TV is off |
| After installing an app | Black screen until the TV is restarted once | webOS 2 |

VP9 is an extra, not part of AirPlay. A direct link to a VP9 file plays on its
own, but VP9 streams need an app that supports this receiver's extension.

## With and without root

| | Rooted | Developer Mode only |
|---|---|---|
| Screen mirroring | Yes | Yes |
| Music to this TV | Yes | From 1.6, being tested |
| Music in step with other speakers | Yes | No. AirPlay 2 groups keep time on network ports 319 and 320, and webOS does not let ordinary apps open them |
| Starts with the TV | Yes | No. Open the app after each power-on |
| Name shown on the phone | The TV's own name | "LG TV", because apps cannot read the TV's name |
| Turn the screen off from the menu | Yes | No |
| Apple Home | [Homebridge](#apple-home-without-root) for now. Our companion comes later | [Homebridge](#apple-home-without-root) |

From 1.6 one package covers both. It is not released yet, and not tested on a TV
without root. Until then, use 1.4.0 without root: 1.5 needs root.

### Apple Home without root

You don't need this project for that. If you run
[Homebridge](https://homebridge.io) on a NAS, a Raspberry Pi or another computer
that stays on, the
[homebridge-lgwebos-tv](https://github.com/grzegorz914/homebridge-lgwebos-tv)
plugin controls LG TVs through the same connection as LG's phone app. Nothing is
installed on the TV. Going by its documentation and code:

- It covers power, inputs, apps and volume.
- It can control several TVs. Each is its own accessory and is paired separately
  in the Home app.
- It switches a TV on with Wake-on-LAN. Whether an older TV wakes from a full
  power-off depends on the model.
- Turning off only the screen needs webOS 4 or later. On older rooted TVs, our
  companion can do that.

Give the TV a fixed IP address, turn on **LG Connect Apps** in its network
settings, and accept the prompt on the TV the first time. We have not tested the
plugin ourselves.

## Which TVs

LG TVs without AirPlay of their own. Most sets with webOS 4.5 or later have it
built in.

It is developed on an LG 49UF850V with webOS 2.2.3, rooted with
[lg-webos2-root](https://github.com/lastowl/lg-webos2-root). Reports from other
models are welcome.

Mirroring uses a video player inside the TV that LG does not document, so it can
behave differently from one model to the next. If the picture breaks up, choose
**Standard** quality in the app.

## Install

**Rooted.** Read [SAFETY.md](webos-build/SAFETY.md) first. It lists every change
made to the TV, including an SSH server and a boot script, and how to undo each.
Then download the `.ipk` from the
[releases page](https://github.com/lastowl/RPiPlay/releases) and run:

```sh
git clone https://github.com/lastowl/RPiPlay.git
cd RPiPlay
./webos-build/install-ipk.sh com.rpiplay.airplay_<version>_all.ipk <tv-ip> [ssh-key]
```

**Without root.** Install the 1.4.0 `.ipk` with `ares-install` or another
Developer Mode installer, then open **RPiPlay AirPlay Mirror** on the TV.

**Homebrew Channel.** Add `https://lastowl.github.io/RPiPlay/apps.json` as a
repository (the capitals matter), then install **RPiPlay AirPlay Mirror**. This
installs 1.4.0. The beta is only on the releases page.

Restart the TV once after installing or updating. On webOS 2, installing any app
leaves LG's video player showing a black screen until then.

[INSTALL.md](webos-build/INSTALL.md) has the full instructions, including
building from source with Docker.

## Use

- **Mirror:** Control Centre → Screen Mirroring → choose the TV.
- **Music or video:** tap the AirPlay button in the app and choose the TV.
- **Settings:** open **RPiPlay AirPlay Mirror** on the TV for access, picture
  quality and sound.

## Documentation

| | |
|---|---|
| [INSTALL.md](webos-build/INSTALL.md) | Requirements, install, build, logs |
| [SAFETY.md](webos-build/SAFETY.md) | Every change made to the TV, and how to undo it |
| [WEBOS-PORT.md](webos-build/WEBOS-PORT.md) | How the port works |
| [AIRPLAY-SPEC.md](AIRPLAY-SPEC.md) | How AirPlay 1 and 2 receivers work, for people writing their own |

## Credits and licence

Built on [RPiPlay](https://github.com/FD-/RPiPlay) by FD- and its sources:
dsafa22's AirPlay mirroring server, Juho Vähä-Herttua's
[ShairPlay](https://github.com/juhovh/shairplay), EstebanKubata's
[PlayFair](https://github.com/EstebanKubata/playfair), and others.
[README.upstream.md](README.upstream.md) has the full list and the original
Raspberry Pi instructions. The webOS build uses the
[webosbrew native toolchain](https://github.com/webosbrew/native-toolchain).
The beta is packaged with
[Shairport Sync](https://github.com/mikebrady/shairport-sync),
[FFmpeg](https://ffmpeg.org), [Opus](https://opus-codec.org) and
[libconfig](https://github.com/hyperrealm/libconfig).

The AirPlay 1 code pairing (`lib/srp.c` and parts of `lib/crypto.c`,
`lib/pairing.c` and `lib/raop_handlers.h`) comes from
[UxPlay](https://github.com/FDH2/UxPlay) (GPL v3), which uses Tom Cocagne's
[csrp](https://github.com/cocagne/csrp) (MIT). The AirPlay 2 pairing
(`lib/hap_pairing.c`, 1.5), the access modes and the limit on guessing codes were
written for this project. `lib/fairplay_v2.c` (1.5) is by Omar Roth.

Licensed under the GNU GPL v3, like the original. See [LICENSE](LICENSE).

Not affiliated with Apple or LG. AirPlay is a trademark of Apple Inc.
