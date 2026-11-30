#!/usr/bin/env python3
"""Interactive BEL2 client demo — run via `bel2-run python3 examples/bel2_demo.py`.

Demonstrates:
  1. Capability probe (`a=q`) + live reply parsing
  2. Cached one-shot SFX upload (`a=t`) & instant trigger (`a=u`)
  3. Stereo 48 kHz chime chord + left->right pan sweep (`a=o`, `a=w`, `a=p`)
  4. Synchronized live captions (`a=s`)
  5. Hardware DAC clock query (`a=k`) for A/V lip-sync
"""

import math
import os
import select
import struct
import sys
import termios
import time

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "reference"))
import bel2


def send(data: bytes) -> None:
    os.write(sys.stdout.fileno(), data)


def read_reply(timeout: float = 0.5) -> str:
    fd = sys.stdin.fileno()
    buf = b""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        r, _, _ = select.select([fd], [], [], max(0.01, deadline - time.monotonic()))
        if not r:
            break
        chunk = os.read(fd, 4096)
        if not chunk:
            break
        buf += chunk
        if b"\x1b\\" in buf:
            break
    return buf.decode("utf-8", errors="replace")


def synth_chord_chunk(freqs: list[float], start_sample: int, frames: int, rate: int = 48000, amp: float = 0.25) -> bytes:
    out = bytearray()
    for i in range(frames):
        t = (start_sample + i) / rate
        val = sum(math.sin(2.0 * math.pi * f * t) for f in freqs) / len(freqs)
        # Soft fade-in over first 20ms
        env = min(1.0, (start_sample + i) / (rate * 0.02))
        s = int(max(-1.0, min(1.0, val * amp * env)) * 32767)
        out += struct.pack("<hh", s, s)
    return bytes(out)


def main() -> int:
    is_tty = os.isatty(sys.stdin.fileno())
    old_tty = None
    if is_tty:
        old_tty = termios.tcgetattr(sys.stdin.fileno())
        raw = termios.tcgetattr(sys.stdin.fileno())
        raw[3] &= ~(termios.ECHO | termios.ICANON)
        termios.tcsetattr(sys.stdin.fileno(), termios.TCSANOW, raw)

    try:
        # 1. Probe BEL2 capabilities
        send(bel2.encode_message({"a": "q", "i": 1}))
        reply = read_reply(0.5)
        print(f"BEL2 Probe reply: {reply!r}\r")
        if ";OK" not in reply:
            print("No BEL2 terminal/proxy detected. Run with: ./zig/zig-out/bin/bel2-run python3 examples/bel2_demo.py\r")
            return 1

        # 2. Upload a crisp 80ms 880 Hz chime SFX clip (id=99)
        sfx_frames = int(48000 * 0.08)
        sfx = bytearray()
        for i in range(sfx_frames):
            t = i / 48000.0
            env = math.exp(-t * 35.0)
            s = int(math.sin(2.0 * math.pi * 880.0 * t) * 0.35 * env * 32767)
            sfx += struct.pack("<hh", s, s)
        for chunk in bel2.encode_chunked(
            {"a": "t", "i": 99, "f": "s16le", "r": 48000, "c": 2, "q": 2},
            bytes(sfx),
        ):
            send(chunk)

        # 3. Open playback stream id=10
        send(bel2.encode_open(10, direction="out", fmt="s16le", sample_rate=48000, channels=2))
        print(f"Open stream 10:   {read_reply(0.3)!r}\r")

        # 4. Play 1.6s C-major chord with live stereo pan sweep + subtitles
        send(bel2.encode_subtitle(10, "BEL2 Demo: Stereo C-major chord sweeping L -> R", cue_id=1, pts_us=0, duration_ms=1600, final=True, lang="en", speaker="BEL2"))
        freqs = [261.63, 329.63, 392.00, 523.25]
        frames_per_pkt = 960  # 20ms @ 48 kHz
        total_pkts = 80       # 1.6s
        prebuffer_pkts = 3    # 60ms jitter cushion for zero underruns
        t0 = time.monotonic()
        for seq in range(total_pkts):
            pan = -1.0 + 2.0 * (seq / (total_pkts - 1))
            send(bel2.encode_message({"a": "p", "i": 10, "P": f"{pan:.2f}", "q": 2}))
            pcm = synth_chord_chunk(freqs, seq * frames_per_pkt, frames_per_pkt)
            for chunk in bel2.encode_chunked(
                {"a": "w", "i": 10, "n": seq + 1, "T": seq * 20000, "q": 2},
                pcm,
            ):
                send(chunk)
            if seq == 40:
                send(bel2.encode_message({"a": "u", "i": 99, "g": "0.8", "q": 2}))
                send(bel2.encode_subtitle(10, "Triggered cached one-shot SFX (id=99)!", cue_id=2, pts_us=800000, duration_ms=800, final=True, lang="en", speaker="BEL2"))
            if seq >= prebuffer_pkts:
                target = t0 + (seq - prebuffer_pkts + 1) * 0.020
                rem = target - time.monotonic()
                if rem > 0:
                    time.sleep(rem)

        # 5. Query live hardware DAC clock
        send(bel2.encode_message({"a": "k", "i": 10}))
        print(f"Hardware clock:   {read_reply(0.3)!r}\r")

        time.sleep(0.15)
        send(bel2.encode_subtitle(10, "", cue_id=2, pts_us=0, duration_ms=0, final=True))
        send(bel2.encode_message({"a": "c", "i": 10, "q": 2}))
        print("Done! BEL2 stream closed cleanly.\r")
        return 0
    finally:
        if old_tty is not None:
            termios.tcsetattr(sys.stdin.fileno(), termios.TCSANOW, old_tty)


if __name__ == "__main__":
    raise SystemExit(main())
