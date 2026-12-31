# bel2-play and bel2-tui

Native BEL2 (`ESC _ A`) streaming spatial audio CLI player and interactive TUI music player built directly against `../../reference/bel2.h`.

## Features
- **Transport modes**: 20 ms 48 kHz Opus (`--opus`), raw `s16le` PCM (`--pcm`), and zero-copy local POSIX SHM ring (`--shm`).
- **Spatial & surround audio**: Discrete `5.1` (`--51`) and `7.1` (`--71`) Opus Multistream, automatic Pro Logic II `2.0 -> 5.1` matrix upmix when a source only provides 2 channels, 3D object positioning (`--pos X,Y,Z`, `--orbit-test`), and rotating 5.1 speaker test (`--51-test`).
- **SACD `.iso` & Hi-Res DSD**: Direct ScarletBook `.iso` playback (`--dsd-mode fast|hq`, `--sacd-area st|mc`), plus `.dsf`/`.dff`, local files, SomaFM radio (`--radio`, `--radio-all`), YouTube URLs (`--yt`), and `.m3u8` playlists.
- **50 Hz Telemetry & 16-Band FFT EQ**: `--meter-ms 20` emits per-frame per-channel RMS plus a 512-point Hann-windowed FFT 16-band spectrum (`45 Hz` to `18 kHz`), paired with `--eq B,M,T` 3-band audio shaping.
- **`bel2-tui`**: Interactive 2-pane player with Kitty Graphics GPU dBFS meters, 16-band EQ visualizer, top-down 2D spatial radar, YouTube album art, live BEL2 `a=k` DAC/buffer clock sync (`a` key, `[` / `]` 20 ms nudge), live channel mode toggle (`c`), live 3-band EQ presets (`e`), and Unicode fallback (`g`).

## Build & Install

```bash
make install
```

Run the TUI player:

```bash
bel2-tui playlists/rock-blues-pop-51.m3u8
```
