# RPiPlay for LG webOS TVs

Turns an older LG TV into an AirPlay receiver. Play music, send videos and
mirror your screen from an iPhone, iPad or Mac, with no Apple TV and no extra
box. It runs on the TV itself.

This is a fork of [FD-/RPiPlay](https://github.com/FD-/RPiPlay), extended from
AirPlay 1 mirroring to AirPlay 2.

> **Which version?** The latest [release](https://github.com/lastowl/RPiPlay/releases)
> is **1.4.0**, with AirPlay 1 screen mirroring. Everything marked **1.5** below
> comes with the next release.

## What it does

| | |
|---|---|
| **Screen mirroring** | Picture and sound up to 1080p at 60 fps, with rotation. About 50 ms behind the phone. **1.5** adds HEVC and larger sizes where the TV can decode them. |
| **Music** (1.5) | AirPlay 2 with title, artwork, progress and lossless up to 24-bit/48 kHz. The sender picks the format, and Macs usually send AAC. |
| **Several speakers** (1.5) | Plays in step with other AirPlay 2 speakers. |
| **Video** (1.5) | Plays a video link from an app or Safari on the TV itself, with seeking, subtitles and audio tracks. |
| **Remote control** | The phone's volume slider sets the TV's volume. **1.5**: the TV remote can play, pause, skip and seek. |
| **Access** | A code the first time, a code every time, a password, or open to your network. |
| **Apple Home** (1.5) | Screen on and off, inputs, apps and volume, through a separate companion program. |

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
| IPv6 | 🧪 | 🧪 | Off by default |
| RSA-encrypted audio | ❌ | – | Used by old, non-Apple senders |
| Apple device authentication (MFi) | – | 🔒 | Tested and working with a valid certificate. We do not provide certificates or support for this |
| Connecting without shared Wi-Fi | ❌ | ❌ | Optional |
| **Sound** | | | |
| Sound while mirroring (AAC-ELD) | ✅ | ✅ | |
| Live lossless, 16-bit/44.1 kHz | ✅ | ✅ | |
| Live lossless, 24-bit or 48 kHz | – | 🧪 | |
| Buffered AAC | – | ✅ | What Macs normally send |
| Buffered lossless, up to 24-bit/48 kHz | – | ✅ | Macs need a hidden setting |
| PCM and AAC music | 🧪 | – | |
| 5.1 music | – | ✅ | Mixed down to stereo. Macs need a hidden setting |
| 7.1 and Dolby Digital Plus music | – | 🧪 | Mixed down to stereo |
| Asking again for lost sound | 🧪 | 🧪 | |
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
| Play, pause, skip and seek from the TV remote | ✅ | ✅ | |
| Remote-control data channel | – | 🧪 | |
| **Mirroring** | | | |
| H.264 up to 1080p60 | ✅ | ✅ | |
| HEVC and larger sizes | – | ✅ | See [TV limits](#tv-limits) |
| Rotation | ✅ | ✅ | |
| Changing quality during a session | – | 🧪 | Macs accept the change but keep their picture size |
| **Video and photos** | | | |
| Video links: play, pause, seek, stop | ✅ | ✅ | AirPlay 1 needs open access |
| HLS streams, H.264 | ✅ | ✅ | On-demand, in `.ts` form, with adaptive quality, captions and seeking |
| HLS streams, HEVC up to 4K | 🧪 | ✅ | From the sending device, or from a server named in the `hls-origin` file |
| HLS live streams | 🧪 | 🧪 | A short H.264 live test played. Rewinding live TV is not covered |
| HLS streams in fragmented MP4 | 📺 | 📺 | See [TV limits](#tv-limits) |
| HEVC video links, up to 4K | 🧪 | ✅ | Played from an iPhone and a Mac |
| Video held on the sending device | – | ✅ | Tried with Safari on a Mac |
| Queues and next item | – | ✅ | |
| Subtitles and audio tracks | – | ✅ | |
| Photos | 🧪 | 🧪 | The iPhone Photos app uses mirroring instead |
| Slideshows | 🧪 | – | |
| HDR10 and Dolby Vision | – | ❌ | Optional |
| Protected video (FairPlay Streaming) | 🔒 | 🔒 | Netflix, bought films and similar |

## TV limits

These come from the TV, not from AirPlay. They were measured on the LG 49UF850V
(2015, webOS 2.2.3), and another model may do better or worse.

| | On this TV | Limited by |
|---|---|---|
| Mirroring in HEVC | Works. Auto uses 1440p at 60 fps. The widest sizes need the experimental Adaptive setting, or the picture breaks up | Video decoder |
| HEVC video | Up to 4K at 60 fps | – |
| VP9 video | Up to 4K at 30 fps. 1440p at 60 fps is experimental, and 4K at 60 fps plays too slowly | Processor and video driver |
| HLS video in fragmented MP4 | LG's player stalls on it. Apps that support this receiver's extension get it repackaged on the TV | LG's video player |
| 24-bit music | Received and decoded at 24 bits, but the sound hardware was measured running at 16 | Sound output |
| Switching on over AirPlay | Works from screen-off, not from a full power-off | Nothing runs when the TV is off |
| After installing an app | Black screen until the TV is restarted once | webOS 2 |

VP9 is an extra, not part of AirPlay. A direct link to a VP9 file plays on its
own, but VP9 streams need an app that supports this receiver's extension.

## With and without root

| | Rooted | Developer Mode only |
|---|---|---|
| Screen mirroring | Yes | Yes |
| AirPlay 2 music and several speakers | Yes | No. AirPlay 2 keeps time on network ports 319 and 320, and webOS does not let ordinary apps open them |
| Starts with the TV | Yes | No. Open the app after each power-on |
| Name shown on the phone | The TV's own name | "LG TV", because apps cannot read the TV's name |
| Turn the screen off from the menu | Yes | No |
| Apple Home companion | Yes | No |

Without root, use 1.4.0. From 1.5 the package needs root.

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
repository (the capitals matter), then install **RPiPlay AirPlay Mirror**.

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

## Credits and licence

Built on [RPiPlay](https://github.com/FD-/RPiPlay) by FD- and its sources:
dsafa22's AirPlay mirroring server, Juho Vähä-Herttua's
[ShairPlay](https://github.com/juhovh/shairplay), EstebanKubata's
[PlayFair](https://github.com/EstebanKubata/playfair), and others.
[README.upstream.md](README.upstream.md) has the full list and the original
Raspberry Pi instructions. The webOS build uses the
[webosbrew native toolchain](https://github.com/webosbrew/native-toolchain).

The AirPlay 1 code pairing (`lib/srp.c` and parts of `lib/crypto.c`,
`lib/pairing.c` and `lib/raop_handlers.h`) comes from
[UxPlay](https://github.com/FDH2/UxPlay) (GPL v3), which uses Tom Cocagne's
[csrp](https://github.com/cocagne/csrp) (MIT). The AirPlay 2 pairing
(`lib/hap_pairing.c`, 1.5), the access modes and the limit on guessing codes were
written for this project. `lib/fairplay_v2.c` (1.5) is by Omar Roth.

Licensed under the GNU GPL v3, like the original. See [LICENSE](LICENSE).

Not affiliated with Apple or LG. AirPlay is a trademark of Apple Inc.
