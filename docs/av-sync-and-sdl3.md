# A/V Synchronization & `SDL_AUDIO_DRIVER=bel2` Blueprint

This document describes how media players (`ffplay`), emulators (`MAME`), and `sdl-kitty` synchronize `BEL2` (`ESC _ A`) audio with `ESC _ G` Kitty Graphics video frames — both locally and over SSH.

---

## 1. Lip-Sync Architecture (Audio as Master Clock)

Just like native desktop media players, **the terminal's hardware audio DAC clock is the master clock**:

1. **Client opens stream:**
   - Local host (`t=s` available): opens lock-free SHM ring buffer (`s16le` or `f32le`, `48 kHz`, stereo, `64 KiB` ring = `~340 ms` capacity, target fill `30–40 ms`).
   - Over SSH (`t=d`): opens Opus stream (`f=opus,r=48000,c=2,l=60`, `96 kbps` stereo = `~17.4 KB/s`).
2. **Client writes audio with monotonic PTS (`T=` in microseconds):**
   - Frame `k` (20 ms) carries `T = k * 20000`.
3. **Client queries hardware clock (`a=k`) every ~250–500 ms (or reads `played_pts_us` atomically from SHM header at 0 cost!):**
   - Terminal reports `T=<played_pts_us>,B=<buffered_ms>,U=<underruns>,D=<drops>`.
   - Between queries, client interpolates `clock_us = last_T + (now_us - last_query_us)`.
4. **Video presentation (`ESC _ G`) paces to `clock_us`:**
   - If `video_pts > clock_us + 8ms`: wait.
   - If `video_pts < clock_us - 25ms`: drop video frame (pairs cleanly with `SDL_KITTY_ASYNC_DROP=1` over SSH!).
   - Result: **< 15 ms A/V sync accuracy even over 80 ms WAN SSH links.**

---

## 2. `SDL_AUDIO_DRIVER=bel2` Implementation Map (for `sdl-kitty`)

Integrating into SDL3 requires **~250 lines of C** under `third_party/SDL/src/audio/bel2/` (paired cleanly with `src/video/kitty/`):

| SDL3 Audio Callback | `ESC _ A` Action |
|---|---|
| `BEL2AUDIO_DetectDevices` | Probe `ESC _ A a=q,i=1 ST + CSI c` once (or honor `SDL_AUDIO_DRIVER=bel2`); register `"BEL2 Terminal Output"` (and `"BEL2 Terminal Mic"` if `d=` includes `capture`). |
| `BEL2AUDIO_OpenDevice` (playback) | Negotiate `t=s` SHM ring (if local) or `t=d,f=opus` via `dlopen("libopus")` (or `s16le` fallback); send `a=o,i=<id>,d=out,...`. |
| `BEL2AUDIO_PlayDevice` | **SHM:** memcpy into SPSC ring + atomic `write_pos` store (0 PTY bytes). **Inline:** encode 20 ms Opus packet via `libopus` (or raw `s16le` fallback) → submit via shared atomic PTY writer (`a=w,...,q=2`). |
| `BEL2AUDIO_OpenDevice` (capture) | Send `a=o,i=<id>,d=in` (or upgrade to `d=duplex` if playback stream is active on same pane for AEC!), await user consent `OK` / `EPERM`. |
| `BEL2AUDIO_RecordDevice` | Drain decoded PCM frames when `ESC _ A a=r ... ST` arrives on `stdin`; periodically send `a=b,i=<id>,W=8,q=2` to replenish credits. |
| `BEL2AUDIO_CloseDevice` | Send `a=c,i=<id>,q=2` + unmap SHM. |

### Shared PTY Mutex & Atomic APC Writer
Because both `SDL_VIDEO_DRIVER=kitty` (`ESC _ G`) and `SDL_AUDIO_DRIVER=bel2` (`ESC _ A`) write to the same PTY `fd`, both MUST submit atomic complete APC frames through a single mutex-guarded PTY writer — ensuring an `ESC _ A` audio packet is **never interleaved mid-chunk inside an `ESC _ G` graphics APC**.
