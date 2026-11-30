"""Reference zero-dependency Python 3 encoder/decoder for Terminal Audio Protocol (ESC _ A)."""
from __future__ import annotations

import base64
from dataclasses import dataclass, field
from typing import Dict, Iterator, List, Optional, Tuple

APC_PREFIX = b"\x1b_A"
ST = b"\x1b\\"
DEFAULT_CHUNK_B64 = 4096
VALID_ACTIONS = frozenset({"q", "o", "w", "r", "s", "t", "u", "p", "x", "k", "b", "c"})
VALID_DIRECTIONS = frozenset({"out", "in", "duplex"})
VALID_FORMATS = frozenset({"s16le", "f32le", "opus"})
VALID_LAYOUTS = frozenset({"mono", "stereo", "quad", "5.1", "7.1", "foa", "discrete"})
LAYOUT_CHANNELS = {"mono": 1, "stereo": 2, "quad": 4, "5.1": 6, "7.1": 8, "foa": 4}
MAX_CAPTURE_CREDITS = 64


@dataclass
class TapMessage:
    keys: Dict[str, str]
    payload: bytes = b""

    @property
    def action(self) -> Optional[str]:
        return self.keys.get("a")

    @property
    def stream_id(self) -> int:
        return int(self.keys.get("i", "0"))

    @property
    def more(self) -> bool:
        return self.keys.get("m") == "1"


def encode_message(keys: Dict[str, object], payload: bytes = b"") -> bytes:
    """Encode a single ESC _ A control+payload APC message."""
    if not keys:
        raise ValueError("TAP message requires at least one control key")
    parts: List[str] = []
    for k, v in keys.items():
        ks = str(k)
        vs = str(v)
        if not ks or not ks.isalnum() or not ks[0].isalpha():
            raise ValueError(f"Invalid TAP key: {ks!r}")
        if any(c in vs for c in (",", ";", "\x1b", "\r", "\n")):
            raise ValueError(f"Invalid characters in TAP value for {ks}: {vs!r}")
        parts.append(f"{ks}={vs}")
    ctrl = ",".join(parts).encode("ascii")
    if payload:
        b64 = base64.b64encode(payload)
        return APC_PREFIX + ctrl + b";" + b64 + ST
    return APC_PREFIX + ctrl + ST


def encode_open(
    stream_id: int,
    direction: str = "out",
    fmt: str = "opus",
    sample_rate: int = 48000,
    channels: int = 2,
    layout: Optional[str] = None,
    latency_ms: int = 40,
    transport: str = "d",
    extra: Optional[Dict[str, object]] = None,
) -> bytes:
    """Encode an a=o open-stream message (supports optional multi-channel c=/y=)."""
    if direction not in VALID_DIRECTIONS:
        raise ValueError(f"Invalid direction: {direction!r}")
    if fmt not in VALID_FORMATS:
        raise ValueError(f"Invalid format: {fmt!r}")
    if not (1 <= channels <= 255):
        raise ValueError(f"Channel count out of range (1..255): {channels}")
    if layout is not None:
        if layout not in VALID_LAYOUTS:
            raise ValueError(f"Invalid layout: {layout!r}")
        expected = LAYOUT_CHANNELS.get(layout)
        if expected is not None and channels != expected:
            raise ValueError(f"Layout {layout!r} requires {expected} channels, got {channels}")
    keys: Dict[str, object] = {
        "a": "o",
        "i": stream_id,
        "d": direction,
        "f": fmt,
        "r": sample_rate,
        "c": channels,
    }
    if layout is not None:
        keys["y"] = layout
    keys["l"] = latency_ms
    if transport != "d":
        keys["t"] = transport
    if extra:
        keys.update(extra)
    return encode_message(keys)


def encode_subtitle(
    stream_id: int,
    text: str,
    cue_id: int = 0,
    pts_us: int = 0,
    duration_ms: int = 0,
    final: bool = True,
    lang: Optional[str] = None,
    speaker: Optional[str] = None,
    quiet: bool = True,
) -> bytes:
    """Encode an a=s UTF-8 timed subtitle / live caption cue (Section 6.8)."""
    keys: Dict[str, object] = {
        "a": "s",
        "i": stream_id,
        "n": cue_id,
        "T": pts_us,
        "D": duration_ms,
        "F": 1 if final else 0,
    }
    if lang:
        keys["l"] = lang
    if speaker:
        keys["k"] = speaker
    if quiet:
        keys["q"] = 2
    return encode_message(keys, text.encode("utf-8") if text else b"")


def encode_chunked(
    keys: Dict[str, object],
    payload: bytes,
    max_b64_chunk: int = DEFAULT_CHUNK_B64,
) -> List[bytes]:
    """Encode a TAP message split into <= max_b64_chunk base64 APC chunks."""
    if max_b64_chunk < 4:
        raise ValueError("max_b64_chunk must be >= 4")
    chunk_cap = (max_b64_chunk // 4) * 4
    b64 = base64.b64encode(payload)
    if len(b64) <= chunk_cap:
        return [encode_message(keys, payload)]

    chunks: List[bytes] = []
    offset = 0
    first = True
    while offset < len(b64):
        piece = b64[offset : offset + chunk_cap]
        offset += len(piece)
        more = 1 if offset < len(b64) else 0
        if first:
            ck = dict(keys)
            ck["m"] = more
            first = False
        else:
            ck = {"m": more}
            if "i" in keys:
                ck["i"] = keys["i"]
        ctrl = ",".join(f"{k}={v}" for k, v in ck.items()).encode("ascii")
        chunks.append(APC_PREFIX + ctrl + b";" + piece + ST)
    return chunks


def decode_message(frame: bytes) -> TapMessage:
    """Decode a single complete ESC _ A ... ESC \\ APC message."""
    if not (frame.startswith(APC_PREFIX) and frame.endswith(ST)):
        raise ValueError("Missing ESC _ A ... ESC \\ envelope")
    body = frame[len(APC_PREFIX) : -len(ST)]
    if b";" in body:
        ctrl_b, payload_b = body.split(b";", 1)
    else:
        ctrl_b, payload_b = body, b""
    ctrl_s = ctrl_b.decode("ascii")
    if not ctrl_s:
        raise ValueError("Empty control section")
    keys: Dict[str, str] = {}
    for pair in ctrl_s.split(","):
        if "=" not in pair:
            raise ValueError(f"Malformed control pair: {pair!r}")
        k, v = pair.split("=", 1)
        if not k or not v:
            raise ValueError(f"Empty key or value in {pair!r}")
        keys[k] = v

    # Control replies carry plain text payload (e.g. "OK" or "EPERM:denied")
    # when neither action `a=` nor chunk marker `m=` is present.
    if payload_b and ("a" in keys or "m" in keys):
        pad = (-len(payload_b)) % 4
        payload = base64.b64decode(payload_b + (b"=" * pad), validate=True)
    else:
        payload = payload_b
    return TapMessage(keys=keys, payload=payload)


class TapStreamParser:
    """Incremental byte-stream parser extracting ESC _ A messages and reassembling m=1 chunks."""

    def __init__(self) -> None:
        self._buf = bytearray()
        self._pending: Dict[int, Tuple[Dict[str, str], bytearray]] = {}

    def feed(self, data: bytes) -> Iterator[TapMessage]:
        self._buf.extend(data)
        while True:
            start = self._buf.find(APC_PREFIX)
            if start < 0:
                # Keep trailing 2 bytes in case ESC _ splits across reads
                if len(self._buf) > 2:
                    del self._buf[:-2]
                return
            if start > 0:
                del self._buf[:start]
            end = self._buf.find(ST, len(APC_PREFIX))
            if end < 0:
                return
            raw = bytes(self._buf[: end + len(ST)])
            del self._buf[: end + len(ST)]
            msg = decode_message(raw)
            sid = msg.stream_id
            if sid in self._pending:
                orig_keys, acc = self._pending[sid]
                acc.extend(msg.payload)
                if not msg.more:
                    del self._pending[sid]
                    final_keys = dict(orig_keys)
                    final_keys.pop("m", None)
                    yield TapMessage(keys=final_keys, payload=bytes(acc))
            elif msg.more:
                self._pending[sid] = (dict(msg.keys), bytearray(msg.payload))
            else:
                yield msg


@dataclass
class CaptureFlowControl:
    """Reference credit-window tracker for Terminal -> Client capture (Section 7.2)."""

    credits: int = 16
    max_credits: int = MAX_CAPTURE_CREDITS
    dropped: int = 0
    sent: int = 0

    def try_emit(self) -> bool:
        if self.credits <= 0:
            self.dropped += 1
            return False
        self.credits -= 1
        self.sent += 1
        return True

    def replenish(self, add_frames: int) -> int:
        if add_frames < 0:
            raise ValueError("Credit replenishment must be non-negative")
        self.credits = min(self.max_credits, self.credits + add_frames)
        return self.credits
