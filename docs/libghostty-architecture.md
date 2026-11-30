# `libghostty-vt` & Multi-Terminal 3-Layer Implementation Guide

This document defines the reference **3-layer architecture** for integrating **`BEL2` (`ESC _ A`)** into **`libghostty-vt` / `libghostty`** — and by extension into **Ghostty**, **Rex**, and any other terminal emulator or client built on `libghostty-vt`.

---

## 1. Design Philosophy: Three Strictly Decoupled Layers

Terminal emulators have wildly different deployment topologies:
- **Local desktop app** (Ghostty macOS / GTK, Kitty, WezTerm): VT parser, codecs, and hardware audio live in one process.
- **Split daemon + client** (**Rex**): `rex-server` owns the PTY and `libghostty-vt` on a remote host, while `Rex.app` (macOS / iOS / Web) owns the user's speakers, microphone, and mic-consent UI.
- **Headless / WASM / test harnesses**: VT parsing runs with zero OS audio or `libopus` linked in.

Splitting `BEL2` into **3 strict layers** satisfies all three without compromise:

```mermaid
flowchart TB
    subgraph L1["Layer 1: Protocol (inside libghostty-vt - zero deps)"]
        APC["src/terminal/apc.zig ('A' prefix) -> src/terminal/bel2/"]
        CMD["Parser, base64/chunk reassembly, path/caption sanitization, credits"]
        EFF["Effect callback: GHOSTTY_TERMINAL_OPT_BEL2 + WRITE_PTY"]
    end

    subgraph L2["Layer 2: Codecs, Timing & Optional Bus Mixer (bel2-codec)"]
        DEC["Opus / s16le / f32le decode + encode + PLC"]
        SHM["Local POSIX SHM SPSC ring adapter (t=s)"]
        JIT["Per-stream jitter buffer, resampler, 5.1->2.0 downmix, PTS clock"]
        MIX["Optional f32 bus mixer + ear-safety soft limiter (~100 LOC)"]
    end

    subgraph L3["Layer 3: Audio Channels & Host UX (bel2-audio)"]
        OUT["Speaker Output channel (CoreAudio / PipeWire / WASAPI / WebAudio)"]
        IN["Mic Input & Voice Duplex channel (OS VoiceProcessingIO AEC/NS/AGC)"]
        UX["Mic permission prompt, red MIC badge, per-pane mute, caption overlay"]
    end

    APC --> CMD --> EFF
    EFF -->|"Local call OR forward untouched over Rex wire"| DEC
    EFF -->|"t=s local only"| SHM
    EFF -.->|"a=s captions (works even when muted)"| UX
    DEC --> JIT --> MIX -->|"Single master f32 pull"| OUT
    SHM --> JIT
    IN -->|"Mic f32 push"| DEC
    UX -.-> IN
    UX -.-> MIX
```

---

## 2. Layer 1 — Protocol (`libghostty-vt`, Zero Dependencies)

### Where It Lives in `ghostty`
Follows the exact conventions in `src/terminal/c/AGENTS.md` and mirrors `src/terminal/kitty/`:

| File | Responsibility |
|---|---|
| `src/terminal/apc.zig` | Add `.bel2` to `apc.Protocol` and detect `id.len == 0 and byte == 'A'` right alongside `'G'` (Kitty Graphics), gated by `comptime build_options.bel2_audio` and `self.enabled.contains(.bel2)`. |
| `src/terminal/bel2/command.zig` | Zero-allocation key=value parser, base64 decoder, chunk accumulator (`m=1`/`m=0`), `max_bytes` guard, `t=s` path validator, and `a=s` caption control-char sanitizer. |
| `src/terminal/bel2/response.zig` | Formats `ESC _ A ... ST` replies (`OK`/`ERR`, `a=r` capture frames, `a=k` clock reports) into caller-provided buffers for `GHOSTTY_TERMINAL_OPT_WRITE_PTY`. |
| `src/terminal/c/bel2.zig` | C ABI wrapper using `lib.TaggedUnion` and the `GHOSTTY_INIT_SIZED` sized-struct pattern. |
| `include/ghostty/vt/bel2.h` | Public C header re-exported via `include/ghostty/vt.h` and `src/lib_vt.zig`. |

### Free Wins Already Built Into `libghostty-vt`
`libghostty-vt` already exposes the exact hooks needed for `BEL2` security & lifecycle:

| Existing `libghostty-vt` Effect | How `BEL2` Uses It |
|---|---|
| `GHOSTTY_TERMINAL_OPT_WRITE_PTY` | Writes `BEL2` replies (`OK`/`ERR`, `a=r` mic frames, `a=k` clock) back to the PTY. |
| `GHOSTTY_TERMINAL_OPT_BELL` | Classic `0x07` `BEL` sits right beside `GHOSTTY_TERMINAL_OPT_BEL2`. |
| `GHOSTTY_TERMINAL_OPT_SEMANTIC_PROMPT` (`OSC 133`) | Auto-revokes active mic capture when a foreground command returns to the shell prompt (`security-model.md` §2.5). |
| `GHOSTTY_TERMINAL_OPT_RESET` (`RIS`, `ESC c`) | Immediately tears down all active audio streams, captions, and mic capture for the terminal. |
| `GHOSTTY_TERMINAL_OPT_UNKNOWN_SEQUENCE` | **Zero-fork prototype bridge:** Before upstreaming `.bel2` into `apc.zig`, an embedder can set `unknown_max_bytes` and intercept raw `A...` APC payloads directly using `reference/bel2.h`! |

### Layer 1 C ABI Sketch (`include/ghostty/vt/bel2.h`)

```c
typedef enum GHOSTTY_ENUM_TYPED {
    GHOSTTY_BEL2_ACTION_QUERY    = 0, /* a=q */
    GHOSTTY_BEL2_ACTION_OPEN     = 1, /* a=o */
    GHOSTTY_BEL2_ACTION_WRITE    = 2, /* a=w */
    GHOSTTY_BEL2_ACTION_SUBTITLE = 3, /* a=s */
    GHOSTTY_BEL2_ACTION_UPLOAD   = 4, /* a=t */
    GHOSTTY_BEL2_ACTION_TRIGGER  = 5, /* a=u */
    GHOSTTY_BEL2_ACTION_CONTROL  = 6, /* a=p */
    GHOSTTY_BEL2_ACTION_FLUSH    = 7, /* a=x */
    GHOSTTY_BEL2_ACTION_CLOCK    = 8, /* a=k */
    GHOSTTY_BEL2_ACTION_CREDIT   = 9, /* a=b */
    GHOSTTY_BEL2_ACTION_CLOSE    = 10,/* a=c */
    GHOSTTY_BEL2_ACTION_MAX_VALUE = GHOSTTY_ENUM_MAX_VALUE,
} GhosttyBel2Action;

/* Sized struct per libghostty-vt ABI rules (GHOSTTY_INIT_SIZED). */
typedef struct {
    size_t size;
    GhosttyBel2Action action;
    uint32_t stream_id;
    uint32_t seq;
    uint64_t pts_us;
    uint32_t duration_ms;
    uint32_t sample_rate;
    uint8_t  channels;
    uint8_t  layout;       /* bel2_layout_t */
    uint8_t  format;       /* bel2_format_t */
    uint8_t  direction;    /* bel2_dir_t */
    uint8_t  transport;    /* bel2_transport_t */
    uint8_t  quiet;        /* q=0|1|2 */
    uint8_t  flags;        /* final, mute, dsp_aec, dsp_ns, dsp_agc, more */
    uint16_t credits;      /* W= */
    float    gain;         /* g= clamped [0.0, 1.0] */
    float    pan;          /* P= clamped [-1.0, 1.0] */
    GhosttyString payload; /* Decoded bytes (Opus/PCM/SHM path/sanitized UTF-8 caption) */
    GhosttyString lang;    /* l= BCP-47 tag (subtitles) */
    GhosttyString speaker; /* k= speaker label (subtitles) */
} GhosttyBel2Command;

typedef void (*GhosttyTerminalBel2Fn)(
    GhosttyTerminal terminal,
    void *userdata,
    const GhosttyBel2Command *command
);
```

> **Non-blocking rule:** Just like every other `libghostty-vt` effect callback, `GhosttyTerminalBel2Fn` runs synchronously on the VT I/O thread and **must never block** on audio device open, Opus decode, or modal permission dialogs. It pushes the packet to a lock-free queue (Layer 2) or forwards it over RPC (Rex) and returns immediately.

---

## 3. Layer 2 — Codecs, Jitter Buffers, Clock & Optional Bus Mixer

Layer 2 (`reference/bel2_pipeline.h`) is completely **OS-audio-agnostic**. It turns Layer 1 `BEL2` commands into normalized **`f32le` interleaved PCM at the output device's native sample rate** (typically `48 kHz`), and encodes captured mic `f32le` frames back into Opus/PCM for Layer 1's `a=r` reply formatter.

### Responsibilities
1. **Codec engines (`bel2_codec_ops_t` vtable):**
   - `s16le` & `f32le` (built-in, zero deps).
   - `opus` (pluggable `libopus` — single-stream mono/stereo + RFC 7845 multistream for `5.1`/`7.1`, with built-in **Packet Loss Concealment** when a frame arrives late or drops over SSH).
2. **Local POSIX SHM adapter (`t=s`):**
   - Maps `/bel2-<pid>-<id>`, validates `BEL2_SHM_MAGIC (0x42454C32)`, unlinks immediately after `mmap()`, and exposes the exact same `pull_f32()` interface as decoded Opus streams.
3. **Timing, Resampling & Channel Mapping:**
   - Per-stream jitter buffer (target `l=` ms, capped at `250 ms`).
   - Sample-rate conversion (e.g., `44.1 kHz` game → `48 kHz` DAC).
   - Standard ITU-R BS.775 **downmix (`5.1` / `7.1` → `2.0`)** when the host output device is stereo headphones/speakers.
   - Monotonic `played_pts_us`, `buffered_ms`, `underruns`, and `drops` counters answering `a=k` clock queries.
4. **Capture Front-End:**
   - Computes peak/RMS `L=0..100` level and optional `V=0|1` VAD flag.
   - Enforces the `W=` credit window (`drop-oldest` when credits hit `0`, never stalling PTY `stdin`).

---

## 4. Mixing: Thin Per-Surface Bus Mixer vs. OS Mixing

A key architectural choice is whether Layer 3 opens **one OS audio stream per `BEL2` stream** (leaving all mixing to CoreAudio/PipeWire/WASAPI) or **one shared output stream fed by a tiny bus mixer**.

**Recommendation: Leave *inter-app* mixing to the OS, but provide a tiny (~100 LOC) optional `f32` bus mixer at the bottom of Layer 2.**

| Requirement | 1 OS Handle per `BEL2` Stream | Optional `f32` Bus Mixer + 1 OS Output |
|---|---|---|
| **Ear-safety limiter (Threat T3)** | 12 streams at `g=1.0` hard-clip or blast ears | Built-in soft limiter (`tanh` / brick-wall) caps output safely |
| **Cached one-shot SFX (`a=u`)** | Opening a CoreAudio/WASAPI device takes 15–50 ms & clicks | Bus is warm; triggers in **< 5 ms**, click-free |
| **Per-tab mute & focus ducking** | Must track & update N OS handles per pane | Single `pane_gain` float with 5 ms ramp |
| **RT thread / battery overhead** | N real-time OS callbacks active concurrently | **1** lazy-opened RT callback (auto-closes after ~2 s silence) |
| **Echo cancellation (`d=duplex`)** | Separate output units may miss VPIO reference signal | Duplex voice bus routes straight through OS `VoiceProcessingIO` |
| **Inter-app mixing (Spotify, Zoom)** | Handled by OS | Still handled by OS (terminal is 1 clean OS audio client) |

**Opt-out for graph-native hosts:** Hosts that already own a native mixing graph (e.g. Swift `AVAudioEngine` + `AVAudioMixerNode`, or WebAudio `AudioContext`) can skip `bel2_mixer` and attach each Layer 2 stream's `pull_f32()` directly to a native mixer node — as long as they insert a limiter on the master bus.

---

## 5. Layer 3 — Audio Channels (Thin OS / Host Backend)

Layer 3 knows **nothing** about escape sequences, base64, Opus, or SHM. It exposes just **three channel archetypes** via `bel2_audio_backend_t`:

1. **`BEL2_CHANNEL_OUTPUT` (Speaker / Headphones):**
   - Pulls `f32le` frames from Layer 2 (or `bel2_mixer`) on the OS real-time audio callback.
   - Lazily opens on first active stream; releases hardware after idle timeout (e.g., 2 seconds of silence) so idle terminals consume zero audio CPU/battery.
   - Handles device hot-swap (AirPods connect/disconnect, sample-rate change).
2. **`BEL2_CHANNEL_INPUT` (Microphone Only — `d=in`):**
   - Gated behind host-native user consent prompt (`Allow Once` / `Allow for Pane` / `Deny -> EPERM`).
   - Lights persistent `🔴 MIC` chrome badge + registers kill-switch hotkey.
   - Pushes captured `f32le` frames into Layer 2's encoder ring.
3. **`BEL2_CHANNEL_VOICE_DUPLEX` (Full-Duplex Voice — `d=duplex` with `E=aec`):**
   - Uses OS-native acoustic echo cancellation when available:
     - **macOS / iOS:** CoreAudio `kAudioUnitSubType_VoiceProcessingIO` (or `AVAudioEngine` with `setVoiceProcessingEnabled(true)`) — hardware-grade AEC, noise suppression, and AGC with zero extra binary size.
     - **Linux:** PipeWire `filter-chain` / `module-echo-cancel` (`media.role = Communication`).
     - **Windows:** WASAPI `AUDCLNT_STREAMOPTIONS_RAW` off + `AudioCategory_Communications` / Windows Voice Effects APO.
     - **Web:** `getUserMedia({ audio: { echoCancellation: true, noiseSuppression: true, autoGainControl: true } })`.

---

## 6. How Rex Uses the Exact Same 3 Layers Over the Network

Because Layer 1 has zero audio dependencies, **Rex** splits the stack cleanly across its existing host/client boundary:

```text
[Remote Shell / AI Agent]
        │  ESC _ A ... ST (PTY)
        ▼
[rex-server: libghostty-vt (Layer 1 ONLY)]
        │  Forwards parsed BEL2 commands + compressed Opus bytes
        │  over Rex wire (5.4 KB/s voice — zero transcoding!)
        ▼
[Rex.app (macOS / iOS / Web): Layer 2 (Opus + Mixer) + Layer 3 (CoreAudio VPIO + Mic Prompt)]
```

- **Zero double-encoding:** Opus packets generated by a remote CLI voice agent travel untouched through `rex-server` (Layer 1) all the way to `Rex.app` (Layer 2) before decoding once at your headphones.
- **Local-only SHM safety:** `rex-server` knows when a client is remote and advertises `t=d` (omitting `t=s`) in `a=q` replies automatically.
- **Multi-client clarity:** Only the focused/authorized Rex client receives `d=in` mic prompts and `🔴 MIC` indicators; background clients stay silent and never capture audio.

---

## 7. Phased Rollout Plan

1. **Phase 0 (Today — Zero Fork):** Prototype via `libghostty-vt`'s existing `GHOSTTY_TERMINAL_OPT_UNKNOWN_SEQUENCE` + `reference/bel2.h` + `reference/bel2_pipeline.h`.
2. **Phase 1 (Layer 1 Upstreamable PR to `ghostty`):** Add `.bel2` to `src/terminal/apc.zig`, `src/terminal/bel2/`, `src/terminal/c/bel2.zig`, and `include/ghostty/vt/bel2.h` (pure Zig, zero new dependencies, full fuzz & unit tests).
3. **Phase 2 (Layer 2 + Layer 3 in Ghostty macOS & Rex):** Ship `bel2_mixer` + CoreAudio `VoiceProcessingIO` + `libopus` + caption overlay; verify with `sdl-kitty` (`SDL_AUDIO_DRIVER=kitty`) and remote SSH voice agents.
4. **Phase 3 (Linux / Windows / `terminal-facts`):** Add PipeWire & WASAPI backends and record `bel2` capability fields in `visionik/terminal-facts`.
