# BEL2 — Terminal Audio Protocol (`ESC _ A`)

[![License: Zlib](https://img.shields.io/badge/License-Zlib-blue.svg)](LICENSE)

> **1963:** `BEL` (`\x07`) — one beep.  
> **2026:** **`BEL2`** (`ESC _ A`) — 1-way & 2-way full-duplex terminal audio, synced subtitles, optional surround, and zero-copy local SHM.

An open, low-latency, **1-way (playback) and 2-way (full-duplex microphone + playback)** audio protocol for modern terminal emulators, modeled directly on the [Kitty Graphics Protocol](https://sw.kovidgoyal.net/kitty/graphics-protocol/) (`ESC _ G ... ESC \`).

## Why?

Modern terminals already carry 60 FPS Retina graphics (`ESC _ G`), physical key press/release (`CSI u`), pixel-accurate mouse (`SGR 1016`), and clipboard (`OSC 52`) — locally and **over plain SSH without X11**.

Audio is the last missing primitive. Without it:
- Retro emulators (**MAME**), media players (**`ffplay`**), and SDL apps ([`sdl-kitty`](https://github.com/visionik/sdl-kitty)) run silently over SSH.
- **CLI AI voice agents**, dictation tools, and remote push-to-talk workflows cannot use your local microphone or play low-latency speech over SSH without separate WebRTC or PulseAudio tunnels.
- TUI apps and widgets are still stuck with the 1963 ASCII bell (`\x07`).

`BEL2` (`ESC _ A`) brings **1-way playback**, **cached one-shot SFX**, **2-way full-duplex voice with terminal-side AEC**, **timed subtitles / live captions**, **optional multi-channel (`5.1` / `7.1` / `foa` / `discrete`)**, **A/V lip-sync clocks**, and **zero-copy local POSIX SHM ring buffers** to the terminal, while staying **5.4 KB/s** for speech and **17.4 KB/s** for stereo music over SSH via Opus. The sender also emits **optional hi-res PCM (`s24le`, up to 384 kHz over SHM)** and **DSD64 sources via DoP v1.1** (`f=dop`, 24-bit samples at 176.4 kHz, bit-exact output to a DoP-capable DAC). The vestty macOS host (deftai/libvestty) supports **OPTIONAL** 7.1.4 (`c=12`), `f=eac3` E-AC-3 JOC (Atmos) passthrough and positioned streams (object-style audio) with live `a=p` `X`/`Y`/`Z` updates. It accepts `s24le`, `dop`, `eac3` and rates 16000, 24000, 48000, 88200, 96000, 176400, 192000, 352800, 384000 Hz, but not 44100 Hz. The Zig reference terminal and `reference/bel2.h`, `reference/bel2.py` reject these three formats; the Zig engine supports layouts only up to 7.1 and ignores position coordinates. No sender in this repo emits `eac3` yet.

DSD is a source format in `bel2-play`: SACD ScarletBook `.iso` (raw DSD64 or lossless DST, stereo and 5.1 areas), plus `.dsf`/`.dff`. Only DSD64 (2.8224 MHz) is handled. `--dsd-out pcm` decodes to PCM via ffmpeg or the optional Verin `libvest_audio` DSD64-to-`s24le` 256-tap FIR engine (`--dsd-engine verin`); `--dsd-out dop` packs DSD64 into DoP, forces gain to 1.0 and disables channel muting to preserve the markers. Native DSD on the wire and DSD128/256/512 are not defined.

## Architecture

```mermaid
flowchart LR
    subgraph Client["CLI / App (Local or Remote over SSH)"]
        APP["SDL3/SDL2 App, MAME, ffplay, Voice AI Agent, TUI"]
        ENC["BEL2 Client (Opus / PCM encoder + jitter/PTS clock)"]
    end

    subgraph Wire["Standard PTY / SSH Stream"]
        TX["Stdout: ESC _ A a=w / a=s ... ; base64 ST (Playback & Captions)"]
        RX["Stdin:  ESC _ A a=r ... ; base64 ST (Capture / Replies)"]
        SHM["Optional Local POSIX SHM SPSC Ring (t=s, <5ms)"]
    end

    subgraph Term["Terminal Emulator (Ghostty, Kitty, Rex, iTerm2, WezTerm)"]
        PAR["APC Parser (ESC _ A) + Permission Gate"]
        MIX["Per-Pane Mixer + Jitter Buffer + Hardware Clock + Subtitles"]
        AEC["OS Echo Cancellation (AEC/NS/AGC) + Mic Indicator"]
        HW["OS Audio Device (CoreAudio / PipeWire / WASAPI)"]
    end

    APP <--> ENC
    ENC --> TX --> PAR --> MIX --> HW
    HW --> AEC --> PAR --> RX --> ENC
    ENC <-.->|"Local zero-copy"| SHM <-.-> MIX
```

### 2-Way Full-Duplex Voice Flow (e.g., Remote AI Agent over SSH)

```mermaid
sequenceDiagram
    participant C as Client (Remote SSH)
    participant T as Terminal (Local)
    participant U as User

    C->>T: Probe - a=q, i=1 (+ CSI c)
    T-->>C: OK - v=1, d=play+capture, f=opus+s16le, r=48000, c=2, t=d+s, s=1
    C->>T: Open duplex - a=o, i=10, d=duplex, f=opus, c=1, E=aec+ns, R=voice, W=16
    T->>U: Native mic permission prompt + red mic badge in pane chrome
    U->>T: Allow for this pane
    T-->>C: OK - i=10, r=48000, c=1, E=aec+ns
    loop Full-Duplex 20ms Opus Frames (~5.4 KB/s each way)
        T-->>C: Capture - a=r, i=10, n=1, T=20000, f=opus, L=42, V=1 [b64]
        C->>T: Playback - a=w, i=10, n=1, T=20000, f=opus, q=2 [b64]
        C->>T: Caption - a=s, i=10, n=1, F=0, l=en, q=2 [caption b64]
    end
    Note over C,T: User interrupts (barge-in)
    C->>T: Flush - a=x, i=10, q=2 (stop queued TTS + captions)
    C->>T: Close - a=c, i=10, q=2 (mic badge off)
```

## Wire Quick Reference

Every packet uses the standard ANSI APC envelope with prefix **`A`**:

```text
ESC _ A <key=value,...> [ ; <base64-payload> ] ESC \
```

| Action (`a=`) | Direction | Purpose |
|---|---|---|
| `q` | Client → Term | Capability query (pair with `CSI c` DA1 sentinel for instant fallback) |
| `o` | Client → Term | Open stream (`d=out\|in\|duplex`, `f=opus\|s16le\|f32le\|s24le\|dop\|eac3` (`s24le`/`dop`/`eac3` **OPTIONAL**), `r=48000`, `c=1..8` or **OPTIONAL** `c=12,y=7.1.4`, `y=layout`, `t=d\|s`, **OPTIONAL** positioned streams `X=,Y=,Z=`) |
| `w` | Client → Term | Write playback audio frame (`i=id`, `n=seq`, `T=pts_us`, `m=0\|1`) |
| `r` | Term → Client | Captured mic frame on `stdin` (`i=id`, `n=seq`, `T=pts_us`, `L=rms_level`, `V=vad`) |
| `s` | Bidirectional | Timed subtitle / live caption cue (`i=id`, `n=cue_id`, `T=pts_us`, `D=dur_ms`, `F=0\|1`, `l=lang`, `k=speaker`) |
| `u` | Client → Term | Trigger cached one-shot sound effect (`a=t` uploads once, `a=u` replays in 22 bytes) |
| `p` | Client → Term | Update live stream controls (pause/resume `S=`, gain `g=`, pan `P=`, mute `M=`, **OPTIONAL** position `X=`, `Y=`, `Z=`) |
| `x` | Client → Term | Flush queued playback buffer & pending captions immediately (barge-in / seek / pause) |
| `k` | Client → Term | Query hardware playback clock (`pts_played_us`, `buffered_ms`, `underruns`) for A/V lip-sync |
| `b` | Client → Term | Replenish capture flow-control credits (`W=frames`) |
| `c` | Client → Term | Close a single stream (`i=id`) or all streams (`d=A`) |

## Bandwidth Budget (20 ms Frames)

| Workload | Codec | Raw / Frame | Wire / Frame (Base64 + APC) | Sustained PTY Rate |
|---|---|---:|---:|---:|
| Voice AI / Dictation (24 kbps mono) | `opus` | 60 B | ~108 B | **5.4 KB/s** (0 KB/s in silence w/ DTX) |
| MAME / `ffplay` Stereo (96 kbps) | `opus` | 240 B | ~348 B | **17.4 KB/s** (<1% of 1080p video) |
| 5.1 Surround Media (256 kbps, optional) | `opus` (`c=6,y=5.1`) | 640 B | ~885 B | **44.3 KB/s** (RFC 7845 multistream) |
| Local Uncompressed 48 kHz Stereo/7.1 | `s16le` (`t=s` SHM) | 3.8–15.4 KB | **0 B** (ring buffer) | **0 KB/s PTY** (<5 ms latency) |
| Local Hi-Res 192 kHz Stereo (optional) | `s24le` (`t=s` SHM) | 23,040 B | **0 B** (ring buffer) | **0 KB/s PTY**; 192000 * 3 * 2 = **1152 KB/s local SHM**, not SSH |
| Local DoP DSD64 Stereo (optional) | `dop` (`t=s` SHM) | 21,168 B | **0 B** (ring buffer) | **0 KB/s PTY**; 176400 * 3 * 2 = **1058.4 KB/s local SHM**, not SSH |
| Uncompressed 48 kHz Stereo Inline | `s16le` (`t=d`) | 3,840 B | ~5,150 B | 257 KB/s (2 chunks) |

## Repository Layout

- [docs/spec.md](docs/spec.md) — Complete formal RFC-2119 specification (`BEL2 v0.1-draft`)
- [docs/libghostty-architecture.md](docs/libghostty-architecture.md) — 3-layer implementation blueprint for `libghostty-vt` / Ghostty / Rex (Layer 1 protocol, Layer 2 codecs & optional bus mixer, Layer 3 OS audio channels)
- [docs/security-model.md](docs/security-model.md) — Microphone consent UX, runaway-audio & caption-injection protection, PTY backpressure & SSH isolation
- [docs/av-sync-and-sdl3.md](docs/av-sync-and-sdl3.md) — Synchronizing `BEL2` (`ESC _ A`) with Kitty Graphics (`ESC _ G`) + `SDL_AUDIO_DRIVER=bel2` blueprint
- [docs/wire-examples.md](docs/wire-examples.md) — Annotated wire traces for playback, SFX caching, full-duplex voice, subtitles, multi-channel, and POSIX SHM
- [zig/](zig/) — Pure-Zig 3-layer engine (`proto.zig`, `pipeline.zig`, `opus.zig`, `audio_macos.zig`) + **`bel2-run`** PTY proxy for unmodified terminals
- [examples/bel2_demo.py](examples/bel2_demo.py) — Live stereo chord, pan sweep, cached SFX, subtitle, and DAC clock demo
- [reference/bel2.py](reference/bel2.py) — Zero-dependency Python 3 reference encoder/decoder & stream state validator
- [reference/bel2.h](reference/bel2.h) — Single-header C99 Layer 1 wire encoder/decoder & SHM ring header
- [reference/bel2_pipeline.h](reference/bel2_pipeline.h) — Single-header C99 Layer 2 codec/downmix/RT-safe bus mixer & Layer 3 audio channel vtable
- [tests/test_bel2.py](tests/test_bel2.py) — Conformance test suite (Python + compiled `-std=c99 -Wall -Wextra -Werror` C99 tests)

## Try It Today (`bel2-run`) & Run Checks

```bash
# Build pure-Zig engine + bel2-run PTY proxy and hear live BEL2 playback + captions:
make demo

# Try 2-way full-duplex Opus microphone capture (CoreAudio VoiceProcessingIO AEC/NS/AGC + VU meter):
make demo-duplex

# Wrap any shell or SSH session in BEL2 today:
./zig/zig-out/bin/bel2-run --allow-mic ssh remote-box

# Run full conformance suite (Python + C99 + Zig Layer 1/2/3 + SHM + Opus roundtrip):
make check
```

## License

Zlib License — Copyright (c) 2026 Jonathan Taylor. See [LICENSE](LICENSE).
