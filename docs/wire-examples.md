# Wire Examples

In all examples below, `\x1b` represents `ESC` (`0x1B`). Line breaks are added for readability; on the wire each APC is contiguous with no unescaped newlines.

---

## 1. Capability Probe (Safe Fallback on Legacy Terminals)

```text
C -> T: \x1b_Aa=q,i=1\x1b\\\x1b[c
T -> C: \x1b_Ai=1,v=1,d=play+capture+duplex,f=opus+s16le+f32le,r=48000+24000+16000,c=2,t=d+s,E=aec+ns+agc+vad,M=65536,S=16777216;OK\x1b\\
T -> C: \x1b[?62;22c
```

If the terminal does not support `ESC _ A`, the client receives only `\x1b[?62;22c` and immediately falls back without waiting for a timeout.

---

## 2. 1-Way Streaming Playback (Over SSH, 20 ms Opus Stereo)

```text
# Open playback stream id=10 (48kHz stereo Opus, 50ms jitter target, game role)
C -> T: \x1b_Aa=o,i=10,d=out,f=opus,r=48000,c=2,l=50,g=0.9,R=game,t=d\x1b\\
T -> C: \x1b_Ai=10,r=48000,c=2,l=50;OK\x1b\\

# Stream 20ms Opus frames (q=2 suppresses per-frame OK replies!)
C -> T: \x1b_Aa=w,i=10,n=1,T=0,q=2;<base64-opus-packet-1>\x1b\\
C -> T: \x1b_Aa=w,i=10,n=2,T=20000,q=2;<base64-opus-packet-2>\x1b\\
C -> T: \x1b_Aa=w,i=10,n=3,T=40000,q=2;<base64-opus-packet-3>\x1b\\

# Query hardware DAC clock for A/V lip-sync with ESC _ G video
C -> T: \x1b_Aa=k,i=10\x1b\\
T -> C: \x1b_Ai=10,T=18500,B=41,U=0,D=0;OK\x1b\\

# Close stream cleanly on exit
C -> T: \x1b_Aa=c,i=10,q=2\x1b\\
```

### 2.1 Experimental Per-Stream Position Hint

With `--pos 1,0,0`, `bel2-play` can emit this direct stereo open:

```text
C -> T: \x1b_Aa=o,i=10,d=out,f=opus,r=48000,c=2,l=60,g=1.00,X=1.00,Y=0.00,Z=0.00,t=d,q=2\x1b\\
```

`X`, `Y` and `Z` are floats describing a single position hint for the stream, not multiple objects. Terminals **MAY** ignore them; the reference terminal does not parse or render them today.

---

## 3. Cached One-Shot UI Sound Effect (`a=t` + `a=u`)

```text
# Upload short click sound once (id=101, 48kHz mono Opus)
C -> T: \x1b_Aa=t,i=101,f=opus,r=48000,c=1;<base64-clip>\x1b\\
T -> C: \x1b_Ai=101;OK\x1b\\

# Trigger anytime with 22 bytes (zero payload!)
C -> T: \x1b_Aa=u,i=101,g=0.7,q=2\x1b\\
```

---

## 4. 2-Way Full-Duplex Voice AI Agent (with AEC & Barge-In Flush)

```text
# Request full-duplex 48kHz mono Opus with OS Echo Cancellation + Noise Suppression + VAD
C -> T: \x1b_Aa=o,i=20,d=duplex,f=opus,r=48000,c=1,l=30,E=aec+ns+vad,R=voice,W=16,F=20\x1b\\

# Terminal shows native permission prompt + turns on red mic badge; user clicks Allow:
T -> C: \x1b_Ai=20,r=48000,c=1,E=aec+ns+vad;OK\x1b\\

# Terminal streams captured 20ms Opus frames on stdin (with RMS level L= and VAD V=)
T -> C: \x1b_Aa=r,i=20,n=1,T=20000,f=opus,L=12,V=0;<base64-mic-1>\x1b\\
T -> C: \x1b_Aa=r,i=20,n=2,T=40000,f=opus,L=68,V=1;<base64-mic-2>\x1b\\

# Client replenishes flow-control credits every 8 frames
C -> T: \x1b_Aa=b,i=20,W=8,q=2\x1b\\

# Client streams AI TTS audio back to terminal simultaneously (AEC cancels echo locally!)
C -> T: \x1b_Aa=w,i=20,n=1,T=0,q=2;<base64-tts-1>\x1b\\
C -> T: \x1b_Aa=w,i=20,n=2,T=20000,q=2;<base64-tts-2>\x1b\\

# User interrupts (V=1 detected while AI is talking) -> instant flush!
C -> T: \x1b_Aa=x,i=20,q=2\x1b\\

# Done -> close stream (terminal releases mic and turns off red indicator)
C -> T: \x1b_Aa=c,i=20,q=2\x1b\\
```

---

## 5. Local Zero-Copy POSIX Shared Memory Ring Buffer (`t=s`)

```text
# Client creates POSIX SHM "/bel2-4291-10" (192-byte header + 65536-byte ring = 65728 bytes)
# Base64("/bel2-4291-10") = "L2JlbDItNDI5MS0xMA=="
C -> T: \x1b_Aa=o,i=10,d=out,f=s16le,r=48000,c=2,t=s,S=65728;L2JlbDItNDI5MS0xMA==\x1b\\
T -> C: \x1b_Ai=10,t=s,r=48000,c=2;OK\x1b\\

# Audio now flows lock-free through SHM with ZERO PTY bytes!
# On exit:
C -> T: \x1b_Aa=c,i=10,q=2\x1b\\
```

### 5.1 Hi-Res PCM and DoP Sender Opens (Optional)

These opens follow `bel2-play`'s hi-res SHM path. Each uses a 192-byte header plus a 4194304-byte ring (`S=4194496`). `<base64-shm-name>` is a placeholder for the base64-encoded POSIX SHM name (`/b2h<pid>`), not literal wire bytes. The current Zig reference terminal and reference codecs reject `s24le` and `dop`; these examples require a receiver supporting the optional format.

```text
# Hi-res stereo PCM: signed 24-bit little-endian, 3 bytes/sample
C -> T: \x1b_Aa=o,i=10,d=out,f=s24le,r=192000,c=2,y=stereo,g=1.00,t=s,S=4194496,q=2;<base64-shm-name>\x1b\\

# DoP v1.1: DSD64 in 24-bit samples at 176400 Hz, gain forced to 1.00
C -> T: \x1b_Aa=o,i=10,d=out,f=dop,r=176400,c=2,y=stereo,g=1.00,t=s,S=4194496,q=2;<base64-shm-name>\x1b\\
```

DoP **MUST** reach a DoP-capable DAC bit-exact, with no gain, mixing, resampling, dithering or muting. The sender disables channel muting on this path. Known sender bug: the SHM header `format` is written as `s16le` for both opens above; the `a=o` `f=` key is authoritative.

---

## 6. Synced Subtitles & Streaming Live Captions (`a=s`)

```text
# Timed movie subtitle on playback stream id=10 (show at T=1.200s for 2.8s, English)
# Base64("Welcome to the terminal.") = "V2VsY29tZSB0byB0aGUgdGVybWluYWwu"
C -> T: \x1b_Aa=s,i=10,n=1,T=1200000,D=2800,F=1,l=en,q=2;V2VsY29tZSB0byB0aGUgdGVybWluYWwu\x1b\\

# Streaming AI voice caption on duplex stream id=20 (interim F=0 updated in-place to final F=1)
# Base64("Checking build...") = "Q2hlY2tpbmcgYnVpbGQuLi4="
C -> T: \x1b_Aa=s,i=20,n=5,T=0,D=0,F=0,l=en,k=assistant,q=2;Q2hlY2tpbmcgYnVpbGQuLi4=\x1b\\
# Base64("All 8 Kitty CTests passed!") = "QWxsIDggS2l0dHkgQ1Rlc3RzIHBhc3NlZCE="
C -> T: \x1b_Aa=s,i=20,n=5,T=0,D=3500,F=1,l=en,k=assistant,q=2;QWxsIDggS2l0dHkgQ1Rlc3RzIHBhc3NlZCE=\x1b\\

# Explicitly clear cue n=5 early (empty payload)
C -> T: \x1b_Aa=s,i=20,n=5,q=2\x1b\\
```

---

## 7. Optional Multi-Channel Audio (`5.1` Surround + Stereo Fallback)

```text
# Terminal advertises up to 8 channels (5.1 + 7.1 + First-Order Ambisonics)
T -> C: \x1b_Ai=1,v=1,d=play,f=opus+s16le+f32le,r=48000,c=8,y=mono+stereo+quad+5.1+7.1+foa,t=d+s,s=1;OK\x1b\\

# Open 5.1 surround Opus Multistream (RFC 7845 Family 1) over SSH (~44 KB/s)
C -> T: \x1b_Aa=o,i=30,d=out,f=opus,r=48000,c=6,y=5.1,l=60,R=media,t=d\x1b\\
T -> C: \x1b_Ai=30,r=48000,c=6,y=5.1;OK\x1b\\

# Example of graceful stereo negotiation on a 2-channel laptop terminal:
# T -> C: \x1b_Ai=30,r=48000,c=2,y=stereo;OK\x1b\\
# (Client downmixes to stereo before Opus encoding to save SSH bandwidth!)
```
