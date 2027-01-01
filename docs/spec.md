# BEL2 — Terminal Audio Protocol (`ESC _ A`) Specification v0.1 (Draft)

The key words **MUST**, **MUST NOT**, **REQUIRED**, **SHALL**, **SHOULD**, **SHOULD NOT**, **RECOMMENDED**, **MAY**, and **OPTIONAL** in this document are to be interpreted as described in RFC 2119.

---

## 1. Goals & Non-Goals

### 1.1 Goals
1. **1-way streaming playback** (`d=out`) for emulators (MAME), media players (`ffplay`), games (`SDL_AUDIO_DRIVER`), TTS, and screen readers — locally and over SSH.
2. **Cached one-shot sound effects** (`a=t` + `a=u`) for crisp, sub-millisecond UI/TUI feedback with ~20-byte trigger sequences.
3. **2-way full-duplex audio** (`d=in` / `d=duplex`) enabling microphone capture, terminal-native echo cancellation (AEC), push-to-talk, dictation, and remote CLI voice AI agents over plain SSH.
4. **Accurate A/V synchronization** with the Kitty Graphics Protocol (`ESC _ G`) via explicit presentation timestamps (`T=`) and hardware clock queries (`a=k`).
5. **Zero-copy local fast path** via POSIX shared memory (`t=s`) SPSC ring buffers, with seamless automatic fallback to compressed inline Opus (`t=d,f=opus`) over SSH.
6. **Strict security & PTY safety:** explicit user consent for capture, visible live mic indicators, zero PTY deadlock under backpressure, and immediate keyboard preemption (`Ctrl+C`).

### 1.2 Non-Goals
- Full DAW plugin hosting, MIDI sequencing, or lossless studio clock word-sync.
- Video transport (handled by `ESC _ G`).
- Silently playing audio or capturing microphone input without terminal policy control.

---

## 2. Wire Framing

All protocol messages (both Client → Terminal and Terminal → Client) use the standard ECMA-48 **Application Program Command (APC)** envelope with the protocol identifier **`A`**:

```abnf
message  = ESC "_" "A" control [ ";" payload ] ESC "\"
control  = pair *( "," pair )
pair     = key "=" value
key      = ALPHA *( ALPHA / DIGIT )
value    = 1*( %x21-2B / %x2D-3A / %x3C-7E ) ; printable ASCII excluding ',' ';' ESC
payload  = *BASE64                           ; RFC 4648 standard alphabet, padding optional on decode
```

### 2.1 Framing Rules
- **Terminator:** Messages **MUST** terminate with 7-bit ST (`ESC \`, `0x1B 0x5C`). Clients **MUST NOT** use `BEL` (`0x07`).
- **Chunking (`m=0|1`):** Any single APC **SHOULD** keep `payload` ≤ 4096 base64 bytes (for universal VT parser compatibility and `tmux` DCS passthrough). When splitting a large payload across chunks:
  - First chunk carries all control keys plus `m=1`.
  - Intermediate chunks carry `m=1` (and **SHOULD** carry `i=<id>` for interleaving safety).
  - Final chunk carries `m=0` (or omits `m`).
- **Quiet suppression (`q=0|1|2`):** Identical to Kitty Graphics Protocol:
  - `q=0` (default): terminal sends `OK` and error replies.
  - `q=1`: suppress `OK` replies; still send error replies.
  - `q=2`: suppress all replies (RECOMMENDED on `a=w` hot-path writes and `a=u` triggers).
- **Unknown keys:** Terminals and clients **MUST** ignore unrecognized `key=value` pairs for forward compatibility.
- **Multiplexer passthrough:** Inside `tmux` or GNU `screen`, clients MAY wrap each ≤4 KiB APC in the multiplexer's DCS passthrough envelope (`ESC P tmux; ... ESC \`).

---

## 3. Replies & Error Codes

Terminal → Client control replies use the exact same `ESC _ A` envelope on PTY `stdin`:

```text
ESC _ A i=<stream_id>[,<reply-keys>];OK ESC \
ESC _ A i=<stream_id>;<ERRCODE>:<human readable message> ESC \
```

Standard `ERRCODE` values:

| Code | Meaning |
|---|---|
| `OK` | Command succeeded |
| `EPERM` | User denied microphone capture permission or terminal policy blocked audio |
| `ENOTSUP` | Unsupported codec (`f=`), sample rate (`r=`), channels (`c=`), or direction (`d=`) |
| `EBUSY` | Stream ID already open, or max concurrent streams/capture limit reached |
| `ENOENT` | Referenced stream or clip ID (`i=`) does not exist |
| `ENOSPC` | Clip cache memory budget or playback queue full |
| `EINVAL` | Malformed key, invalid parameter range, or corrupt base64 |
| `ESHMEM` | Shared memory object could not be opened or mapped (client SHOULD fall back to `t=d`) |
| `EDEVICE` | Host audio hardware unavailable or disconnected |

---

## 4. Capability Discovery (`a=q`)

Before sending audio, clients **MUST** probe support safely using `a=q` immediately followed by a Primary Device Attributes sentinel (`CSI c`, `ESC [ c`):

```text
Client -> Term:  ESC _ A a=q,i=1 ESC \ ESC [ c
```

- A non-supporting terminal ignores the APC and replies only to `CSI c`, letting the client detect lack of support in **one single RTT** with zero timeout stall.
- A supporting terminal **MUST** reply before answering `CSI c`:

```text
Term -> Client:  ESC _ A i=1,v=1,d=play+capture,f=opus+s16le+f32le,r=48000,c=2,t=d+s,E=aec+ns+agc,M=65536;OK ESC \
```

| Reply Key | Type | Meaning |
|---|---|---|
| `v` | uint | Protocol major version (`1` for v0.1/v1.x) |
| `d` | `+`-list | Supported directions: `play`, `capture`, `duplex` |
| `f` | `+`-list | Supported formats: `opus`, `s16le`, `f32le`; **OPTIONAL** `s24le`, `dop`, `eac3` when supported (Section 5), and optionally `ogg`, `wav` for `a=t` clips |
| `r` | `+`-list | Preferred/supported sample rates in Hz (e.g. `48000` or `48000+44100+24000+16000`). PCM formats **MAY** use **OPTIONAL** higher rates (`88200`, `96000`, `176400`, `192000`, `352800`, `384000`), advertised here when supported |
| `c` | uint | Max channels supported (`2` mandatory baseline; `6`/`8`, `12` for 7.1.4, or up to `255` with `y=discrete` are **OPTIONAL**) |
| `y` | `+`-list | Optional supported channel layouts (e.g. `mono+stereo+quad+5.1+7.1+foa+discrete`; omitted = `mono+stereo`) |
| `t` | `+`-list | Supported transports: `d` (direct inline), `s` (POSIX SHM ring), `f` (file path for `a=t`) |
| `E` | `+`-list | Supported capture DSP features: `aec` (echo cancel), `ns` (noise suppress), `agc` (auto gain), `vad` (voice activity) |
| `s` | `0`\|`1` | `1` if terminal supports timed subtitle / live caption overlay (`a=s`) |
| `M` | uint | Max single APC byte length accepted by this terminal |
| `S` | uint | Max cached SFX clip storage bytes per pane (optional) |

---

## 5. Audio Formats & Codecs (`f=`)

| `f=` Value | Description | Requirements |
|---|---|---|
| `s16le` | Signed 16-bit little-endian interleaved PCM | **MUST** be supported by all terminals (zero-dependency baseline; ideal for local `t=s` SHM and short clips). |
| `opus` | Raw RFC 6716 Opus packets (1 packet per `a=w` / `a=r` frame, RECOMMENDED 20 ms at 48 kHz) | **SHOULD** be supported by all terminals (**REQUIRED** for acceptable SSH & 2-way voice bandwidth). |
| `f32le` | IEEE-754 32-bit float little-endian interleaved PCM (`[-1.0, +1.0]`) | **MAY** be supported (convenient for SDL3 `SDL_AUDIO_F32` and WebAudio/DSP engines). |
| `s24le` | Signed 24-bit little-endian interleaved PCM (3 bytes/sample) | **OPTIONAL**; terminals **MAY** support it. |
| `dop` | DoP v1.1: DSD64 (2.8224 MHz) packed into 24-bit samples (3 bytes/sample) at `r=176400` | **OPTIONAL**; terminals **MAY** support it only with a bit-exact output path to a DoP-capable DAC. |
| `eac3` | One E-AC-3 frame (1536 samples) per `a=w`, including E-AC-3 JOC (Dolby Atmos) | **OPTIONAL**; terminals **MAY** support it, but **MUST NOT** advertise `eac3` unless the platform can decode/render it. |

- **Atmos passthrough:** The vestty macOS host (deftai/libvestty) passes `eac3` to macOS `AVSampleBufferAudioRenderer`, which decodes and renders the Atmos objects. BEL2 carries no per-object metadata for this path. No sender in this repo emits `eac3` yet.
- **DoP integrity:** The `f=dop` payload **MUST** be passed through bit-exact, with no gain, mixing, resampling, dithering or muting. A terminal **MUST NOT** advertise `dop` in `a=q` `f=` unless its output path can deliver it bit-exact to a DoP-capable DAC. Native (non-DoP) DSD and DSD128 or higher are not defined in this version.
- **Current implementation conformance:** `bel2-play` and `bel2-tui` emit `s24le` and `dop` on the hi-res zero-compression SHM path (`t=s`). For PCM over SHM, the sender offers `--hires[=88200|96000|176400|192000]` and `--rate` up to 384000 Hz, with `c=2`, `c=6,y=5.1` or `c=8,y=7.1`. The current Zig reference terminal and reference codecs (`reference/bel2.h`, `reference/bel2.py`) accept only `opus`, `s16le` and `f32le`; they reject `s24le`, `dop` and `eac3` today. The vestty macOS host (deftai/libvestty) accepts `s24le`, `dop` and `eac3`, and rates `16000`, `24000`, `48000`, `88200`, `96000`, `176400`, `192000`, `352800`, `384000`, but not `44100`. These host features are implemented outside this repo in `shells/swift-metal/Sources/VesttyMetal/Bel2AudioHost.swift` (main `fc69244`; 7.1.4 and Atmos in `2ee933a`, s24le/DoP and 352.8/384 kHz in `cfe5988`).
- **Opus framing:** Each `a=w` or `a=r` message with `f=opus` carries **exactly one** raw RFC 6716 Opus packet (typically 10 ms or 20 ms; 20 ms is RECOMMENDED). No Ogg container overhead is added on streaming frames.
- **Opus DTX (Discontinuous Transmission):** During silence, senders MAY omit `a=w` / `a=r` frames or send 1–2 byte DTX comfort-noise frames; receivers **MUST** advance the stream clock smoothly using sequence numbers (`n=`) and/or PTS (`T=`).
- **Hard-clip protection (PCM only):** Terminals **MUST** soft-limit or clamp summed mixed samples to `[-1.0, +1.0]` before handing buffers to the OS audio output device.

### 5.1 Optional Multi-Channel Audio & Layouts (`c=`, `y=`)

Terminals **MUST** support mono (`c=1`) and stereo (`c=2`). Multi-channel playback and capture (`c=3..8` standard layouts, `c=12` for 7.1.4, or `c=1..255` with `y=discrete`) are **OPTIONAL** and advertised in `a=q` via `c=` and `y=`.

| `y=` Layout | Channels (`c=`) | Channel Order |
|---|---|---|
| `mono` | `1` | `C` |
| `stereo` | `2` | `FL, FR` |
| `quad` | `4` | `FL, FR, BL, BR` |
| `5.1` | `6` | `FL, FR, FC, LFE, BL, BR` (SMPTE / Vorbis mapped per RFC 7845 Family 1) |
| `7.1` | `8` | `FL, FR, FC, LFE, BL, BR, SL, SR` (SMPTE / RFC 7845 Family 1) |
| `7.1.4` (**OPTIONAL**) | `12` | `FL, FR, FC, LFE, BL, BR, SL, SR, TFL, TFR, TBL, TBR` (four overhead height channels) |
| `foa` | `4` | First-Order Ambisonics (ACN channel order, SN3D normalization — RFC 8486) |
| `discrete` | `1..255` | Unmapped discrete channels (multi-input interfaces / DAWs, typically over `t=s` SHM) |

The `7.1.4` height layout is **OPTIONAL**; `5.1.2` and `5.1.4` are not defined. Senders **SHOULD** send `y=7.1.4` with `c=12`; receivers **MAY** infer the layout from `c=12`. The vestty macOS host accepts `c=1..12` and infers 7.1.4 from `c=12`; it does not parse `y=7.1.4`, but tolerates unknown `y=` values. It renders the 12-channel bed as virtual HRTF speakers on headphones/2ch output or discretely to a multichannel DAC. Twelve-channel PCM (`s16le`, `s24le`, `f32le`) works over direct transport, though SHM (`t=s`) is typical; 12-channel Opus multistream is not implemented. The Zig reference terminal supports layouts only up to 7.1.

- **Opus multi-channel encoding:** For `f=opus` with `c > 2`, frames **MUST** use RFC 7845 Opus Multistream packets matching the standard channel mapping family for `y=` (Family 1 for `quad`/`5.1`/`7.1`, Family 2 for `foa`, Family 255 for `discrete`).
- **Graceful stereo fallback:** If a client opens `a=o,c=6,y=5.1` on a stereo-only (`c=2`) terminal, the terminal **MAY** either:
  1. Negotiate down by replying `OK` with `c=2,y=stereo` (signaling the client to downmix *before* encoding — saving SSH bandwidth), **OR**
  2. Accept `c=6,y=5.1` and downmix/binauralize locally on the host audio device, **OR**
  3. Reject with `ENOTSUP:max channels is 2`.
- **Stereo pan (`P=`):** Applies to mono/stereo (`c <= 2`); ignored for multi-channel (`c > 2`).

---

## 6. Stream Lifecycle & Commands

Stream IDs (`i=<uint32>`, `1..4294967295`) are scoped **per terminal pane/PTY**. Stream ID `0` is reserved.

### 6.1 Open Stream (`a=o`)

```text
ESC _ A a=o,i=10,d=out,f=opus,r=48000,c=2,l=40,g=1.0,R=game,t=d ESC \
```

| Key | Default | Values / Semantics |
|---|---|---|
| `i` | *(required)* | Unique 32-bit unsigned stream ID within this pane |
| `d` | `out` | `out` (1-way playback), `in` (1-way mic capture), `duplex` (synchronized 2-way playback + capture sharing AEC reference) |
| `f` | `s16le` | Codec format (`opus`, `s16le`, `f32le`; **OPTIONAL** `s24le`, `dop`, `eac3`, per Section 5) |
| `r` | `48000` | Sample rate in Hz (`16000`, `24000`, `44100`, `48000`; Opus always decodes at `48000` or requested rate). PCM formats **MAY** use **OPTIONAL** higher rates (`88200`, `96000`, `176400`, `192000`, `352800`, `384000`) advertised in `a=q` `r=`; `dop` uses `176400` |
| `c` | `2` (out) / `1` (in) | Channel count (`1` or `2` mandatory; `3..8`, `12` for 7.1.4, or `1..255` with `y=discrete` are **OPTIONAL**, per Section 5.1) |
| `y` | inferred from `c` | **OPTIONAL** channel layout: `mono`, `stereo`, `quad`, `5.1`, `7.1`, `7.1.4`, `foa`, `discrete` |
| `t` | `d` | Transport: `d` (direct inline base64), `s` (POSIX SHM ring buffer — Section 8) |
| `l` | `40` | Target jitter-buffer playout latency in milliseconds (`10..500`) |
| `g` | `1.0` | Linear gain multiplier (`0.0..1.0`; terminals **MUST** clamp > `1.0` to `1.0`) |
| `P` | `0.0` | Stereo balance/pan (`-1.0` full left .. `0.0` center .. `+1.0` full right) |
| `X`, `Y`, `Z` | *(none)* | **OPTIONAL** positioned streams (object-style audio): floats in meters, listener at origin, +X right, +Y up, -Z front. When only some coordinates are given, Z defaults to -1. One mono/stereo stream is one positioned object; multiple objects use concurrent streams, not per-object metadata within one stream. Terminals **MAY** ignore these keys; the Zig reference ignores them, while the vestty macOS host renders them (Section 6.4) |
| `R` | `media` | Audio role hint: `media`, `game`, `voice`, `sfx` (informs OS audio session category & ducking) |
| `E` | *(none)* | Requested capture DSP (`in`/`duplex` only): `+`-separated subset of `aec`, `ns`, `agc`, `vad` |
| `W` | `16` | Initial capture credit window in frames (`in`/`duplex` only — Section 7.2) |
| `F` | `20` | Capture frame duration in ms (`10` or `20`, `in`/`duplex` only) |
| `K` | `5000` | Idle watchdog timeout in ms (optional; `0` = no watchdog). If no `a=w`/`a=b`/`a=k` arrives within `K` ms on a dead/stalled client, terminal MAY pause or close the stream. |

- For `d=in` or `d=duplex`, the terminal **MUST** verify explicit user consent (Section 2 of `docs/security-model.md`) before replying `OK`. If denied, it **MUST** reply `EPERM`.
- On `OK`, the reply includes the actual negotiated parameters (`r=`, `c=`, `E=`, and for `t=s` the SHM ring layout).

### 6.2 Write Playback Frame (`a=w`)

```text
ESC _ A a=w,i=10,n=42,T=840000,q=2;<base64-encoded-audio> ESC \
```

| Key | Semantics |
|---|---|
| `i` | Open playback/duplex stream ID |
| `n` | Monotonic 32-bit frame sequence number (wraps mod 2³²; used for loss detection & Opus PLC) |
| `T` | Optional presentation timestamp (PTS) in microseconds relative to stream open (`0` = play next in FIFO order) |
| `m` | `1` if more chunks follow for this frame, `0` (or omitted) on final chunk |
| `q` | Strongly RECOMMENDED `q=2` on hot path |

**Jitter buffer & underrun rules:**
- Terminals **MUST** buffer until `l` ms of audio is queued before starting playout (unless flushed/drained).
- On a missing sequence number (`n` gap) with `f=opus`, the terminal **SHOULD** invoke `opus_decode(..., NULL, 0, ...)` for Packet Loss Concealment (PLC).
- If the playback buffer exceeds `max(4 * l, 250)` ms (e.g. bursty SSH delivery), the terminal **SHOULD** drop oldest queued frames (or gently time-stretch) to bound latency instead of growing memory unboundedly.

### 6.3 Flush Playback Buffer (`a=x`)

```text
ESC _ A a=x,i=10,q=2 ESC \
```

Immediately discards all queued unplayed samples for stream `i` (with a tiny ~3 ms crossfade to zero to avoid audible clicks). **Essential for:**
- Voice AI barge-in (user starts speaking mid-sentence → instant silence!)
- Video seek (`ffplay`)
- Game pause / scene cut

### 6.4 Stream Controls (`a=p`)

```text
ESC _ A a=p,i=10,g=0.65,P=-0.2,S=play,M=0,q=2 ESC \
```

| Key | Values |
|---|---|
| `S` | `play` (resume) or `pause` |
| `g` | Gain `0.0..1.0` |
| `P` | Stereo pan `-1.0..+1.0` |
| `M` | `0` (unmute) or `1` (mute) |
| `X`, `Y`, `Z` | **OPTIONAL** live position updates in meters, using the same coordinates as `a=o` |

**OPTIONAL** positioned streams (object-style audio) use `X`, `Y`, `Z` on `a=o` and `a=p`. `bel2-play --pos X,Y,Z` positions a stream; `--orbit-test` sends live `a=p` updates at 25 Hz. The vestty macOS host uses `AVAudioEnvironmentNode` with `.HRTFHQ` and applies AirPods head tracking to listener orientation via `CMHeadphoneMotionManager` on macOS 14+. This is BEL2-native stream positioning, not Dolby Atmos object metadata over BEL2. The Zig reference ignores these coordinates and permits 16 concurrent streams per pane (64 only on the unmerged `gamma/streams64` branch); the vestty host has no fixed cap in `Bel2AudioHost.swift`.

### 6.5 Cached One-Shot Sound Effects (`a=t` Upload + `a=u` Trigger)

Upload a short clip once (stored in the pane's audio clip cache, subject to `S=` storage cap):

```text
ESC _ A a=t,i=100,f=opus,r=48000,c=1,m=0;<base64-clip> ESC \
```

Trigger playback anytime with zero payload (~22 bytes!):

```text
ESC _ A a=u,i=100,g=0.75,P=0.0,q=2 ESC \
```

Delete a cached clip with `a=c,i=100` (or all clips + streams with `a=c,d=A`). Multiple overlapping `a=u` triggers of the same clip ID **SHOULD** be polyphonically mixed (capped at e.g. 8 simultaneous voices per clip).

### 6.6 Clock & Buffer Telemetry Query (`a=k`)

```text
Client -> Term:  ESC _ A a=k,i=10 ESC \
Term -> Client:  ESC _ A i=10,T=820400,B=38,U=0,D=0;OK ESC \
```

| Reply Key | Meaning |
|---|---|
| `T` | Current hardware playback clock (PTS in microseconds actually reaching DAC) |
| `B` | Currently queued buffer depth in milliseconds |
| `U` | Cumulative underrun count since stream open |
| `D` | Cumulative dropped/overflow frame count since stream open |

### 6.7 Close / Cleanup (`a=c`)

- Close one stream or cached clip: `ESC _ A a=c,i=10,q=2 ESC \`
- Close all streams & clips in this pane: `ESC _ A a=c,d=A,q=2 ESC \`
- **Automatic cleanup:** When a PTY closes, hangs up (`SIGHUP`), or switches away from an exited child process, the terminal **MUST** immediately stop any active capture streams, release the OS microphone, clear the red mic indicator, clear active subtitle cues for that stream, and free pane audio resources.

### 6.8 Timed Subtitles & Live Captions (`a=s`)

Carry UTF-8 subtitle or live caption cues synchronized to an audio stream's PTS clock — supporting movie/media subtitles (`ffplay`), accessibility captions (visible even when the terminal or tab is muted!), streaming AI voice transcripts, and multi-language tracks:

```text
ESC _ A a=s,i=10,n=42,T=840000,D=3200,F=1,l=en,k=narrator,q=2;<base64(utf8-text)> ESC \
```

| Key | Default | Semantics |
|---|---|---|
| `i` | `0` | Associated audio stream ID (`0` = standalone pane caption not tied to an audio stream) |
| `n` | `0` | Cue ID (`1..2³²-1`). Sending a new `a=s` with the same `(i, n)` **replaces** that cue in place (enabling live streaming partial → final updates). `n=0` with empty payload clears all active cues for stream `i`. |
| `T` | `0` | Presentation timestamp in microseconds on stream `i`'s hardware DAC clock (`0` = display immediately). |
| `D` | `0` | Display duration in milliseconds (`0` = remain visible until replaced, explicitly cleared, `a=x` flushed, or stream closed). |
| `F` | `1` | Finality flag: `0` = interim/streaming hypothesis (terminal MAY style subtly, e.g. dimmed/italic), `1` = final committed cue. |
| `l` | *(none)* | Optional BCP-47 language tag (e.g. `en`, `ja`, `es-MX`) so users can toggle or select a preferred subtitle language track. |
| `k` | *(none)* | Optional speaker or track label (e.g. `assistant`, `user`, `sfx`, `narrator`). |
| `m` | `0` | Standard chunking (`1` = more chunks follow) for long UTF-8 cues. |
| `q` | `0` | `q=2` RECOMMENDED on streaming captions. |

**Rendering & Synchronization Rules:**
- **Payload:** Base64-encoded UTF-8 plain text (`\n` permitted for 2-line captions). An empty payload (`;` omitted or empty) clears cue `n` (or all cues on stream `i` when `n=0`).
- **Clock sync:** When `i > 0` and `T > 0`, the terminal **SHOULD** display the cue when stream `i`'s hardware playback clock reaches `T` and hide it at `T + D*1000`.
- **Flush & mute behavior:** `a=x` (flush) **MUST** discard pending unshown cues and clear active cues for stream `i` (critical for voice AI barge-in). Muting a stream (`M=1`) or tab **SHOULD NOT** hide subtitles — captions remain visible for accessibility and silent viewing.
- **Bidirectional option:** Terminals with OS on-device speech recognition MAY also emit `a=s` cues from Terminal → Client on `stdin` for an open capture/duplex stream `i` (with `F=0` partials and `F=1` finals).
- **Security:** Terminals **MUST** treat subtitle text strictly as untrusted plain text — **MUST NOT** interpret ANSI/VT escape sequences inside decoded subtitle bytes and **MUST** strip non-newline C0/C1 control characters.

---

## 7. 2-Way Full-Duplex Capture (`d=in` / `d=duplex`)

### 7.1 Captured Frame Format (`a=r`, Terminal → Client on `stdin`)

```text
ESC _ A a=r,i=10,n=17,T=340000,f=opus,L=38,V=1;<base64-opus-packet> ESC \
```

| Key | Semantics |
|---|---|
| `i` | Open capture/duplex stream ID |
| `n` | Monotonic 32-bit capture sequence number |
| `T` | Capture timestamp in microseconds relative to stream open |
| `f` | Codec (`opus`, `s16le`, `f32le`) |
| `L` | Optional RMS signal level (`0..100` integer dB-mapped meter for live VU bars without decoding!) |
| `V` | Optional VAD flag (`0` = silence/noise, `1` = speech detected) |

### 7.2 Credit-Based Flow Control (`W=` and `a=b`) — Preventing PTY Deadlock

Terminal → Client PTY `stdin` buffers are small (typically 1–4 KiB on macOS/Linux). Writing unbounded audio into `stdin` when a client stalls would **block the terminal's PTY writer and freeze `Ctrl+C` and keyboard input**.

Therefore, capture **MUST** use a credit window:
1. `a=o` sets initial credits `W` (default `16` frames = 320 ms at 20 ms/frame).
2. Each `a=r` frame emitted by the terminal decrements the stream's remaining credits by 1.
3. The client replenishes credits periodically (e.g. every 4–8 frames) with:
   ```text
   ESC _ A a=b,i=10,W=8,q=2 ESC \
   ```
   (`W` is **additive** up to a terminal-enforced max window of `64` frames).
4. When credits reach `0`, the terminal **MUST NOT** block the PTY; it drops new capture frames (incrementing `D` drop counter) and **MUST** continue delivering keyboard, mouse, and signal bytes (`Ctrl+C`) with strict priority.

### 7.3 Terminal-Side Echo Cancellation (`d=duplex,E=aec+ns+agc`)

When a stream is opened with `d=duplex`, the terminal binds the capture input and playback output to a shared acoustic reference:
- **macOS:** CoreAudio `kAudioUnitSubType_VoiceProcessingIO`
- **Linux:** PipeWire `module-echo-cancel` / WebRTC AEC3
- **Windows:** WASAPI Voice Capture DSP (`CLSID_CWMAudioAEC`)

Performing AEC inside the local terminal eliminates SSH network jitter from the echo path — enabling natural, barge-in full-duplex voice conversations over high-latency SSH links.

---

## 8. Local Shared-Memory Ring Buffer Transport (`t=s`)

For local applications (e.g., MAME, `ffplay`, DAWs) running on the same host as the terminal, `t=s` eliminates base64 encoding and PTY copy overhead completely:

1. Client creates a POSIX SHM segment (`shm_open("/bel2-<pid>-<id>", O_CREAT|O_RDWR|O_EXCL, 0600)`) sized to `sizeof(bel2_shm_header_t) + ring_bytes`.
2. Client sends `a=o,i=10,d=out,f=s16le,r=48000,c=2,t=s,S=<total_bytes>;<base64(shm_name)>`.
3. Terminal maps the SHM segment (`PROT_READ | PROT_WRITE`), validates magic/version, **unlinks the SHM name** (matching Kitty Graphics `t=s` leak-prevention semantics!), and replies `OK`.
4. Client writes interleaved PCM frames into the lock-free SPSC ring using C11 acquire/release atomics (`write_pos`); terminal audio callback reads (`read_pos`). No per-frame APC is required!

**Known sender bug:** For `s24le` and `dop`, `bel2-play` currently writes the SHM header `format` field as `s16le`. The `a=o` `f=` key is authoritative.

### 8.1 `bel2_shm_header_t` (64-Byte Cache-Line Aligned)

```c
typedef struct {
    uint32_t magic;        /* 0x42454C32 ("BEL2") */
    uint32_t version;      /* 1 */
    uint32_t format;       /* 1 = s16le, 2 = f32le */
    uint32_t sample_rate;  /* e.g. 48000 */
    uint32_t channels;     /* 1..255 (1-2 mandatory, 3+ optional) */
    uint32_t ring_bytes;   /* Power of 2, bytes of audio data after header */
    uint32_t flags;        /* bit 0 = flush_req, bit 1 = paused, bit 2 = closed */
    uint32_t channel_layout; /* 0=default, 1=mono, 2=stereo, 3=quad, 4=5.1, 5=7.1, 6=foa, 7=discrete */
    /* --- Cache line 2 (producer-owned) --- */
    uint64_t write_pos;    /* Monotonic byte offset written by producer (atomic release) */
    uint64_t write_pts_us; /* PTS corresponding to write_pos */
    uint64_t pad1[6];
    /* --- Cache line 3 (consumer-owned) --- */
    uint64_t read_pos;     /* Monotonic byte offset read by consumer (atomic release) */
    uint64_t played_pts_us;/* Hardware DAC clock PTS (for A/V sync!) */
    uint32_t underruns;
    uint32_t overruns;
    uint64_t pad2[5];
} bel2_shm_header_t;       /* 192 bytes total (3 x 64B cache lines) */
```

---

## 9. Coexistence with Existing Terminal Protocols

- **Kitty Graphics (`ESC _ G`):** Shares the exact APC parser state machine; dispatch branches on the single byte after `ESC _` (`'G'` → graphics, `'A'` → audio).
- **Kitty Keyboard (`CSI u`) & SGR Mouse (`CSI < ...`):** Completely disjoint escape prefixes (`CSI` vs `APC`). Existing clients that skip unknown APCs (`ESC _ ... ST`) safely ignore `ESC _ A` replies without leaking characters.
- **Pane / Tab Focus Policy:** Terminals SHOULD expose user settings for background-tab audio (`allow`, `duck`, `mute`) and MUST show a speaker icon (`🔊`) on tabs emitting audio and a red mic icon (`🔴`) on tabs capturing audio.
