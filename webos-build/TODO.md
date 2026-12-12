# webOS port: status and remaining work

Target: LG 49UF850V, webOS 2.2.3 (MStar LM15U, ARMv7 soft-float, glibc 2.19,
GStreamer 1.2.4). RPiPlay runs as root outside the dev-mode jail and streams
RTP/MPEG-TS to 127.0.0.1:5000, which the `com.rpiplay.airplay` web app plays
through the TV's Miracast media pipeline (`miracast://` video source).

## Working

- Mirroring with sound (AAC-ELD -> AAC-LC re-encode, muxed into the TS)
- Latency stays flat (arrival-time timestamps; see `stamp()`)
- AirPlay name follows the TV's network name (`tv-run.sh`)
- Auto-start at boot: `startup.sh` (hooked into `start-devmode.sh` by upstart)
  brings up root ssh on :22 (pubkey, hands-off within ~1-3 min of power-on)
  and the RPiPlay supervisor; the TV also wakes to a Wake-on-LAN packet
  (`wake-tv.sh`), and `tv-run.sh`/`install-ipk.sh` do that automatically
- Rotation: the TV player can't follow a picture size change, so the app is
  relaunched (its `webOSRelaunch` handler replaces the `<video>`, always as
  1920x1080) and the cached GOP is replayed. See "Rotation notes" below.
- TV volume: the iPhone's volume drives the TV's master volume
  (`com.webos.audio/setVolume`, `setMuted`) along a curve covering 0-100
  (`tv_volume_curve` in `audio_renderer_webos.c`). It is applied in the
  SET_PARAMETER handler, since a mirroring session has no audio stream
  until something plays, and iOS's GET_PARAMETER at connect gets the TV's
  place on the curve (`get_volume`).
  - The slider doesn't follow the TV remote (that would need DACP), so the
    two can drift apart; pushing the slider to either end lines them up.

## Performance (measured 2026-10-28)

- CPU: RPiPlay ~20% of one core (the TV has four), the TV's media pipeline
  ~29%. Inside RPiPlay no thread is above 4%. Not a concern.
- Delay from the phone's screen to the TV's composited picture, measured
  with the latency test below: **~50 ms with audio** (41-59 over six
  captures), **~24 ms video only** (16-30). Audio costs ~27 ms: mpegtsmux
  lets a video frame out only once an audio frame (one every 23 ms) is
  queued too, and the TV's A/V sync then holds video for the audio path's
  latency.
- The TV's demuxer holds each frame until the next one starts, one more
  frame period: mpegtsmux writes video PES packets with length 0, while
  tsdemux (1.2.4, `gst_ts_demux_handle_packet`) pushes a PES as soon as its
  stated length is complete. Mirrored frames are 3-16 KB, far below the
  64 KB a PES length can state. Our own TS muxer would remove this and the
  audio wait, and is also what the lone IDR after a rotation needs.
- What the TV's picture processing adds after the capture point can't be
  measured this way; Game picture mode / TruMotion off would reduce it.
- `TV_SETTLE_MS` (1000) and restart time could still be tuned down.

### Latency test

`RPIPLAY_LATENCY_TEST=1 ./webos-build/tv-run.sh` makes RPiPlay serve
`app/clock.html` at `http://<tv>:7737/clock` and the player app overlay the
same clock (RPiPlay's, read from `/time`). Mirror that page from the phone,
then capture the TV's display: `luna://com.webos.service.tv.capture/
executeOneShot` with `{"method":"SCREEN","format":"JPEG","width":1920,
"height":1080,"path":...}` (~0.2 s each). Each capture shows both clocks;
the difference is the delay. `RPIPLAY_NO_AUDIO=1` streams video only.

Full write-up of all measurement methods (including the SMP direct-feed
variant and its error analysis): `webos-build/LATENCY-MEASUREMENTS.md`.

## Open issues

0. **Black screen until a restart: cause found (2026-12-12)**
   webOS 2.2's bus (ls-hubd) loses the permission that lets LG's media
   pipeline talk to umediaserver whenever it reloads its permission files:
   `ls-control scan-services` reproduces it every time, and installing or
   updating any app with a service (ours, the Homebrew Channel's) does the
   same reload. Every pipeline after that logs `LSHUB_NO_INB_PERMS` /
   `LSHUB_NO_OUT_PERMS` (com.webos.pipeline.* to com.webos.pipelinectrl.*),
   never opens UDP 5000, and the screen stays black. Not cleared by
   `ls-control scan-services` / `scan-volatile-dirs`, restarting
   umediaserver, or killing QtWebProcess; a restart clears it. Not caused
   by screen off/on or by connections dropped while the player starts
   (both tested on a clean boot).
   Handling (1.4.0): when the pipeline never binds within 10 s RPiPlay shows
   "The TV's video player didn't start" with "Press OK to restart the TV
   now" (rooted; honoured only while the message shows), and install-ipk.sh
   reminds you to restart. The case below is probably a heavier form.

0b. **Media-pipeline wedging (observed 2026-10-31 evening)**
   Symptom: after a session of app restarts/decoder experiments, AirPlay
   still connects (session, app launch, `loadedmetadata`/`umsmediainfo`
   all normal) but the player page shows the splash forever: the TV-side
   miracast pipeline creates the media object but never binds its UDP
   receive port (`/proc/net/udp` has no `:1388` listener; the plugin's
   strings show a `udpSocket is NULL!` failure path), so rpiplay's
   `TV pipeline not ready after 10s` fires and the stream never starts.
   **Recovery: power-off at the mains/ rear switch for a minute** - warm
   reboots do not clear it.
   Full elimination tree (next-day forensics, all reversible/moved-aside):
   - `gst-launch` as root OUTSIDE any jail (`filesrc ! qtdemux !
     h264parse ! omxh264dec ! mvsink`) DECODES AND DISPLAYS FINE on the
     wedged unit - VDEC, OMX, scaler and video plane are healthy.
   - Yet the browser and every WAM `<video>` (both outside dev-mode)
     stall at 0:00/no-metadata on factory MP4s: the wedge sits in the
     SHARED MSIL session service (`msmailbox`/`miomap` host behind
     tvservice/`/mnt/lg/lgapp/RELEASE`), not in the decoder.
   - Ruled out one by one, by moving aside + reboot: WAM localstorage/
     cookies, browser profile (`/mnt/lg/cache/webbrowser/chrome`),
     `db8/mediadb` (LevelDB under /media/cryptofs/data), `secretagent`
     (nduid regenerated), `com.palm.audio/prefsDB.sl` - the ONLY
     persistent file modified inside the wedge window - systemprefs.db,
     per-app gst registries, jail /dev node numbers (all consistent).
   - Netflix.bin hidden-preload (holds msmailbox at boot+57 s): killed,
     not the holder. QtWebProcess (Chromium media renderer): killed,
     respawned, still stalled.
   - Conclusion: the bad flag lives in a region only LG tooling writes
     (factory NVM or the read-only firmware partitions) - consistent
     with "factory reset fixes LG media-pipeline wedges" folklore.
     If a reset does NOT fix it, next rung is USB firmware reinstall.
   LESSON (the actual mistake): the direct-decoder (SMP/MSIL) samples
   bypass the TV's shared media host and poke the same kernel mailbox
   the DTV pipeline owns; that is NOT state-isolated by the sandbox -
   it can persistently jam session provisioning for the TV's own
   stack. Run those experiments on a disposable panel, never on the
   production TV, or with the service-menu/firmware recovery ready.

1. **Running on other LG TVs** (research 2026-10-28)
   - Audience: TVs without built-in AirPlay 2, i.e. 2014-2018 sets (webOS
     1.x-4.0; AirPlay 2 came with webOS 4.5 and was back-ported to some
     webOS 4.0 models). Root today: webOS 3.5-4.x via DejaVuln/faultmanager
     (throwaway96); webOS 1.x-3.4 have had no software root since early 2024
     (hardware NVM mod only); RootMyTV never covered <3.4. So requiring root
     excludes most of the audience: developer mode (no root) is essential.
   - Dev mode runs native binaries: `/usr/bin/jailer -t native_devmode -i
     <id> -p <appdir> <binary>` (webosbrew.org/pages/native-development);
     moonlight-tv is a native app installable without root on webOS 1.x-5.x+.
     Dev mode sessions last 1000 h and need renewing from the Dev Mode app.
   - The `miracast://` web-app path is LG-internal and unverified on any
     other version (LG documents only HTTP/HLS transports). The portable
     low-latency path used by moonlight-tv and Kodi feeds the H.264
     elementary stream straight into LG's player library
     (`libplayerAPIs`, StarfishMediaAPIs `Load`/`Feed`, BUFFERSTREAM with
     `contentsType WEBRTC/LIVE`, `lowDelayMode`): two ABI variants, "acb"
     for webOS 2-4.x and "webos5" for 5+ (github.com/webosbrew/samples,
     media/smp), plus LGNC (`liblgncopenapi`) on webOS 1-4. That needs no
     MPEG-TS/RTP/UDP, no web app, no luna-send and none of the TV's
     GStreamer (1.2.4 here, 1.14 on webOS 5, 1.24 on webOS 25).
   - Toolchain: the community builds with buildroot-nc4 /
     `webosbrew/native-toolchain` (`arm-webos-linux-gnueabi`, Cortex-A9
     softfp, a patched glibc 2.12 plus polyfills, kernel headers 3.10) and
     one armv7 binary covers webOS 1.x to 26; userland is 32-bit ARM on
     every LG TV, including 64-bit SoCs. It replaces our Docker toolchain
     linked against glibc 2.19 pulled from this TV.
   - Volume without root: apps may only call `com.webos.audio`
     setMuted/volumeUp/volumeDown; `setVolume`/`getVolume` as used here may
     be refused. The LAN WebSocket API (`ws://<tv>:3000`, one pairing
     prompt, `ssap://audio/setVolume`, `getVolume`) works on every version.
   - Rooted TVs: Homebrew Channel runs `/var/lib/webosbrew/init.d` scripts
     as root at boot (reliable from webOS 4.5; older needs HBChannel's
     Aug 2026 autostart fix or `webosbrew-autostart`); hyperion.ng-webos-
     loader is the model for a root daemon packaged as an HBChannel app.
   - ~~switch to the webosbrew toolchain~~ done 2026-10-30 (awaiting TV
     test): build.sh/Dockerfile now use the pinned buildroot-nc4
     `2026.08-webos` SDK (glibc 2.12, host-arch-aware). Verified ELF:
     soft-float (unchanged ABI - the SDK forces it regardless of flags),
     max symbol requirement GLIBC_2.4/2.7 (was 2.19-specific), no
     libstdc++/libgcc_s needed. tv-sysroot + crt1.S + manual ld all
     deleted; the ci-sysroot branch keeps the old blobs for reference.
     Ship as v1.2.0 once the TV run passes.
   - Proposed order: (1) prove the direct-feed player on this TV from dev
     mode with webosbrew's smp sample; (2) if it works, make RPiPlay a
     native app with that output, keep the Miracast path as the rooted
     fallback; (3) switch to the webosbrew toolchain; (4) volume via the
     WebSocket API.
   - Prior art found 2026-10-30: **danlflh/uxplay-webos** (GPL-3.0, v0.1.0
     Sep 2026) is a UxPlay-based (AirPlay 2, PIN) receiver for rooted webOS
     TVs: native app, SMP/ACB direct feed, SDL2, FFmpeg audio, webosbrew
     toolchain — validated only on one webOS 3.9 panel, 720p/30, no boot
     autostart. We differ on: webOS 2.2, 1080p, measured ~50 ms latency,
     boot autostart, iPhone volume; it has AirPlay 2. Their docs: "Starfish's
     buffering contributes latency on this older platform; stability is
     prioritized over gaming latency" — latency unquantified.
   - Assessment: the latency is most likely their AirPlay 2 transport
     (LL-HLS-style segmenting) plus conservative queueing, not SMP itself —
     moonlight-tv streams games through the same `libplayerAPIs`
     BUFFERSTREAM/`lowDelayMode` path on the same class of panels, and Kodi
     uses it for live TV. So SMP is not a dead end, but two cautions:
     nobody has run it on webOS 2.2/LM15U, and their result is what the
     low-latency knobs look like when they are not (or cannot be) set right
     on the older "acb" ABI.
   - Gate: **only switch video paths if the direct feed beats the current
     Miracast path measurably (target < ~50 ms with audio, < ~24 ms video
     only, clock-overlay method)** — the Miracast path is working, at 1080p,
     and fully measured; parity is not a reason to rewrite. Reference:
     their repo for ACB-on-2-4.x usage (GPL: study, do not copy into MIT),
     webosbrew/samples media/smp, mariotaku/ss4s.
    - Architecture decision (2026-10-31): **keep every render path in the
      tree, switchable at runtime** — research value for others, and
      different generations may prefer different paths. Shape: a small
      video-out backend interface (miracast-udp | smp-direct | future
      lgnc), selected by `--video-out` / `RPIPLAY_VIDEO_OUT`; the SMP
      backend dlopen()s `libplayerAPIs`/`libAcbAPI`/SDL2 so one binary
      still runs everywhere (missing libs => the backend refuses to init,
      never crashes the default path). Releases default to the proven
      path (currently `miracast-udp`); the flag is documented, not
      advertised. The SMP work therefore lands as an additive backend,
      not a rewrite - and item 3 (AirPlay 2) stays orthogonal: any
      transport feeds any backend. Same rule applies one level up: once
      AirPlay 2 exists it joins as a **switchable protocol** (`airplay1`
      default | `airplay2`, flag + auto-negotiate where the client offers
      both) beside the classic HCP mirroring - never a replacement.
      Two orthogonal axes, each with a safe default:
      `--protocol airplay1|airplay2` x `--video-out miracast-udp|smp-direct`.
   - SMP PoC on this TV (2026-10-31, webosbrew samples `media/smp/acb`,
     patched, built for 2.2 - sandbox `output/smp-poc/`, gitignored):
     **the pipeline works end to end behind the screen.** Under
     `/usr/bin/jailer -t native_devmode` the sample registers with
     registerNativeApp, loads MSOS with `lowDelayMode:true` and zero
     buffer ceilings, decodes 30 fps H.264 + AAC from a raw feed, and
     logs "first picture on screen" every run; clean exit each time (no
     ACB poisoning seen). So the "acb" ABI is reachable on LM15U/webOS
     2.2 - nobody had proven that before.
   - **The wall is display registration, not decode.** SMP video lands
     on the hardware video plane *under* the UI; only an app-manager
     launched, `transparent` foreground app gets the hole. WebAppMgr on
     2.2 refuses every user-installed native app: dev dir, manual
     cryptofs extract, bind-mounting the sample over dead preinstall
     slots (`012345`, `blockbuster`; mount verified at boot via
     `startup.sh`, guarded block still in there), `/sbin/restart
     WebAppMgr` rescan - all "not found OR Unsupported Application
     Type". Last resort routes are dead ends: no `sam` CLI interface,
     no `com.lge.sam` luna category, no lshal, no PDL runtime. The
     jailer-launched app runs but its window is unregistered: with LG's
     `webos` SDL videodriver it is an opaque black window covering
     everything (incl. a live mirror); `SDL_VIDEODRIVER=wayland` may
     give ARGB, but even a transparent stray window would sit above an
     opaque web app - the plane stays hidden without app-manager
     hosting. Latency therefore unmeasured: **the gate stays open**
     (decode-side behaviour suggests it should beat ~50 ms with audio -
     no TS mux, no audio wait, no browser - but parity is possible and
     parity is not a switch).
   - Capture caveat for SMP: `executeOneShot` is blind to native
     windows - pure black JPEG even when the window visibly covers the
     mirrored picture (SCREEN and TV methods identical). An SMP leg on
     2.2 must be photographed (webcam, two in-frame clocks) or measured
     on a TV whose app manager hosts native apps: **next cheap try is
     any webOS 3.5+ panel**, where Homebrew runs native apps properly
     and the same sample should just display.

1b. ~~**No-root mode**~~ done 2026-12-11 in 1.3.0 (UF850V, webOS 2.2.3):
   the package's JS service (`webos-build/service/`) runs RPiPlay as the
   dev-mode user, and `webos_bus.c` sends its bus calls over fd 3 to the
   service instead of luna-send. Tested end to end without root: mirroring
   with audio and rotation, volume and mute from the phone, player closes on
   disconnect. `closeByAppId` is private-bus only ("Unknown method" from the
   service), so the player is relaunched with `"close": true` and closes
   itself. Rooted path unchanged apart from the binary's new place
   (`services/com.rpiplay.airplay.service/rpiplay`). Probe notes below.

   Probe results (2026-12-11):
   Goal: one package that runs both ways - rooted (today's path, boot
   autostart) and plain dev mode (no root, no boot hook). Probe app on the
   `experiments` branch (`webos-build/probes/noroot-probe`). Findings:
   - The ssh "prisoner" shell (:9922) has NO bus access at all (every
     `/var/run/ls2` socket is root 0600; `luna-send-pub` silently does
     nothing). Real dev-mode apps do, through WebAppMgr / the JS service
     launcher, so test from an installed app, not from ssh.
   - From the web page AND from a node JS service in the package:
     `com.webos.audio` getVolume / setVolume / setMuted all work, so the
     iPhone volume slider can work without root.
   - TV network name is denied without root
     (`settingsservice/getSystemSettings` deviceName: "Access denied";
     systemservice getPreferences returns nothing). Fallback: a name the
     user sets in the app, default "LG TV" (or the model name).
   - JS service (node 0.10, `webos-service`) runs as uid prisoner, no
     capabilities, `child_process` works. It sees only its own package, so
     the rpiplay binary must ship inside the service directory.
   - **The bundled rpiplay started from the service is discoverable**:
     "Probe TV" appeared in AirPlay browsing from the Mac; GStreamer init
     and the mux pipeline came up inside the sandbox.
   - The service can `applicationManager/launch` the player app, so the
     player can still pop up when a phone connects.
   - Not yet proven: a full mirroring session in sandbox mode (the player
     page receiving the stream from a non-root rpiplay). Expected to work
     (UDP over 127.0.0.1, the page is the same), but test it.
   - appinfo.json needs `"icon"`: without it the app installs but webOS 2.2
     never registers it.
   Proposed shape: rpiplay gets a "helper" mode in which, instead of
   popen("luna-send ..."), it writes one-line requests (launch, close,
   volume, mute) to stdout; the JS service parses them and makes the bus
   calls. The service starts/stops rpiplay while the app (or service) is
   alive; no boot autostart in this mode (dev mode can't). Rooted installs
   keep today's path unchanged; `rpiplay-start.sh` keeps calling luna-send
   directly. Same binary, chosen by flag.

2. **Packaging for others**
   - ~~Prebuilt ipk + binary~~ done (v1.1.0): the ipk bundles app + binary
     (`bin/rpiplay`) + `rpiplay-start.sh`; `install-ipk.sh` installs, chmods,
     sets the boot hook and starts in one command (`package-app.sh install`
     builds and does the same).
   - ~~GitHub release carrying the prebuilt ipk~~ done 2026-10-30: CI
     (`.github/workflows/build-release.yml`) builds on tag `v<version>` and
     attaches the ipk; lastowl/RPiPlay releases page is live, INSTALL.md
     links it. Build inputs: TV sysroot on orphan branch `ci-sysroot`.
   - ~~Clean repo layout, build instructions~~ done 2026-12-11: root
     README.md is now the webOS port's front page (upstream's kept as
     README.upstream.md); build and install steps live in INSTALL.md.
   - ~~Remove leftovers~~ done 2026-12-11: `gst_preload.c` deleted;
     `HANDOVER-lite.md` was already gone.

3. **AirPlay 2 support** (added 2026-10-31 — the long-term item)
   - We speak AirPlay 1 (Classic): fine today — iOS still mirrors over it
     and every iPhone still has it — but Apple has been routing new
     features (HEVC mirroring, spatial audio, lower-latency sessions)
     through AirPlay 2 only, so the protocol ages out eventually.
   - AirPlay 2 mirroring means: ed25519 pairing/handshake, an encrypted
     HTTP LIVE mux stream, H.264/HEVC samples already H.264-friendly for
     our pipeline. No MIT-licensed receiver library implements the AP2
     mirroring subset yet; uxplay does (GPL-3) and danlflh/uxplay-webos
     already proves it runs on webOS (webOS 3.9, 720p/30).
   - Options: (a) a companion uxplay-based receiver packaged beside the
     app (GPL stays in its own binary — same "study, don't copy" firewall
     as the SMP research); (b) implement the AP2 receive layer natively
     (large: pairing, stream, timing, and no spec); (c) track upstream
     RPiPlay for an AP2 branch. Preferred: (a) first, (c) opportunistic.
   - Synergy: whichever transport wins in item 1 (SMP direct feed), AP2
     becomes purely a receive-side project — decoding and display stay
     the same.

4. **AirPlay visible while the TV is "off"/asleep** (deferred 2026-10-31)
   Today a session needs the TV powered: the panel wakes itself via the
   input-change or the app shows on wake, but mirroring to a sleeping TV
   does nothing. Tiers, cheapest first:
   1. Keep-awake daemon: while mirroring (and optionally always in the
      boot chain), hold a screensaver request (`com.webos.services.
      screensaver/registerScreenSaverRequest`) and neutralise the
      15-minute auto-off (`com.webos.settingsservice` `autoPowerOff15Min`
      off, restore after). `powerwatch.sh` in persist is the prototype —
      note it does not survive reboots yet and is not in the startup
      chain.
   2. Wake-on-demand: iOS Shortcut on "when I start mirroring" -> SSH/
      WoL to wake the TV (wake-tv.sh already proves WoL) then let
      startup.sh's supervisor start the session. Costs ~15-30 s of boot.
   1c. ~~Homebrew Channel boot~~ done 2026-12-12 in 1.3.2: RPiPlay links
      `init.d/60-rpiplay`; with the Channel installed, startup.sh leaves
      init.d to it and runs it itself only if the Channel's marker is
      missing after 90 s. Tested on the UF850V with three restarts: Channel
      runs it (9 s), Channel's boot task cancelled (fallback ran at 90 s),
      task re-registered (Channel again).
   2b. "Screen off" standby (root): tvpowerd has `turnOffScreen` /
      `turnOnScreen` and a "Screen Off" state (found 2026-12-11). Keep the
      TV running with the panel off, RPiPlay turns the screen on when a
      phone connects and off again after the session or an idle timeout.
      powerwatch already stops the 15-minute switch-off. Measure the draw
      with a plug meter first. Later maybe: `registerPowerOffRequest` to
      turn the remote's power button into screen-off.
   3. True standby streaming (proxy): never really off; needs the panel
      or standby power to carry video — likely not possible on LM15U,
      park until tier 2 feels bad.

## Beta-readiness gate (before ANY other person's TV runs this)

Agreed 2026-10-31 after the wedge incident: no community/Reddit
testing until all four rungs are done.

1. ~~**SAFETY.md**~~ done 2026-12-11 (`webos-build/SAFETY.md`). Uninstall
   tested on the UF850V without the reboot step, then reinstalled from the
   v1.2.0 release. The test found an uninstall racing startup.sh's +150 s
   re-patch could leave LG's session check reading a missing token (=> wipe
   at next boot); fixed in startup.sh, install-ipk.sh, tv-run.sh. Reboot
   step not yet run (needs the towelroot fallback) - exhaustive list of everything the app and
   `install-ipk.sh` write/patch on a TV (files, ports, luna calls,
   boot-chain hooks) with a one-command un-do for each. Written so a
   non-rooted stranger can audit it.
2. **Self-torture on our panel** - >=100 connect/disconnect cycles,
   rotation storms, app kills mid-session, 24 h soak, daemon restarts
   under load; `snapshot.sh` diff before/after must show nothing
   unexpected. If the app tier can wedge a TV, it happens here first.
3. **Dev-mode-only package** - install from the tester's own dev-mode
   session, manual start, no root, no boot-chain patch, uninstall
   leaves nothing. Root/boot-chain install becomes explicit opt-in.
4. **Staged rollout** - first cohort gets SAFETY.md + known-good ipk;
   collect model/webOS matrix (which doubles as item 1's device
   survey).

## Never wedge the TV again (rules from the 2026-10-31 incident)

Blast-radius tiers for any change on a real TV:

- **App tier (safe):** ipk installs/updates, player page, rpiplay
  binary, latency tests, logs, screenshots, WoL/reboot. Worst case:
  restart the app. All future roadmap work (AirPlay 2, measurements,
  packaging) lives here.
- **OS plumbing (medium, worst case reboot):** boot chain, keep-awake,
  sshd, dev-mode patch, settings via official luna APIs, restarting
  LG daemons (survived repeatedly).
- **Danger zone (worst case: LG-locked state needing factory reset or
  firmware reinstall):** direct MSIL/VDEC work (SMP samples), system
  bind-mounts, launchpoint/registry/sam/pdl surgery, service-menu
  writes. NOT on a production TV: needs a spare panel or explicit
  user sign-off plus a recovery plan (firmware version recorded, USB
  recovery ready). `webos-build/snapshot.sh` before and after, diff.

## Rotation notes

- Before the fix, rotating could leave a black screen until a later
  rotation or a reconnect (iOS rarely sends a new IDR, so waiting didn't help).
- The app reports `<video>`/umediaserver events to RPiPlay (port 7737,
  logged as `[webos-app]`). A replay that worked gets umediaserver
  "playing" ~0.3 s later; a black one never does.
- From `libpf-miracastplugin.so`: the plugin drains its UDP socket only
  when a pipeline resumes from pause, not on a new pipeline's first play.
  Sending only SPS/PPS + IDR and holding the rest until "playing" never
  showed anything (the demuxer holds a frame until the next one starts).
- Cause (from LG's logs): a new pipeline adds its tsdemux pads and starts
  the hardware decoder (`MApi_VDEC_EX_V2_Init` in the kernel log) only when
  the first data arrives, and a replay burst sent then shows nothing. Every
  landscape restart and some portrait ones failed this way; a second replay
  worked every time. The TV socket's drop count stayed 0 (160 KB default
  buffer, not the cause).
- Fix: first replay 300 ms after the new pipeline's socket appears (and the
  old one has closed), a second one 1 s later if no "playing" arrives, then
  a pipeline restart after another 2 s. RTP is sent by RPiPlay itself,
  paced to 6 MB/s (`send_rtp`). `/tmp/rpiplay.log` shows "picture N ms
  after replay" and "no picture".
- Ruled out earlier: replay not starting on an IDR, settle time
  granularity, closing the app instead of relaunching, per-frame paced
  replay (4 ms/frame, seemed worse).
- LG's logs: the plugin logs as context `miracast-player` (umediaserver as
  `ums.*`), filtered out by PmLogDaemon's whitelist. To read them, stop
  PmLogDaemon and run busybox syslogd to a file for the test, then
  `start PmLogDaemon` (a reboot also restores it).
