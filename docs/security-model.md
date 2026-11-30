# Security, Privacy & Threat Model

Adding audio output — and especially **microphone input** — to a terminal emulator introduces real attack surfaces (e.g., `cat untrusted.log` containing crafted escape sequences, compromised SSH hosts attempting covert eavesdropping, or a runaway loop blasting full-scale square waves). This document defines mandatory mitigations.

---

## 1. Threat Scenarios

| # | Threat | Vector | Mitigation |
|---|---|---|---|
| T1 | **Covert microphone eavesdropping** | Malicious script, `curl \| sh`, or compromised remote SSH host emits `ESC _ A a=o,d=in ... ST` | Mandatory interactive user consent prompt; visible persistent red mic indicator; hotkey kill-switch; instant teardown on pane/process exit. |
| T2 | **Drive-by audio spam (`cat evil.txt`)** | Untrusted log file or `git diff` embeds `ESC _ A a=o ...` / `a=w` sequences | Terminal-level audio enablement policy (`off` / `ask` / `on` per profile); hard limiter/max-volume ceiling; per-tab mute toggle (`🔊`). |
| T3 | **Ear-damage / clipping attack** | Malicious client sends `g=100.0` or 16 concurrent max-amplitude streams | Terminals MUST clamp `g` to `[0.0, 1.0]`, apply a soft brick-wall limiter after mixing, and honor OS & terminal-level master volume. |
| T4 | **PTY `stdin` deadlock (DoS)** | Client opens `d=in` and stops reading `stdin`, blocking terminal PTY writes & `Ctrl+C` | Mandatory credit window (`W=` / `a=b`); non-blocking `drop-oldest` when credits hit 0; keyboard & signal bytes ALWAYS preempt audio frames. |
| T5 | **Memory exhaustion (OOM)** | Client uploads huge `a=t` clips or opens 10,000 streams | Strict per-pane limits: max concurrent streams (RECOMMENDED: `16`), max clip cache (`S=`, RECOMMENDED: `16 MiB`), max jitter buffer (`250 ms`). |
| T6 | **SHM path traversal / leak (`t=s`)** | Client passes `../../etc/passwd` or leaves orphaned `/dev/shm` files | Terminals MUST reject `t=s` names containing `/` after the leading `/` or `..`, reject `t=s` when the session is detected as remote (`SSH_CONNECTION` / non-local), and unlink SHM objects immediately after `mmap()`. |
| T7 | **Subtitle escape injection / UI spoofing (`a=s`)** | Untrusted media or remote host embeds VT escape sequences or giant text inside `a=s` captions | Terminals MUST strip C0/C1/ESC control bytes (except `\n`), cap cue length (RECOMMENDED: `1024` UTF-8 bytes) and visible lines (RECOMMENDED: max 3 lines), and render captions strictly inside a clearly styled bottom overlay visually distinct from OS permission dialogs. |

---

## 2. Microphone Capture Consent Rules (Normative)

Any terminal implementing `d=in` or `d=duplex` **MUST** enforce all of the following:

1. **No implicit approval:** `d=in` and `d=duplex` **MUST NEVER** succeed silently by default.
2. **Scoped consent prompt:** On `a=o,d=in|duplex`, the terminal presents a native UI prompt displaying:
   - The current pane title / foreground command (if local) or SSH hostname (if known via `OSC 7` / `OSC 133`).
   - Requested DSP (`AEC`, `NS`) and direction (`Mic only` vs `Full-duplex voice`).
   - Choices: **Deny** (replies `EPERM`), **Allow Once (this stream)**, **Allow for This Pane/Session**.
3. **Unmistakable live indicator:** While any capture stream is active, the terminal **MUST** display a high-contrast red recording badge (`🔴 MIC`) in the tab bar / pane header (in addition to the OS mic indicator dot).
4. **Instant user kill-switch:** The user **MUST** be able to click the mic badge or press a global terminal shortcut (e.g., `Cmd+Shift+M` / `Ctrl+Shift+M`) to immediately revoke capture, sending `ESC _ A i=<id>;EPERM:revoked by user ESC \` and closing the OS mic device.
5. **Automatic revocation:** Capture **MUST** stop immediately when:
   - The pane/tab closes or PTY hangs up.
   - The idle watchdog (`K=`) expires without `a=b` credit replenishment.
   - The foreground process group changes back to an interactive shell (optional, RECOMMENDED via `tcgetpgrp` / `OSC 133;A` prompt marker!).

---

## 3. Untrusted Playback & OSC 133 Shell-Boundary Hygiene

- Terminals MAY offer a "Mute audio at shell prompt" mode: when `OSC 133;A` (new shell prompt) arrives, any dangling `a=o` streams from an abruptly killed (`SIGKILL`) program are automatically closed and silenced.
- Background tabs SHOULD default to `duck` or `mute` unless the user explicitly pins audio for that tab (e.g. a music player or voice call).
