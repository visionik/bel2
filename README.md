# Terminal Audio Protocol (`ESC _ A`) — v0.1 Draft

> **Working repo name** (local git only — see [Naming Ideas](#naming-ideas) below).

An open, low-latency, **1-way (playback) and 2-way (full-duplex microphone + playback)** audio protocol for modern terminal emulators, modeled directly on the [Kitty Graphics Protocol](https://sw.kovidgoyal.net/kitty/graphics-protocol/) (`ESC _ G ... ESC \`).

## Why?

Modern terminals already carry 60 FPS Retina graphics (`ESC _ G`), physical key press/release (`CSI u`), pixel-accurate mouse (`SGR 1016`), and clipboard (`OSC 52`) — locally and **over plain SSH without X11**.

Audio is the last missing primitive. Without it:
- Retro emulators (**MAME**), media players (**`ffplay`**), and SDL apps (`sdl-kitty`) run silently over SSH.
- **CLI AI voice agents**, dictation tools, and remote push-to-talk workflows cannot use your local microphone or play low-latency speech over SSH without separate WebRTC/PulseAudio tunnels.
- TUI apps and widgets are stuck with the 1963 ASCII bell (`\x07`).

`ESC _ A` brings **1-way playback**, **cached one-shot SFX**, **2-way full-duplex voice with terminal-side AEC**, **A/V lip-sync clocks**, and **zero-copy local POSIX SHM ring buffers** to the terminal — while staying **< 6 KB/s** for speech and **< 18 KB/s** for stereo music over SSH via Opus.

## Architecture

```mermaid
flowchart LR
    subgraph Client["CLI / App (Local or Remote over SSH)"]
        APP["SDL3/SDL2 App, MAME, ffplay, Voice AI Agent, TUI"]
        ENC["TAP Client (Opus / PCM encoder + jitter/PTS clock)"]
    end

    subgraph Wire["Standard PTY / SSH Stream"]
        TX["Stdout: ESC _ A a=w ... ; base64 ST (Playback)"]
        RX["Stdin:  ESC _ A a=r ... ; base64 ST (Capture / Replies)"]
        SHM["Optional Local POSIX SHM SPSC Ring (t=s, <5ms)"]
    end

    subgraph Term["Terminal Emulator (Ghostty, Kitty, Rex, iTerm2, WezTerm)"]
        PAR["APC Parser (ESC _ A) + Permission Gate"]
        MIX["Per-Pane Mixer + Jitter Buffer + Hardware Clock"]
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

    C->>T: ESC _ A a=q,i=1 ST + CSI c (Probe capabilities)
    T-->>C: ESC _ A i=1,v=1,d=play+capture,f=opus+s16le,r=48000,c=2,t=d+s;OK ST
    C->>T: ESC _ A a=o,i=10,d=duplex,f=opus,r=48000,c=1,E=aec+ns,R=voice,W=16 ST
    T->>U: Native mic permission prompt + red mic badge in pane chrome
    U->>T: Allow for this pane
    T-->>C: ESC _ A i=10,r=48000,c=1,E=aec+ns;OK ST
    loop Full-Duplex 20ms Opus Frames (~5.4 KB/s each way)
        T-->>C: ESC _ A a=r,i=10,n=1,T=20000,f=opus,L=42;<b64> ST
        C->>T: ESC _ A a=w,i=10,n=1,T=20000,f=opus,q=2;<b64> ST
    end
    Note over C,T: User interrupts (barge-in)
    C->>T: ESC _ A a=x,i=10,q=2 ST (Instant flush of queued TTS)
    C->>T: ESC _ A a=c,i=10,q=2 ST (Close stream, mic LED off)
```

## Wire Quick Reference

Every packet uses the standard ANSI APC envelope with prefix **`A`**:

```text
ESC _ A <key=value,...> [ ; <base64-payload> ] ESC \
```

| Action (`a=`) | Direction | Purpose |
|---|---|---|
| `q` | Client → Term | Capability query (pair with `CSI c` DA1 sentinel for instant fallback) |
| `o` | Client → Term | Open stream (`d=out\|in\|duplex`, `f=opus\|s16le\|f32le`, `r=48000`, `c=1\|2`, `t=d\|s`) |
| `w` | Client → Term | Write playback audio frame (`i=id`, `n=seq`, `T=pts_us`, `m=0\|1`) |
| `r` | Term → Client | Captured mic frame on `stdin` (`i=id`, `n=seq`, `T=pts_us`, `L=rms_level`, `V=vad`) |
| `s` | Bidirectional | Timed subtitle / live caption cue (`i=id`, `n=cue_id`, `T=pts_us`, `D=dur_ms`, `F=0\|1`, `l=lang`, `k=speaker`) |
| `u` | Client → Term | Trigger cached one-shot sound effect (`a=t` uploads once, `a=u` replays in 20 bytes) |
| `p` | Client → Term | Update live stream controls (pause/resume `S=`, gain `g=`, pan `P=`, mute `M=`) |
| `x` | Client → Term | Flush queued playback buffer immediately (barge-in / seek / game pause) |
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
| Uncompressed 48 kHz Stereo Inline | `s16le` (`t=d`) | 3,840 B | ~5,150 B | 257 KB/s (2 chunks) |

## Repository Layout

- [docs/spec.md](docs/spec.md) — Complete formal RFC-2119 specification (`v0.1-draft`)
- [docs/security-model.md](docs/security-model.md) — Microphone consent UX, runaway-audio protection, PTY backpressure & SSH isolation
- [docs/av-sync-and-sdl3.md](docs/av-sync-and-sdl3.md) — Synchronizing `ESC _ A` with Kitty Graphics (`ESC _ G`) + `SDL_AUDIO_DRIVER=kitty` blueprint
- [docs/wire-examples.md](docs/wire-examples.md) — Annotated real wire traces for playback, SFX caching, full-duplex voice, and POSIX SHM
- [reference/tap_proto.py](reference/tap_proto.py) — Zero-dependency Python 3 reference encoder/decoder & stream state validator
- [reference/tap_proto.h](reference/tap_proto.h) — Single-header C99 wire encoder/decoder (ready for `sdl-kitty` & terminal emulators)
- [tests/test_tap_proto.py](tests/test_tap_proto.py) — Conformance test suite (Python + compiled C99 tests)

## Run Checks

```bash
make check
```

## Naming Ideas

Placeholder local directory is `terminal-audio-protocol`. Shortlist before publishing:

1. **`kittyaudio`** — obvious sibling to Kitty Graphics Protocol (`sdl-kitty` / `libkittyops`)
2. **`termaudio`** — clean, terminal-agnostic (Ghostty, Kitty, Rex, iTerm2, WezTerm)
3. **`tap-spec`** / **`term-audio-protocol`** — mirrors LSP / DAP / MCP naming
4. **`vt-audio`** / **`vtaudio`** — classic VT/ANSI systems feel
5. **`ptyvox`** — punchy, hints at both 1-way audio and 2-way voice over PTY
6. **`audterm`** / **`sonitty`** — short, memorable, zero collisions

## License

Zlib License — see [LICENSE](LICENSE).
