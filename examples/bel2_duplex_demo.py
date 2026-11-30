#!/usr/bin/env python3
"""2-Way Full-Duplex BEL2 Voice & VU-Meter Demo.

Run with:
    ./zig/zig-out/bin/bel2-run --allow-mic python3 examples/bel2_duplex_demo.py

Demonstrates:
  1. Capability probe (`a=q`) showing `d=play+capture`, `f=opus+s16le+f32le`, `t=d+s`
  2. Opening a full-duplex 48 kHz Opus voice stream (`d=duplex,E=aec+ns,W=16`)
  3. Receiving live microphone `a=r` Opus packets over stdin with RMS (`L=`) & VAD (`V=`)
  4. Replenishing capture credits (`a=b,W=8`) so PTY stdin never stalls
  5. Live terminal VU meter + clean teardown (`a=c`) turning off the red MIC badge
"""

import os
import select
import sys
import termios
import time

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "reference"))
import bel2


def send(data: bytes) -> None:
    os.write(sys.stdout.fileno(), data)


def main() -> int:
    is_tty = os.isatty(sys.stdin.fileno())
    old_tty = None
    if is_tty:
        old_tty = termios.tcgetattr(sys.stdin.fileno())
        raw = termios.tcgetattr(sys.stdin.fileno())
        raw[3] &= ~(termios.ECHO | termios.ICANON)
        termios.tcsetattr(sys.stdin.fileno(), termios.TCSANOW, raw)

    parser = bel2.Bel2StreamParser()
    try:
        send(bel2.encode_message({"a": "q", "i": 1}))
        fd = sys.stdin.fileno()

        def read_msgs(timeout: float) -> list[bel2.Bel2Message]:
            r, _, _ = select.select([fd], [], [], timeout)
            if not r:
                return []
            data = os.read(fd, 8192)
            return list(parser.feed(data)) if data else []

        caps = read_msgs(0.5)
        if not caps:
            print("No BEL2 reply. Run via: ./zig/zig-out/bin/bel2-run --allow-mic python3 examples/bel2_duplex_demo.py\r")
            return 1
        print(f"Capabilities: {caps[0].keys} ({caps[0].payload.decode('utf-8', errors='replace')})\r")

        # Open full-duplex Opus voice stream (id=20)
        send(bel2.encode_open(
            20, direction="duplex", fmt="opus", sample_rate=48000, channels=1,
            extra={"E": "aec+ns", "W": 16},
        ))
        opened = read_msgs(1.0)
        status = opened[0].payload.decode("utf-8", errors="replace") if opened else "timeout"
        if not opened or not status.startswith("OK"):
            print(f"Open duplex failed: {status}\r")
            return 1
        print(f"Duplex open:  {opened[0].keys} ({status})\r")
        print("Listening for 3.0s (speak into your mic)...\r")

        frames = 0
        total_opus_bytes = 0
        end = time.monotonic() + 3.0
        while time.monotonic() < end:
            for msg in read_msgs(0.05):
                if msg.action == "r":
                    frames += 1
                    total_opus_bytes += len(msg.payload)
                    lvl = int(msg.keys.get("L", "0"))
                    vad = msg.keys.get("V", "0") == "1"
                    bars = "#" * (lvl // 3)
                    tag = "VOICE" if vad else "quiet"
                    print(f"\r  seq={frames:3d}  {len(msg.payload):3d}B opus  [{bars:<33s}] L={lvl:3d} ({tag}) ", end="", flush=True)
                    if frames % 8 == 0:
                        send(bel2.encode_message({"a": "b", "i": 20, "W": 8, "q": 2}))

        send(bel2.encode_message({"a": "c", "i": 20, "q": 2}))
        kbps = (total_opus_bytes * 8 / 3.0) / 1000.0 if frames else 0.0
        print(f"\r\nCaptured {frames} Opus frames ({total_opus_bytes} B total, ~{kbps:.1f} kbps). Mic closed cleanly.\r")
        return 0
    finally:
        if old_tty is not None:
            termios.tcsetattr(sys.stdin.fileno(), termios.TCSANOW, old_tty)


if __name__ == "__main__":
    raise SystemExit(main())
