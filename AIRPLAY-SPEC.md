# AirPlay 1 and AirPlay 2 receiver specification

**Engineering reference · 16 December 2026 · RPiPlay fork · LAN receiver**

This document describes the wire behavior observed in our sender trials, the receiver contracts implemented in this tree and the checks needed to reproduce them. Apple’s complete private specification is outside the evidence available here. This reference covers the clear-media and paired sessions we can test. It makes no certification claim. Private research, keys, raw captures and protected-content internals are excluded.

See the [README](README.md) for what works on the TV that was tested, and its limits.

**Evidence convention.** *Live* means an Apple sender exercised the path. *Fixture* means controlled media, a synthetic controller or a local protocol test. *Implemented* means the code handles it, with no implication that a particular sender will choose it. *Open* marks an unanswered question. Numeric limits below belong to this implementation unless explicitly described as a wire field.

**Reading guide** — Start with the comparison and path selector in section 1. Sections 2–4 cover connection setup. Sections 5–7 cover audio, screens, video and photos. Section 8 gives acceptance checks.

| Term | Meaning in this guide |
|---|---|
| RAOP | Remote Audio Output Protocol, the audio service advertised alongside AirPlay |
| RTSP / RTP | Real Time Streaming Protocol for session control and Real-time Transport Protocol for media packets |
| HAP / TLV8 | HomeKit Accessory Protocol and its type-length-value encoding with one-byte type and length fields |
| NTP / PTP | Network Time Protocol and Precision Time Protocol, used to relate clocks across devices |
| AVC / HEVC | H.264 and H.265 video coding |
| ALAC / AAC / PCM | Apple Lossless Audio Codec, Advanced Audio Coding and pulse-code modulation |
| HLS / fMP4 | HTTP Live Streaming and fragmented MP4, one possible packaging for media segments |
| FCUP | The sender-assisted URL retrieval path identified by this label in our traces and code |

## 1. The difference at a glance

Both generations can deliver screen images, audio and remote playback. The biggest practical change in our AirPlay 2 sessions is the combination of authenticated control, separate stream roles, buffered audio and a shared clock. The same phone can choose a different delivery path when the user changes apps or adds a second speaker.

| Dimension | AirPlay 1 path in this fork | AirPlay 2 path in this fork |
|---|---|---|
| Discovery | Bonjour AirPlay and RAOP services, legacy capability profile | Same service families with additional feature, pairing, timing and format information |
| Control | RTSP session plus a separate HTTP video API where supported | RTSP can continue over authenticated records. A separate event connection can carry requests and replies |
| Pairing | Legacy setup, PIN or verification paths. Native Mac HTTP video verification tested with open access | HAP-style TLV8 setup and verification. Open sessions can pair transiently. Remembered controllers can reconnect with a signed exchange |
| Audio | Real-time delivery, including mirror sound. Standalone legacy Mac music remains open | Real-time type 96 and buffered type 103. Sender may change the transport when grouping |
| Timing | NTP-style synchronization in the tested legacy path | NTP remains possible. Buffered group sessions can use PTP and explicit media-time anchors |
| Screen video | Type 110 with AVC and AES-CTR in our legacy sessions | Type 110 with authenticated frame protection. AVC or HEVC depends on the offer and sender |
| App video | HTTP URL handoff with play, rate, position and stop operations | Direct URL delivery can still occur. Queue commands, event replies and sender-assisted resource requests also occur |
| Multiroom | No synchronized AP2 group support on this profile | Peer lists, anchor updates, membership changes and volume control. Acoustic precision remains open |
| Home app | Separate accessory service | Separate accessory service. Sharing pairing technology does not merge the two trust stores |
| Quality | Depends on source, transport and output | Same dependencies. Neither the generation nor the AirPlay icon establishes 4K, HDR, lossless audio or a frame rate |

**Hybrid** is this fork’s compatibility setting. It advertises a modern receiver and retains compatible legacy handling. There is no third Hybrid wire protocol. Record the negotiated path for each connection. A successful Hybrid test cannot establish forced AP1 support.

### Choose the right path before debugging

| Observation | Where the bytes come from | Decisive evidence |
|---|---|---|
| A live copy of the phone display | Sender encodes screen frames | Type 110, codec configuration and changing decoded frames |
| A movie continues while the phone shows controls | Receiver fetches a URL or obtains referenced resources through a relay | Play item, media GETs or matched resource replies, decoded progress |
| Standalone music with artwork | Encrypted audio packets plus separate metadata | Type 96 or 103, selected codec, samples written and timeline state |
| Audio file handed over as a URL | Receiver fetches and decodes the file | HTTP ranges, file format and PCM samples. This is a different test from music streaming |
| A still photo | JPEG upload, cached asset or screen stream | `PUT /photo` versus a type 110 session |
| Selecting a TV input in Home | HomeKit controller sends a characteristic write | Authenticated accessory command and the TV’s actual foreground application |

## 2. Discovery and negotiation

### 2.1 Service records

Publish `_airplay._tcp` and `_raop._tcp` through multicast DNS and DNS-SD. Resolve the service instance to its host, port, address and TXT record. The RAOP instance convention includes a device identifier and display name. Preserve identity across restarts. The lab receiver commonly accepts control on TCP 7000. Clients should use the discovered port. Media, timing and event ports are negotiated separately.

| Information | Fields used here | Interpretation |
|---|---|---|
| Identity | `deviceid`, `model`, `pk`, `pi`, service name | Stable identity, advertised compatibility model and public pairing data. A model string can affect sender classification |
| Capabilities | `features`, RAOP `ft`, `flags`, `sf` | Capability and status bits. When two hexadecimal words are present, combine low word first and high word shifted left by 32 |
| Software profile | `srcvers`, `vs`, `protovers`, `manufacturer` | Compatibility inputs. A version string alone cannot identify the selected session |
| Audio | `cn`, `et`, `tp`, `sr`, `ss`, `ch` | Codec, encryption and transport offers, nominal sample rate, sample size and channels. Confirm the actual selection in SETUP |
| Runtime | `GET /info`, `GET /server-info` | Structured capabilities and display information. Compare with TXT and the actual renderer |

The fork’s AP1 baseline uses model `AppleTV2,1`, version `220.68` and TXT feature word `0x5A7FFEE6`. With open access and a video control callback it uses `0x5A7FFEF7`, adding URL video and HLS bits 0 and 4. The AP1 `/info` mask is generated separately. Do not require byte-for-byte equality with TXT across profiles.

The default modern mirror profile starts from `0x0383C846007FCAD0`. A separate TV-style experiment starts from `0x038BCB46007F8AD0`. The music build can advertise source version `377.25.06`. Bits 40 and 41 are enabled together for buffered audio and PTP with the necessary callbacks. Bit 52 is used for the extended peer-list trial. Bit 42 is selected for HEVC mirroring in `/info` and deliberately omitted from the dynamic TXT mask. These are **fork-specific offer rules**. Broad masks contain historical compatibility bits and are not a conformance checklist.

Inspect [capability selection](lib/raop.c), [legacy defaults](lib/dnssdint.h), [service publication](webos-build/dnssd_mdns.c) and [information responses](lib/raop_handlers.h). Use `audioFormats`, `displays`, advertised dimensions, `maxFPS`, `statusFlags` and playback capabilities to explain a sender’s choices. Check what was actually requested before changing the offer.

### 2.2 Session sequence

```text
Sender                        Receiver                      Output
  |-- resolve service ---------->|                             |
  |-- OPTIONS or GET /info ----->|                             |
  |<-- capabilities -------------|                             |
  |<-> setup / verification ---->|  as required by profile     |
  |<-> session SETUP ----------->|  timing and event endpoints |
  |<-> stream SETUP ------------>|  roles, IDs and ports       |
  |-- RECORD or play command --->|---------------------------->|
  |== media or resource replies =>|<-- status and timestamps ---|
  |<-> feedback / seek / rate -->|                             |
  |-- stop or TEARDOWN --------->|-- release owned streams --->|
```

This is a composite sequence. A direct HTTP player may skip stream SETUP. A stored controller may skip setup and proceed to verification. Event connections can be established alongside the main session. One session may configure several streams in successive requests. A stream SETUP without a timing port must retain the existing timing association.

## 3. Message framing and control surface

[The listener](lib/httpd.c) accepts TCP byte streams. [The parser](lib/http_request.c) buffers partial method tokens, including extended RTSP methods. Reassemble messages using the start line, headers, blank line and declared body size. A TCP read can end inside a method or contain multiple messages. An encrypted record boundary is independent of the message boundary.

[Dispatch](lib/raop.c) uses `CSeq` to recognize RTSP and echoes the sequence in replies. The HTTP video API normally omits it. Preserve `X-Apple-Session-ID` when present. Binary property lists are used for structured capabilities, setup and queue commands. Pairing uses TLV8, parameters may be text or binary metadata, and photos carry image bytes. Validate the method, path, type and body together.

| Operation | Request or body | Receiver responsibility |
|---|---|---|
| `OPTIONS`, `GET /info`, `GET /server-info` | Capability queries | Return the appropriate method or capability document |
| `POST /pair-setup-pin`, `/pair-setup`, `/pair-verify` | Legacy or TLV8 exchange | Select the pairing family and enforce connection state |
| `POST /pair-add`, `/pair-list`, `/pair-remove` | Controller management | Apply authorization and storage policy. Full Home membership semantics remain open |
| `POST /fp-setup` | Legacy media session negotiation | The receiver implements version 3. Versions 1 and 2 remain unsupported. |
| `SETUP` | Session dictionary or `streams` array | Allocate resources and report ports for accepted roles only |
| `RECORD`, `POST /feedback` | Start or maintain session | Transition the matching stream and keep the session responsive |
| `GET_PARAMETER`, `SET_PARAMETER` | Volume, progress, DMAP or artwork | Route to the current owner with the correct content type |
| `FLUSH` | Real-time sequence boundary | Drop obsolete audio and reset relevant decoder state |
| `FLUSHBUFFERED`, `SETRATEANCHORTIME` | Buffered timeline dictionaries | Apply flush bounds and rate or anchor changes in order |
| `SETPEERS`, `SETPEERSX` | Peer list or grouped endpoint addresses | Update clock and group state even if received before media setup |
| `POST /command`, `POST /action` | Playback or event dictionaries | Dispatch recognized commands and correlate responses. Coverage is partial |
| `TEARDOWN` | Stream list or session end | Release the named owner. Ignore obsolete cleanup for a replacement stream |

A successful status line can acknowledge receipt without proving that an operation was supported. Check the response body, negotiated ports, subsequent data and output. Protected video commands can return 470 when the connection has not been authorized. A pairing error can instead appear inside a TLV response.

## 4. Identity, access and cryptographic boundaries

Keep four concepts separate. Receiver identity persists across restarts. Controller trust determines who can reconnect. Session keys protect a connection. Content authorization belongs to the protected-media system.

| Access policy | Intended behavior | What was exercised |
|---|---|---|
| Open | No user challenge. A modern sender can still establish encrypted transient control | Live transient Mac and iPhone sessions |
| PIN once | Show a code on first pairing, persist the verified controller public key, allow signed reconnect | Full setup and independent process restart tests with disposable records |
| PIN every time | Require the displayed code and scope the accepted key to the session | Fixture setup, signed verification and discarded session state |
| Password | Use the configured secret, accept the verified key only for the session | Fixture setup, wrong-secret rejection and signed verification. Live prompt behavior remains open |

### Legacy path

Legacy pairing and verification use the [pairing implementation](lib/pairing.c) and access checks in [the handlers](lib/raop_handlers.h). The native Mac AP1 video sender can use a separate HTTP verification connection. This fork supports that two-message signed exchange only for open AP1 video. It does not authorize a protected session. Legacy mirror transport uses AES-CTR. Do not apply those stream assumptions to a paired AP2 session.

### HAP-style setup and verification

TLV8 encodes a one-byte type, a one-byte value length and the value. Long values can span successive fragments. Reassemble them before checking field sizes. Pair Setup and Pair Verify use distinct state machines. The ordinary full setup uses an SRP-6a exchange with a 3072-bit group and SHA-512, followed by authenticated identity exchange.

| Step | Sender to receiver | Receiver to sender |
|---|---|---|
| Setup M1 / M2 | Method, state and optional flags | Salt and server public value or a protocol error |
| Setup M3 / M4 | Client public value and proof | Server proof. Preserve the full 64-byte proof width |
| Setup M5 / M6 | Encrypted controller identity, long-term public key and signature | Encrypted signed accessory identity. Persist or retain the controller according to policy |
| Verify M1 / M2 | Fresh ephemeral public key | Receiver ephemeral key and authenticated accessory information |
| Verify M3 / M4 | Authenticated controller identifier and signature | Complete verification or reject unknown, removed or mismatched keys |

Transient pairing can finish at M4 in open mode. It creates session state without registering a controller. Reject a transient request on a code-protected route. The non-transient path uses X25519 for ephemeral agreement, Ed25519 for identity signatures, HKDF-SHA-512 for purpose-specific keys and ChaCha20-Poly1305 for authenticated envelopes. Keep control, event and media protection separate.

The encrypted control record in [httpd.c](lib/httpd.c) consists of a two-byte little-endian plaintext length, ciphertext of that length and a 16-byte authentication tag. The length is authenticated. This implementation chunks plaintext at 1,024 bytes and maintains separate directional counters. Only authenticated bytes reach the parser. The transition into encrypted control must preserve already received bytes.

See [pairing state](lib/hap_pairing.c), [TLV handling](lib/tlv8.c) and the [disposable controller test](tests/airplay/pairing_policy.c). HomeKit television control uses a separate `_hap._tcp` accessory, database and lifecycle. Adding the TV to a room, remembering an AirPlay sender and accepting a playback session are three different operations.

## 5. SETUP and media channels

A session-level dictionary can negotiate timing and an event connection. In subsequent `streams` dictionaries, `type` chooses a role. `streamConnectionID` associates media with a negotiated stream. A control `streamID`, the AirPlay session identifier, an RTP timestamp, a clock timeline ID and the transport connection are distinct. Keep their lifetimes separate.

| Type | Direction and carrier | Key request information | Result to check |
|---|---|---|---|
| 96 | Sender to receiver, real-time RTP over UDP | Codec, rate, samples per frame, control endpoint and applicable media keys | `dataPort` and `controlPort`, authenticated packets where negotiated, continuous decoded sound |
| 103 | Sender to receiver, buffered TCP | `audioFormat`, `spf`, optional `streamConnectionID`, `shk` | `dataPort` and `audioBufferSize`, valid records, timeline and output writes |
| 110 | Sender to receiver, mirror TCP | Stream identity and negotiated media protection | `dataPort`, codec configuration and frame packets |
| 130 | Remote control or video session | Client role and control flags | Recognized queue clients receive a new `streamID`. A different diagnostic path offers a data port. Neither path proves that media flowed |

A session can combine 110 and 96 for screen and sound. Type 103 is a separate delivery contract. Type 130 need not carry the actual video. In the observed queue flow the player fetched media while the command and event connections carried controls. See [SETUP handlers](lib/raop_handlers.h) and [buffered session allocation](lib/buffered_session.c).

### 5.1 Real-time audio

The receiver reads the RTP sequence number as a wrapping 16-bit value and the media timestamp as a wrapping 32-bit sample clock. The usual header is 12 bytes. Reorder within a bounded window, request missing packets where supported and use timing updates to relate the RTP clock to presentation time. The implementation uses control types `0x55` for resend requests, `0x56` for returned packets and `0x54` for synchronization after masking the marker bit.

The paired path authenticates the RTP timestamp and source identifier as associated data. The observed protected packet has an encrypted payload, authentication tag and eight-byte nonce suffix. Legacy payload handling follows the separately negotiated legacy context. Never treat a failed authentication as evidence of a codec error.

Codec fields can include `ct`, `sr`, `spf`, `audioFormat`, `ss` and `bitDepth`. Keep samples per frame distinct from the sample rate. AAC-ELD and ALAC were observed live on real-time routes. In forced AP1 mode macOS system output with Spotify Desktop sent type 96 ALAC and supplied DACP headers. The Music app's own AirPlay picker reached RECORD without a stream SETUP. Test those two sender paths separately from mirror sound.

Implementation references include [RTP and retransmission](lib/raop_rtp.c), [reordering and decryption](lib/raop_buffer.c) and [NTP](lib/raop_ntp.c).

### 5.2 Buffered audio

A capability mask describes alternatives. A stream request selects **one** format. This fork accepts a 32-byte stream key for 103 and validates an optional `spf` in the range 1–4096. The ALAC player needs a usable frame size. The default queue limits are 2 MiB and 2,048 frames. These are local resource choices.

| Selected `audioFormat` | Stereo encoding | Sample rate | PCM precision of ALAC source |
|---|---|---|---|
| `0x040000` | ALAC | 44.1 kHz | 16 bit |
| `0x080000` | ALAC | 44.1 kHz | 24 bit |
| `0x100000` | ALAC | 48 kHz | 16 bit |
| `0x200000` | ALAC | 48 kHz | 24 bit |
| `0x400000` | AAC-LC | 44.1 kHz | Lossy |
| `0x800000` | AAC-LC | 48 kHz | Lossy |

The full six-format offer is `0xFC0000`. The ALAC subset is `0x3C0000`. An offer alone cannot demonstrate the sender chose a format. In live Music trials, known ALAC sources arrived as `0x400000`. The controlled ALAC tests establish independent receiver capability.

**Type 103 record layout in this implementation**

| Offset from start | Size | Meaning |
|---|---|---|
| 0 | 2 | Big-endian total length L including prefix |
| 2 | 4 | Header word. The low 24 bits are the sequence number |
| 6 | 4 | Big-endian RTP timestamp |
| 10 | 4 | Source identifier |
| 14 | L − 38 | Encrypted compressed frame |
| L − 24 | 16 | Authentication tag |
| L − 8 | 8 | Nonce suffix |

The timestamp and source identifier form the eight bytes of associated data. Authenticate before enqueueing. A recognized 14-byte header-only boundary carries no samples. A zero-length encrypted frame still requires authentication. Neither is a flush. Maintain partial reads across TCP boundaries and apply backpressure when the queue is full. Treat a truncated final record separately from a clean end with playable data remaining.

See [record parser](lib/buffered_audio.c), [session limits](lib/buffered_session.c) and [format selection](webos-build/buffered_player.c).

### 5.3 Timing, pause, seek and grouping

`SETRATEANCHORTIME` maps an RTP timestamp to a network clock. The implemented rate is 0 for paused and 1 for playing. A full anchor supplies `networkTimeTimelineID`, `networkTimeSecs`, `networkTimeFrac` and `rtpTime`. A rate-only change can use the existing anchor. Do not construct an anchor from a partial set of fields.

For a running clock, compute target time as anchor time plus the signed wrap-aware difference in RTP samples divided by sample rate. For example, 44,100 samples after a 44.1 kHz anchor is one second later. Translate from the correct timeline to local time, then account for actual output delay. Reacquire the mapping on clock changes.

`FLUSHBUFFERED` supplies `flushUntilSeq` and `flushUntilTS`. The optional `flushFromSeq` and `flushFromTS` are a pair. Apply the interval using 24-bit sequence and 32-bit sample arithmetic. Respect scheduled flushes, clear stale decoded output and retain pause state across a seek. Avoid making the UI race ahead of what the output can play.

`SETPEERS` carries peer strings. `SETPEERSX` can group addresses by endpoint. Group creation may replace the original connection, change the clock source and deliver a new volume. Preserve the intended receiver level until an applicable update arrives. Keep the current route alive during bounded clock recovery. A teardown from the former owner must not stop the new route.

The PTP implementation parses Sync and Follow_Up, checks source identity, domain and sequence, and estimates a mapping from accepted samples. Timing negotiation can return `timingPort=0` on the PTP path. In other sessions, preserve the negotiated NTP timing endpoint. A software lock is evidence of clock tracking. To establish speaker synchronization, measure the same audible marker at both outputs during join, leave, pause, resume and a long run.

References include [anchors and flushes](lib/buffered_control.c), [clock tracking](lib/buffered_clock.c) and trials with a TV.

### 5.4 Volume and Now Playing

The text parameter parser accepts decimal decibels from −30 to 0 and the mute sentinel −144. Observe both the requested value and the physical output. A group slider, an endpoint slider and a HomeKit speaker control may all target the same hardware through different messages. Treat mute as explicit state and avoid feedback loops.

DMAP metadata can supply title, artist, album and duration. Artwork arrives separately. Progress commonly uses start, current and end sample positions. Convert the wrap-aware position to seconds using the active sample rate. Update while playing, hold on pause, rebase after a seek and clear previous-track data at replacement. A seek or repeated artwork payload should not blank an unchanged cover. Lyrics and music videos are separate capabilities with no general support established here.

With Spotify Desktop through macOS system output, type 96 can continue
to deliver silent ALAC packets throughout a pause. In Hybrid we observed
DMAP `caps=2` both at pause and during subsequent music. The receiver
holds the track clock for an explicit paused state (3), or for state 2
with at least half a second of all-zero PCM. For a legacy DACP session
with no state, metadata or track length, the same silence threshold
holds the estimated system audio clock. This is a display heuristic.
Audio continues to drain, sender seeks still set the clock, and another
app's sound can advance it. A sender that omits state cannot reliably
distinguish a pause from silence in the track.

See [volume parsing](lib/audio_volume.h), and [metadata](lib/audio_metadata.c).

### 5.5 Music controls from the receiver

In our Mac Music AirPlay 2 sessions, the initial SETUP supplied a
`groupUUID`. The receiver sends a binary plist in `POST /command RTSP/1.0`
through that session's encrypted event connection. The message type is
`sendMediaRemoteCommand`. The command is a decimal string in
`modernMediaRemoteCommand`. Parameters include a fresh command UUID
and the session group as the sole destination in an archived array.
See the [encoder](lib/music_command.h) and the
[Shairport Sync reference](https://github.com/mikebrady/shairport-sync/tree/43e54632377e80e9486aa09a9cadcc057bf50c3e/remote).

| Code | Action |
|---|---|
| 0, 1, 2 | Play, pause, toggle |
| 4, 5 | Next, previous |
| 8, 9 | Start and end fast-forward |
| 10, 11 | Start and end rewind |

The active player can queue only named commands at a session-specific
loopback POST endpoint. The event thread ends a scan on release or after
900 ms without a repeat. Disconnect discards queued requests. The view
continues to derive time and state from the sender and audio output.
The event connection and destination indicate a route. Each sender
decides which commands it handles.

The 1.5 beta also supports [DACP](lib/music_dacp.c) for
legacy IPv4 type 96 music. The receiver keeps the DACP-ID and Active-Remote
pair from SETUP for the session. It looks up the matching iTunes_Ctrl_
service under `_dacp._tcp.local` and accepts an SRV port from the RTSP
peer. HTTP commands go only to that peer. Controls become available
after discovery and stop on expiry, teardown or authentication refusal.
The same buttons send play, pause, playpause, nextitem, previtem,
beginff or beginrew. Both scans end with playresume. The sender must
still support the action. This return path is independent of classic
audio negotiation.

The Magic Remote pointer and OK key both reach Now Playing.
The centre button requests play or pause when the player reports a
position. A stream supplying only an estimated clock and no song details
uses toggle. Left and right start a directional scan. Repeats renew the
scan and a short tap schedules an end after 700 ms. Up and down request
previous and next. A command reply does not guarantee a timeline change.

## 6. Screen mirroring

A typical session configures type 110 and, when sound is requested, a separate type 96 stream. The screen path is a sequence of length-delimited packets. On the tested little-endian receiver the fixed header is 128 bytes.

| Header offset | Width | Interpretation used here |
|---|---|---|
| 0 | 4 | Payload size in bytes, excluding the header. This parser caps it at 32 MiB |
| 4 | 2 | Low byte selects payload type |
| 6 | 2 | Options |
| 8 | 8 | Timestamp used by frame handling |
| Remaining fields | Variable semantics | Retain the original header for authentication. No complete field map is claimed |

Type 1 carries codec configuration. Type 0 carries picture data. Parse the configuration before attempting to render dependent frames. The HEVC branch recognizes `hvc1`. Prepare the appropriate parameter sets and convert length-prefixed NAL units to the decoder’s expected form. Preserve access-unit boundaries. Use coded dimensions and crop information when orientation changes.

AP1 uses the legacy AES-CTR path. In paired AP2 mirror sessions, authenticate the 128-byte header as associated data and the encrypted image with its trailing 16-byte tag and per-stream counter. Codec changes and encryption mode are independent decisions. The live sender may choose AVC in AP2.

On rotation, distinguish the advertised display rectangle, the encoded frame, the cropped picture and the area occupied on the panel. Reconfigure the player when required, wait for a decodable frame and check motion after the transition. A keyframe visible on screen does not establish continuing playback. Test audio independently and again with the picture.

References include [mirror parser](lib/raop_rtp_mirror.c), [stream protection](lib/mirror_buffer.c) and [byte order](lib/byteutils.c).

## 7. Remote video and still images

### 7.1 Direct URL API

The sender provides a resource and a playback position. The receiver is the HTTP client for the actual movie. This distinction explains why a sender can show a working route picker while the screen remains blank. Test playlist reachability, child URLs, authorization, range requests, demux, decode, output and feedback separately.

| Request | Input or result in this fork |
|---|---|
| `POST /play` | Binary plist or `text/parameters` with `Content-Location`. `Start-Position` is fractional. `Start-Position-Seconds` is absolute |
| `POST /rate?value=0` or `1` | Pause or resume |
| `POST /scrub?position=…` | Seek in seconds. Retain a paused state if already paused |
| `GET /scrub` | Text duration and position |
| `GET /playback-info` | XML plist with measured position, duration, rate, readiness and range information |
| `POST /stop` | Release the owned item and close the associated player |
| `PUT /photo` | Display JPEG bytes or operate on a keyed cached asset |

Example body for a direct, clear-media test with `Content-Type: text/parameters` follows. Replace the example address with a media origin reachable from the receiver.

```text
Content-Location: http://192.0.2.10/movie.mp4
Start-Position-Seconds: 60
```

With a 180-second asset, the equivalent fractional start is approximately 0.333333. Confirm the first decoder samples are near 60 seconds rather than restarting at zero. Query actual position after each pause and seek. Live sliding windows require more complete range reporting than the finite VOD approximation.

For photo caching, use `X-Apple-AssetAction` with `cacheOnly` or `displayCached` and the matching `X-Apple-AssetKey`. A cached display request has no image body. This fork validates baseline or progressive 8-bit JPEGs and limits each dimension to 8,192 and the image to 16 million pixels. Errors include 412 for a missing cached asset, 415 for an unsupported image, 503 for unavailable photo output and 404 for a missing playback session. A live iPhone Photos slideshow used mirroring, so the upload fixture and the live route prove different things.

See [HTTP media handling](lib/video_http.h) and [photo orientation](webos-build/photo_orientation.h).

### 7.2 Queue and event path

1. Establish the control session and negotiate the event endpoint. In the recognized type 130 path, retain the returned control stream ID.
2. Match `insertPlayQueueItem` to the session and item. Extract its resource location, timing information and available playback options. Give a replacement item a distinct owner.
3. If the receiver can fetch the resource, start it directly or through a local media adapter. Loopback resolves on the machine opening the URL. Fetching a phone’s `127.0.0.1` URL unchanged on the TV would address the TV itself.
4. Process `setRate`, `seek` or `seekToTime`, `stop` and `playbackInfo`. The observed seek targets use `position` or `time`. Return player measurements and match request identifiers. Avoid reporting the requested position as completed playback.
5. On stop or supersession, cancel old requests and release only the old item. The next item can already own the display.

**Sender-assisted fetch, or FCUP.** In the working Mac case the receiver sent a binary plist in an RTSP `POST /command` envelope over the event connection. The relay correlated stream, sequence, requested URL and request identifier with the returned payload. A 200 response to the command alone does not deliver the playlist. The receiver still needs the resource bytes and must resolve nested playlist, initialization, segment and subtitle references.

Mac Safari completed 93 matched exchanges in a tested 720p session. Earlier iPhone requests received acknowledgments, errors or timeouts without the required data. These results rule out both blanket claims that FCUP never works and that it works for every sender. Generic reverse HTTP `/reverse` with PTTH upgrade and a complete MediaRemote implementation remain open.

See [event channel](lib/raop.c), [command handling](lib/raop_handlers.h) and [resource relay](lib/fcup.h).

## 8. Recovery and acceptance criteria

| Test | Required observation | Current evidence |
|---|---|---|
| Discovery | Correct receiver, address, features and profile before and after restart | Live LAN tests. Peer-to-peer discovery remains open |
| Pairing | Good code accepted, wrong code rejected, remembered sender survives restart, removal survives another restart | Six-message setup, session verification and three isolated process stages on Mac and ARM. Native challenge UI still needs separate testing |
| Real-time audio | Negotiated codec, advancing sample clock, volume and recovery after loss | Live AP2 audio and mirror audio. Standalone legacy Mac music open |
| Buffered audio | Authenticated records, rate and flush handling, positive writes, pause and reconnect | Live AAC-LC and controlled ALAC. Live buffered ALAC selection open |
| Group | Both endpoints continue playing through join and leave, independent level controls work | Live participation and level observations. Physical drift and alignment open |
| Mirror | Decoded motion and sound before and after rotation and reconnect | Live selected AVC and HEVC profiles. Unusual dimensions and sustained high rates need separate coverage |
| URL playback | TV fetch, correct start time, paused and playing seeks, resume and teardown | Live open AP1 and Hybrid cases. Hybrid QuickTime mid-item handoff passed for MP4 and HLS |
| Queue | Item replacement, live progress, seek completion and stale-owner rejection | Live trials on a home network and synthetic cases. General queues and interstitials open |
| Photos | Upload, cache, orientation and replacement distinguished from mirroring | Direct fixtures plus live mirrored Photos |
| Protected content | Authorized end-to-end presentation | Outside this implementation. Encrypted transport alone cannot supply it |

**Runbook for a new observation.** Record build, access policy actually in force, sender OS and app, advertised profile, negotiated stream roles, codec and source format, transport, clock source, first media arrival, first decoded sample and visible or audible output. Include pause, forward and backward seek, disconnect and reconnect. For grouped playback add endpoint identity, clock changes and independent output measurements. Redact pairing material, signed URLs and personal media metadata.

**Remaining scope.** We have no complete vendor field registry, complete legacy RAOP sender matrix, general pairing and household access model, peer-to-peer implementation, universal sender-fetch behavior, all-app queue semantics, protected playback pipeline or measured guarantee for every codec and group topology. Keep those gaps explicit when sharing this reference with another project. Port individual behaviors with their fixtures and verify them on the target receiver.
