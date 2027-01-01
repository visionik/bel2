#!/usr/bin/env python3
"""
bel2-tui: TUI music player for Vestty's BEL2 Spatial Audio (ESC _ A)
and Kitty Graphics (ESC _ G) album art, dBFS meters, and 2D spatial radar.

Usage:
    bel2-tui [playlist.m3u8] [--51 | --71 | --stereo] [--ascii]
    (defaults to ~/rock-blues-pop-51.m3u8)
"""
import base64
from collections import deque
import curses
import hashlib
import json
import math
import os
import random
import re
import select
import signal
import subprocess
import sys
import termios
import threading
import time
import urllib.parse
import urllib.request
import zlib


STREAM_ID = 77
KITTY_ART_ID = 7701
KITTY_VIZ_ID = 7702
CONFIG_PATH = os.path.expanduser("~/.config/bel2-tui.json")

VIZ_W = 240
VIZ_H = 264

EQ_PRESETS = [
    ("Flat", (0, 0, 0)),
    ("Bass+", (5, 0, 1)),
    ("Vocal", (-1, 4, 2)),
    ("Rock", (4, -1, 4)),
    ("Warm", (3, 1, -3)),
]

# Output format / sample-rate / DSD conversion profiles (cycle live with 'o')
OUTPUT_PROFILES = [
    ("Opus 48k", []),
    ("SHM f32 96k", ["--rate", "96000", "--fmt", "f32le", "--dsd-out", "pcm"]),
    ("SHM f32 176.4k", ["--rate", "176400", "--fmt", "f32le", "--dsd-out", "pcm"]),
    ("SHM f32 192k", ["--rate", "192000", "--fmt", "f32le", "--dsd-out", "pcm"]),
    ("SHM s24 192k", ["--rate", "192000", "--fmt", "s24le", "--dsd-out", "pcm"]),
    ("SHM f32 352.8k", ["--rate", "352800", "--fmt", "f32le", "--dsd-out", "pcm"]),
    ("DoP 176.4k", ["--dsd-out", "dop"]),
]

# Crisp 3x5 pixel bitmap font for GPU canvas labels
FONT_3X5 = {
    "0": ("111", "101", "101", "101", "111"),
    "1": ("010", "110", "010", "010", "111"),
    "2": ("111", "001", "111", "100", "111"),
    "3": ("111", "001", "111", "001", "111"),
    "4": ("101", "101", "111", "001", "001"),
    "5": ("111", "100", "111", "001", "111"),
    "6": ("111", "100", "111", "101", "111"),
    "7": ("111", "001", "010", "010", "010"),
    "8": ("111", "101", "111", "101", "111"),
    "9": ("111", "101", "111", "001", "111"),
    "A": ("010", "101", "111", "101", "101"),
    "B": ("110", "101", "110", "101", "110"),
    "C": ("111", "100", "100", "100", "111"),
    "D": ("110", "101", "101", "101", "110"),
    "E": ("111", "100", "110", "100", "111"),
    "F": ("111", "100", "110", "100", "100"),
    "K": ("101", "101", "110", "101", "101"),
    "L": ("100", "100", "100", "100", "111"),
    "R": ("110", "101", "110", "101", "101"),
    "S": ("111", "100", "111", "001", "111"),
    "-": ("000", "000", "111", "000", "000"),
    " ": ("000", "000", "000", "000", "000"),
}


def parse_m3u8(path: str):
    tracks = []
    if not os.path.exists(path):
        return tracks
    pending_title = None
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for raw in f:
            line = raw.strip()
            if not line:
                continue
            if line.startswith("#EXTINF:"):
                comma = line.find(",")
                if comma >= 0 and comma + 1 < len(line):
                    pending_title = line[comma + 1 :].strip()
                continue
            if line.startswith("#"):
                continue
            title = pending_title if pending_title else os.path.basename(line)
            tracks.append({"src": line, "title": title})
            pending_title = None
    return tracks


def parse_sacd_iso_tracks(iso_path: str, prefer_mc: bool = True):
    """Parse ScarletBook Master TOC + Area TOC + SACDTRL1 (+ SACDTTxt titles) from an SACD .iso."""
    tracks = []
    if not os.path.exists(iso_path):
        return tracks
    try:
        with open(iso_path, "rb") as f:
            sec_size = 0
            pay_off = 0
            mt = b""
            for sz, off in ((2048, 0), (2064, 12)):
                f.seek(510 * sz)
                buf = f.read(sz)
                if len(buf) == sz and buf[off : off + 8] == b"SACDMTOC":
                    sec_size, pay_off, mt = sz, off, buf
                    break
            if sec_size == 0:
                return tracks
            two_lsn = int.from_bytes(mt[pay_off + 64 : pay_off + 68], "big")
            mc_lsn = int.from_bytes(mt[pay_off + 72 : pay_off + 76], "big")
            area_order = [("mc", mc_lsn), ("stereo", two_lsn)] if prefer_mc else [("stereo", two_lsn), ("mc", mc_lsn)]
            valid_areas = [(code, lsn) for code, lsn in area_order if lsn > 0]
            if not valid_areas:
                return tracks
            dual_area = (two_lsn > 0 and mc_lsn > 0)
            base_name = os.path.splitext(os.path.basename(iso_path))[0]
            for area_code, area_lsn in valid_areas:
                f.seek(area_lsn * sec_size)
                at = f.read(sec_size)
                if len(at) < sec_size:
                    continue
                is_mc = at[pay_off : pay_off + 8] == b"MULCHTOC"
                if not is_mc and at[pay_off : pay_off + 8] != b"TWOCHTOC":
                    continue
                ch = at[pay_off + 32]
                if ch < 2:
                    ch = 6 if is_mc else 2
                area_tag = f"{'5.1' if ch >= 6 else ('5.0' if ch == 5 else '2.0')} SACD"
                tr_count = min(99, at[pay_off + 69])
                toc_sz = min(64, int.from_bytes(at[pay_off + 10 : pay_off + 12], "big"))
                # Optional SACDTTxt track titles (search inside area TOC)
                titles = {}
                for delta in range(2, max(10, toc_sz)):
                    f.seek((area_lsn + delta) * sec_size)
                    tx = f.read(sec_size)
                    if len(tx) == sec_size and tx[pay_off : pay_off + 8] == b"SACDTTxt":
                        f.seek((area_lsn + delta) * sec_size)
                        pool_raw = b"".join(f.read(sec_size)[pay_off:] for _ in range(4))
                        for ti in range(tr_count):
                            p_off = int.from_bytes(tx[pay_off + 8 + ti * 2 : pay_off + 10 + ti * 2], "big")
                            if 8 <= p_off < len(pool_raw) - 4:
                                chunk = pool_raw[p_off : p_off + 96]
                                start_i = 0
                                while start_i < len(chunk) and (chunk[start_i] < 32 or chunk[start_i] > 126):
                                    start_i += 1
                                raw_s = chunk[start_i:].split(b"\x00", 1)[0]
                                name = raw_s.decode("latin-1", errors="replace").strip()
                                if len(name) >= 2:
                                    titles[ti + 1] = name
                        break
                # Read SACDTRL2 at area_lsn + 2 for exact MM:SS track durations (present on 100% of ScarletBook discs)
                f.seek((area_lsn + 2) * sec_size)
                trl2 = f.read(sec_size)
                has_trl2 = (len(trl2) == sec_size and trl2[pay_off : pay_off + 8] == b"SACDTRL2")
                len_off = pay_off + 8 + 255 * 4
                alb_key = f"{iso_path}::{area_code}"
                for ti in range(max(1, tr_count)):
                    dur_str = ""
                    if has_trl2 and len_off + (ti + 1) * 4 <= sec_size:
                        lm = trl2[len_off + ti * 4]
                        ls = trl2[len_off + ti * 4 + 1]
                        if lm > 0 or ls > 0:
                            dur_str = f" ({lm:d}:{ls:02d})"
                    t_title = titles.get(ti + 1, f"Track {ti + 1:02d}")
                    tracks.append({
                        "src": iso_path,
                        "title": f"[{area_tag}] {base_name} - {t_title}{dur_str}",
                        "album": base_name,
                        "album_key": alb_key,
                        "area_tag": area_tag,
                        "sacd_area": area_code,
                        "dual_area": dual_area,
                        "sacd_track": ti + 1,
                    })
    except Exception:
        pass
    return tracks


def scan_sacd_directory(dir_path: str, prefer_mc: bool = True):
    tracks = []
    for root, _, files in os.walk(dir_path):
        for fn in sorted(files):
            if fn.lower().endswith(".iso"):
                tracks.extend(parse_sacd_iso_tracks(os.path.join(root, fn), prefer_mc=prefer_mc))
    return tracks


def extract_yt_id(url: str):
    m = re.search(r"(?:v=|youtu\.be/)([A-Za-z0-9_-]{11})", url)
    return m.group(1) if m else None


def rms_to_dbfs(rms: float) -> float:
    if rms <= 1e-6:
        return -60.0
    db = 20.0 * math.log10(rms)
    return max(-60.0, min(0.0, db))


def dbfs_to_norm(db: float) -> float:
    return max(0.0, min(1.0, (db + 60.0) / 60.0))


def detect_kitty_graphics() -> bool:
    term_prog = os.environ.get("TERM_PROGRAM", "").lower()
    if term_prog in ("vestty", "ghostty", "wezterm") or os.environ.get("KITTY_WINDOW_ID"):
        return True
    # Active 120ms Kitty graphics probe on /dev/tty
    try:
        fd = os.open("/dev/tty", os.O_RDWR | os.O_NONBLOCK)
    except OSError:
        return False
    old = None
    try:
        old = termios.tcgetattr(fd)
        raw = list(old)
        raw[3] = raw[3] & ~(termios.ICANON | termios.ECHO)
        termios.tcsetattr(fd, termios.TCSANOW, raw)
        os.write(fd, b"\x1b_Gi=31,s=1,v=1,a=q,t=d,f=24;AAAA\x1b\\")
        deadline = time.monotonic() + 0.12
        resp = b""
        while time.monotonic() < deadline:
            r, _, _ = select.select([fd], [], [], 0.03)
            if not r:
                continue
            try:
                chunk = os.read(fd, 256)
                if not chunk:
                    break
                resp += chunk
                if b"\x1b_G" in resp and b"OK" in resp:
                    return True
            except BlockingIOError:
                pass
    except Exception:
        pass
    finally:
        if old is not None:
            try:
                termios.tcsetattr(fd, termios.TCSANOW, old)
            except Exception:
                pass
        try:
            os.close(fd)
        except Exception:
            pass
    return False


class KittyVizRenderer:
    """Fast pure-Python RGB24 zlib-compressed Kitty Graphics meter + 2D radar renderer."""

    def __init__(self, w: int = VIZ_W, h: int = VIZ_H):
        self.w = w
        self.h = h
        self.bar_x0 = 26
        self.bar_w = w - 34
        self.meter_h = 84
        self.eq_top = 88
        self.eq_h = 62
        self.radar_top = 154
        self.radar_cx = w // 2
        self.radar_cy = self.radar_top + (h - self.radar_top) // 2
        self.radar_r = min(w // 2 - 22, (h - self.radar_top) // 2 - 10)
        self.trail = deque(maxlen=8)
        self._bg_by_mode = {}
        self._grad_row = self._build_gradient_row(self.bar_w)
        self._eq_grad_col = self._build_eq_gradient_col(self.eq_h - 12)

    def _draw_text(self, buf: bytearray, x: int, y: int, text: str, col):
        r, g, b = col
        cx = x
        for ch in text.upper():
            glyph = FONT_3X5.get(ch)
            if glyph:
                for gy, row in enumerate(glyph):
                    for gx, bit in enumerate(row):
                        if bit == "1":
                            self._set_px(buf, cx + gx, y + gy, r, g, b)
            cx += 4

    def _set_px(self, buf: bytearray, x: int, y: int, r: int, g: int, b: int):
        if 0 <= x < self.w and 0 <= y < self.h:
            o = (y * self.w + x) * 3
            buf[o] = r
            buf[o + 1] = g
            buf[o + 2] = b

    def _blend_px(self, buf: bytearray, x: int, y: int, r: int, g: int, b: int, a: float):
        if 0 <= x < self.w and 0 <= y < self.h:
            o = (y * self.w + x) * 3
            ia = 1.0 - a
            buf[o] = min(255, int(buf[o] * ia + r * a))
            buf[o + 1] = min(255, int(buf[o + 1] * ia + g * a))
            buf[o + 2] = min(255, int(buf[o + 2] * ia + b * a))

    def _draw_circle_outline(self, buf: bytearray, cx: int, cy: int, rad: int, col):
        r, g, b = col
        steps = max(48, rad * 6)
        for i in range(steps):
            ang = (2.0 * math.pi * i) / steps
            px = int(round(cx + math.cos(ang) * rad))
            py = int(round(cy + math.sin(ang) * rad))
            self._set_px(buf, px, py, r, g, b)

    def _draw_glow_disc(self, buf: bytearray, cx: int, cy: int, rad: int, col, intensity: float):
        if intensity <= 0.02:
            return
        r, g, b = col
        rr = rad * rad
        for dy in range(-rad, rad + 1):
            py = cy + dy
            if py < 0 or py >= self.h:
                continue
            for dx in range(-rad, rad + 1):
                d2 = dx * dx + dy * dy
                if d2 <= rr:
                    px = cx + dx
                    if 0 <= px < self.w:
                        fall = (1.0 - math.sqrt(d2) / (rad + 0.5)) * intensity
                        self._blend_px(buf, px, py, r, g, b, min(1.0, fall))

    def _build_gradient_row(self, bw: int) -> bytes:
        row = bytearray(bw * 3)
        for x in range(bw):
            t = x / max(1, bw - 1)
            if t < 0.72:
                # Emerald green to lime
                u = t / 0.72
                r = int(28 + u * 80)
                g = int(205 + u * 35)
                b = int(115 - u * 45)
            elif t < 0.90:
                # Amber yellow
                u = (t - 0.72) / 0.18
                r = int(108 + u * 140)
                g = int(240 - u * 45)
                b = int(70 - u * 40)
            else:
                # Bright red
                u = (t - 0.90) / 0.10
                r = 250
                g = int(195 - u * 145)
                b = int(30 + u * 20)
            o = x * 3
            row[o] = r
            row[o + 1] = g
            row[o + 2] = b
        return bytes(row)

    def _build_eq_gradient_col(self, eh: int):
        # Bottom (0) = cyan/emerald, mid = lime/amber, top (eh-1) = coral red
        cols = []
        for y in range(eh):
            t = y / max(1, eh - 1)
            if t < 0.55:
                u = t / 0.55
                cols.append((int(30 + u * 60), int(210 + u * 30), int(225 - u * 115)))
            elif t < 0.82:
                u = (t - 0.55) / 0.27
                cols.append((int(90 + u * 155), int(240 - u * 45), int(110 - u * 75)))
            else:
                u = (t - 0.82) / 0.18
                cols.append((252, int(195 - u * 135), int(35 + u * 30)))
        return cols

    def _build_background(self, mode_flag: str) -> bytes:
        # Clean dark slate canvas (#11151E) with neutral border
        bg = bytearray(self.w * self.h * 3)
        for i in range(0, len(bg), 3):
            bg[i] = 17
            bg[i + 1] = 21
            bg[i + 2] = 30

        # Subtle neutral outer border and section dividers
        for x in range(self.w):
            self._set_px(bg, x, 0, 46, 56, 74)
            self._set_px(bg, x, self.h - 1, 46, 56, 74)
            self._set_px(bg, x, self.meter_h, 38, 46, 62)
            self._set_px(bg, x, self.radar_top - 2, 38, 46, 62)
        for y in range(self.h):
            self._set_px(bg, 0, y, 46, 56, 74)
            self._set_px(bg, self.w - 1, y, 46, 56, 74)

        # Horizontal EQ gridlines + frequency labels along bottom of EQ section
        for frac in (0.25, 0.50, 0.75):
            gy = self.eq_top + int(round((self.eq_h - 12) * frac))
            for x in range(10, self.w - 10, 2):
                self._set_px(bg, x, gy, 30, 38, 52)
        eq_lbl_y = self.eq_top + self.eq_h - 7
        for lx, ltxt in ((12, "60"), (58, "250"), (114, "1K"), (164, "4K"), (214, "16K")):
            self._draw_text(bg, lx, eq_lbl_y, ltxt, (120, 138, 166))

        # Vertical dBFS gridlines (-48, -36, -24, -12, -6, 0 dB) + dB scale labels
        bar_x0 = self.bar_x0
        bar_w = self.bar_w
        for db_mark in (-48, -36, -24, -12, -6, 0):
            gx = bar_x0 + int(round(dbfs_to_norm(db_mark) * (bar_w - 1)))
            col = (72, 42, 48) if db_mark >= -6 else ((60, 56, 40) if db_mark == -12 else (30, 38, 52))
            for y in range(4, self.meter_h - 9):
                self._set_px(bg, gx, y, col[0], col[1], col[2])
        for db_mark, txt in ((-60, "-60"), (-36, "-36"), (-12, "-12"), (0, "0")):
            gx = bar_x0 + int(round(dbfs_to_norm(db_mark) * (bar_w - 1)))
            tx = max(bar_x0, min(self.w - 14, gx - (len(txt) * 2)))
            self._draw_text(bg, tx, self.meter_h - 7, txt, (120, 138, 166))

        # Per-channel pixel labels along left margin
        if mode_flag == "--stereo":
            ch_lbls = ["L", "R"]
        elif mode_flag == "--71":
            ch_lbls = ["FL", "FR", "FC", "LFE", "BL", "BR", "SL", "SR"]
        else:
            ch_lbls = ["FL", "FR", "FC", "LFE", "BL", "BR"]
        slot_h = max(7, (self.meter_h - 14) // len(ch_lbls))
        for ri, tag in enumerate(ch_lbls):
            ly = 5 + ri * slot_h + max(0, (slot_h - 7) // 2)
            self._draw_text(bg, 6, ly, tag, (162, 182, 210))

        # Radar concentric circles + crosshairs + speaker labels
        cx, cy, rr = self.radar_cx, self.radar_cy, self.radar_r
        self._draw_circle_outline(bg, cx, cy, rr, (52, 66, 88))
        self._draw_circle_outline(bg, cx, cy, int(rr * 0.66), (34, 44, 62))
        self._draw_circle_outline(bg, cx, cy, int(rr * 0.33), (28, 36, 52))
        for dx in range(-rr, rr + 1):
            if dx % 2 == 0:
                self._set_px(bg, cx + dx, cy, 34, 44, 62)
        for dy in range(-rr, rr + 1):
            if dy % 2 == 0:
                self._set_px(bg, cx, cy + dy, 34, 44, 62)

        # Speaker tag labels around radar perimeter
        if mode_flag == "--stereo":
            rad_tags = [("FL", -35.0), ("FR", 35.0)]
        elif mode_flag == "--71":
            rad_tags = [("FL", -30.0), ("FC", 0.0), ("FR", 30.0), ("SL", -90.0), ("SR", 90.0), ("BL", -135.0), ("BR", 135.0)]
        else:
            rad_tags = [("FL", -30.0), ("FC", 0.0), ("FR", 30.0), ("BL", -115.0), ("BR", 115.0)]
        for tag, deg in rad_tags:
            ang = math.radians(deg)
            lx = int(round(cx + math.sin(ang) * (rr + 11))) - len(tag) * 2
            ly = int(round(cy - math.cos(ang) * (rr + 8))) - 2
            lx = max(3, min(self.w - len(tag) * 4 - 2, lx))
            ly = max(self.radar_top + 2, min(self.h - 7, ly))
            self._draw_text(bg, lx, ly, tag, (145, 165, 195))

        # Listener head marker at center
        self._draw_circle_outline(bg, cx, cy, 5, (140, 165, 200))
        self._set_px(bg, cx, cy - 6, 175, 205, 240)
        return bytes(bg)

    def render_zlib_b64(self, db_disp, peak_db, clipped, eq_disp, eq_peak, mode_flag: str, cx_norm: float, cy_norm: float, active_energy: float, ch_mask: int = 0x3FF) -> str:
        bg_bytes = self._bg_by_mode.get(mode_flag)
        if bg_bytes is None:
            bg_bytes = self._build_background(mode_flag)
            self._bg_by_mode[mode_flag] = bg_bytes
        buf = bytearray(bg_bytes)
        bar_x0 = self.bar_x0
        bar_w = self.bar_w

        if mode_flag == "--stereo":
            ch_indices = [0, 1]
        elif mode_flag == "--71":
            ch_indices = [0, 1, 2, 3, 4, 5, 6, 7]
        else:
            ch_indices = [0, 1, 2, 3, 4, 5]

        n_ch = len(ch_indices)
        slot_h = max(7, (self.meter_h - 14) // n_ch)
        bar_h = max(4, slot_h - 3)
        track_row = bytes([26, 32, 44]) * bar_w

        for row_i, ci in enumerate(ch_indices):
            y0 = 5 + row_i * slot_h
            ch_on = bool((ch_mask >> ci) & 1)
            norm = dbfs_to_norm(db_disp[ci]) if ch_on else 0.0
            pk_norm = dbfs_to_norm(peak_db[ci]) if ch_on else 0.0
            fill_w = int(round(norm * bar_w))
            pk_x = bar_x0 + int(round(pk_norm * (bar_w - 1)))
            row_track = track_row if ch_on else (bytes([36, 18, 24]) * bar_w)

            for dy in range(bar_h):
                py = y0 + dy
                if py >= self.meter_h - 9:
                    break
                o = (py * self.w + bar_x0) * 3
                buf[o : o + bar_w * 3] = row_track
                if fill_w > 0:
                    buf[o : o + fill_w * 3] = self._grad_row[: fill_w * 3]
                if pk_norm > 0.02 and bar_x0 <= pk_x < bar_x0 + bar_w:
                    po = (py * self.w + pk_x) * 3
                    buf[po] = 240
                    buf[po + 1] = 246
                    buf[po + 2] = 255
                if clipped[ci] and ch_on:
                    co = (py * self.w + bar_x0 + bar_w - 3) * 3
                    buf[co : co + 9] = b"\xff\x38\x48" * 3

        # 16-Band Spectrum / EQ Analyzer
        eq_max_h = self.eq_h - 12
        eq_base_y = self.eq_top + self.eq_h - 10
        band_slot = (self.w - 20) // 16
        band_w = max(5, band_slot - 3)
        eq_x0 = 10 + ((self.w - 20) - band_slot * 16) // 2
        for bi in range(16):
            bx = eq_x0 + bi * band_slot
            bh = int(round(max(0.0, min(1.0, eq_disp[bi])) * eq_max_h))
            pk_h = int(round(max(0.0, min(1.0, eq_peak[bi])) * eq_max_h))
            for dy in range(bh):
                py = eq_base_y - dy
                r, g, b = self._eq_grad_col[min(dy, len(self._eq_grad_col) - 1)]
                row_b = bytes([r, g, b]) * band_w
                o = (py * self.w + bx) * 3
                buf[o : o + band_w * 3] = row_b
            if pk_h > 1:
                py = max(self.eq_top + 1, eq_base_y - pk_h)
                o = (py * self.w + bx) * 3
                buf[o : o + band_w * 3] = b"\xee\xf5\xff" * band_w

        # Radar: LFE pulsing ring around center
        cx, cy, rr = self.radar_cx, self.radar_cy, self.radar_r
        if mode_flag in ("--51", "--71"):
            lfe_n = dbfs_to_norm(db_disp[3])
            if lfe_n > 0.05:
                sub_r = max(7, int(round(7 + lfe_n * (rr * 0.42))))
                self._draw_circle_outline(buf, cx, cy, sub_r, (95, 110, 245))
                if sub_r > 8:
                    self._draw_circle_outline(buf, cx, cy, sub_r - 1, (55, 70, 175))

        # Speaker positions (ITU-R BS.775 angles, 0 deg = top/front, +deg = clockwise)
        if mode_flag == "--stereo":
            spks = [(0, -35.0), (1, 35.0)]
        elif mode_flag == "--71":
            spks = [
                (0, -30.0), (2, 0.0), (1, 30.0),
                (6, -90.0), (7, 90.0),
                (4, -135.0), (5, 135.0),
            ]
        else:
            spks = [
                (0, -30.0), (2, 0.0), (1, 30.0),
                (4, -115.0), (5, 115.0),
            ]

        for ci, deg in spks:
            rad_ang = math.radians(deg)
            sx = int(round(cx + math.sin(rad_ang) * rr))
            sy = int(round(cy - math.cos(rad_ang) * rr))
            lvl = dbfs_to_norm(db_disp[ci])
            if db_disp[ci] >= -3.0:
                col = (255, 72, 82)
            elif db_disp[ci] >= -12.0:
                col = (250, 200, 52)
            else:
                col = (52, 224, 142)
            # Base speaker node + level-scaled halo
            self._draw_glow_disc(buf, sx, sy, 3, (90, 110, 135), 0.7)
            if lvl > 0.05:
                self._draw_glow_disc(buf, sx, sy, int(4 + lvl * 10), col, 0.35 + lvl * 0.65)

        # Sound-stage energy centroid orb + fading trail
        if active_energy > 0.02:
            px = int(round(cx + cx_norm * (rr * 0.80)))
            py = int(round(cy + cy_norm * (rr * 0.80)))
            self.trail.append((px, py))
            tlen = len(self.trail)
            for ti, (tx, ty) in enumerate(self.trail):
                alpha = ((ti + 1) / max(1, tlen)) * 0.75
                rad = 2 if ti < tlen - 1 else 5
                self._draw_glow_disc(buf, tx, ty, rad, (56, 225, 255), alpha)
            self._draw_glow_disc(buf, px, py, 2, (240, 252, 255), 1.0)
        elif self.trail:
            self.trail.popleft()

        zbytes = zlib.compress(buf, level=1)
        return base64.b64encode(zbytes).decode("ascii")


class Bel2TuiPlayer:
    def __init__(self, tracks, mode_flag=None, playlist_name="playlist.m3u8", force_ascii=False, mc_only=False, extra_play_args=None):
        self.all_tracks = list(tracks)
        self.mc_only = mc_only
        self.extra_play_args = list(extra_play_args) if extra_play_args else []
        self.tracks = list(tracks)
        self.albums = []  # list of {"album", "area_tag", "src", "count", "tracks"}
        self.view_mode = "tracks"  # "albums" or "tracks"
        self.selected_album = None  # when drilling into a single album from Albums view
        self.album_cursor = 0
        self.album_scroll = 0
        self.playlist_name = playlist_name

        # Load persisted user preferences from ~/.config/bel2-tui.json
        cfg = self._load_config()
        self.mode_flag = mode_flag if mode_flag else cfg.get("mode_flag", "--51")
        if self.mode_flag not in ("--51", "--71", "--stereo"):
            self.mode_flag = "--51"
        self.gain = float(cfg.get("gain", 0.90))
        self.gain = max(0.0, min(1.0, self.gain))
        self.has_saved_sync = "sync_delay_ms" in cfg
        default_sync = 460 if self.mode_flag in ("--51", "--71") else 360
        self.sync_delay_ms = int(cfg.get("sync_delay_ms", default_sync))
        self.sync_delay_ms = max(0, min(1500, self.sync_delay_ms))
        self.eq_idx = int(cfg.get("eq_idx", 0)) % len(EQ_PRESETS)
        self.out_idx = int(cfg.get("out_idx", 0)) % len(OUTPUT_PROFILES)
        self.sticky_peaks = bool(cfg.get("sticky_peaks", True))

        self.kitty_avail = (not force_ascii) and detect_kitty_graphics()
        self.use_kitty_viz = self.kitty_avail and bool(cfg.get("kitty_viz", True))
        self.viz_renderer = KittyVizRenderer() if self.kitty_avail else None

        self.cursor = 0
        self.scroll = 0
        self.playing_idx = -1
        self.paused = False
        self.muted = False
        self.ch_mask = 0x03FF  # 10-bit channel enable mask (keys 1..9, 0)
        self.repeat_one = False
        self.search_mode = False
        self.search_query = ""

        self.proc = None
        self.proc_lock = threading.Lock()
        self.tty_lock = threading.Lock()
        self.tty_fd = os.open("/dev/tty", os.O_WRONLY)
        self.stop_all = False
        self.play_gen = 0

        self.status_msg = "Press Enter to play any track"
        self.src_info = ""
        self.wire_kbps = 0.0
        self.elapsed_sec = 0.0
        self.track_start_t = 0.0
        self.rms = [0.0] * 8  # FL, FR, FC, LFE, BL, BR, SL, SR
        self.eq_raw = [0.0] * 16
        self.eq_disp = [0.0] * 16
        self.eq_peak = [0.0] * 16
        self.eq_peak_ts = [0.0] * 16
        self.meter_queue = deque()  # (monotonic_ts, [8 rms values], [16 eq values])
        self.db_disp = [-60.0] * 8
        self.peak_db = [-60.0] * 8
        self.peak_ts = [0.0] * 8
        self.clipped = [False] * 8
        self.centroid_x = 0.0
        self.centroid_y = 0.0

        # BEL2 a=k clock & output device telemetry
        self.dac_buf_ms = -1
        self.dac_lat_ms = -1
        self.hw_rate_hz = 0
        self.hw_route = ""
        self.hw_dev_name = ""
        self.last_clock_q = 0.0
        self.clock_synced_for_gen = -1
        self.force_clock_sync = False

        self.art_png_b64 = None
        self.art_drawn_gen = -1
        self.last_viz_draw_t = 0.0

        self.bel2_bin = os.path.expanduser("~/.local/bin/bel2-play")
        if not os.path.exists(self.bel2_bin):
            self.bel2_bin = "bel2-play"
        self.apply_filter()
        # Default to Albums view when browsing a multi-album SACD directory
        if len(self.albums) > 1:
            self.view_mode = "albums"

    def _load_config(self):
        try:
            with open(CONFIG_PATH, "r", encoding="utf-8") as f:
                data = json.load(f)
                return data if isinstance(data, dict) else {}
        except Exception:
            return {}

    def save_config(self):
        try:
            os.makedirs(os.path.dirname(CONFIG_PATH), exist_ok=True)
            data = {
                "sync_delay_ms": self.sync_delay_ms,
                "gain": round(self.gain, 2),
                "mode_flag": self.mode_flag,
                "kitty_viz": self.use_kitty_viz,
                "eq_idx": self.eq_idx,
                "out_idx": self.out_idx,
                "sticky_peaks": self.sticky_peaks,
            }
            tmp = CONFIG_PATH + ".tmp"
            with open(tmp, "w", encoding="utf-8") as f:
                json.dump(data, f, indent=2)
            os.replace(tmp, CONFIG_PATH)
        except Exception:
            pass

    def write_tty_raw(self, data: bytes):
        if not data:
            return
        with self.tty_lock:
            mv = memoryview(data)
            off = 0
            while off < len(mv):
                try:
                    n = os.write(self.tty_fd, mv[off:])
                    if n <= 0:
                        break
                    off += n
                except OSError:
                    break

    def send_bel2_ctrl(self):
        seq = f"\x1b_Aa=p,i={STREAM_ID},g={self.gain:.2f},m={1 if self.muted else 0},p={1 if self.paused else 0},q=2\x1b\\"
        self.write_tty_raw(seq.encode("ascii"))

    def query_bel2_clock(self):
        self.last_clock_q = time.monotonic()
        self.write_tty_raw(f"\x1b_Aa=k,i={STREAM_ID}\x1b\\".encode("ascii"))

    def clear_kitty_img(self, img_id: int):
        self.write_tty_raw(f"\x1b_Ga=d,d=I,i={img_id},q=2\x1b\\".encode("ascii"))

    def draw_kitty_art(self, row: int, col: int, cols: int, rows: int, b64_png: str):
        if not b64_png or cols < 4 or rows < 2:
            return
        chunks = [f"\x1b7\x1b[{row + 1};{col + 1}H"]
        chunk_sz = 4096
        for off in range(0, len(b64_png), chunk_sz):
            part = b64_png[off : off + chunk_sz]
            more = 1 if (off + chunk_sz) < len(b64_png) else 0
            if off == 0:
                chunks.append(f"\x1b_Ga=T,f=100,i={KITTY_ART_ID},p=1,c={cols},r={rows},C=1,q=2,m={more};{part}\x1b\\")
            else:
                chunks.append(f"\x1b_Gm={more};{part}\x1b\\")
        chunks.append("\x1b8")
        self.write_tty_raw("".join(chunks).encode("ascii"))

    def draw_kitty_viz(self, row: int, col: int, cols: int, rows: int, b64_zlib_rgb: str):
        if not b64_zlib_rgb or cols < 8 or rows < 6:
            return
        chunks = [f"\x1b7\x1b[{row + 1};{col + 1}H"]
        chunk_sz = 4096
        for off in range(0, len(b64_zlib_rgb), chunk_sz):
            part = b64_zlib_rgb[off : off + chunk_sz]
            more = 1 if (off + chunk_sz) < len(b64_zlib_rgb) else 0
            if off == 0:
                chunks.append(
                    f"\x1b_Ga=T,f=24,s={VIZ_W},v={VIZ_H},o=z,i={KITTY_VIZ_ID},p=1,c={cols},r={rows},C=1,q=2,m={more};{part}\x1b\\"
                )
            else:
                chunks.append(f"\x1b_Gm={more};{part}\x1b\\")
        chunks.append("\x1b8")
        self.write_tty_raw("".join(chunks).encode("ascii"))

    def fetch_art_async(self, item: dict, gen: int):
        url = item["src"]
        vid = extract_yt_id(url)
        img_bytes = None
        cache_dir = os.path.expanduser("~/.cache/bel2-tui/art")
        cache_key = hashlib.sha1((item.get("album") or url).encode("utf-8", "replace")).hexdigest()[:16]
        cache_png = os.path.join(cache_dir, f"{cache_key}.png")

        try:
            if os.path.exists(cache_png) and os.path.getsize(cache_png) > 100:
                with open(cache_png, "rb") as cf:
                    png = cf.read()
                if self.play_gen == gen:
                    self.art_png_b64 = base64.b64encode(png).decode("ascii")
                    self.art_drawn_gen = -1
                return

            if vid:
                img_url = f"https://i.ytimg.com/vi/{vid}/hqdefault.jpg"
                req = urllib.request.Request(img_url, headers={"User-Agent": "Vestty/1.0"})
                with urllib.request.urlopen(req, timeout=5) as resp:
                    img_bytes = resp.read()
            elif os.path.exists(url):
                # 1. Check for cover art image files alongside the SACD .iso / audio file
                folder = os.path.dirname(os.path.abspath(url))
                for cand in ("cover.jpg", "folder.jpg", "front.jpg", "cover.png", "folder.png", "front.png"):
                    cp = os.path.join(folder, cand)
                    if os.path.exists(cp) and os.path.getsize(cp) > 500:
                        with open(cp, "rb") as cf:
                            img_bytes = cf.read()
                        break
                if img_bytes is None:
                    for fn in sorted(os.listdir(folder)):
                        if fn.lower().endswith((".jpg", ".jpeg", ".png")):
                            cp = os.path.join(folder, fn)
                            if os.path.getsize(cp) > 500:
                                with open(cp, "rb") as cf:
                                    img_bytes = cf.read()
                                break
                # 2. Check for embedded JPEG in the SACD .iso Master TOC / IGL region (LSN 510..560)
                if img_bytes is None and url.lower().endswith(".iso"):
                    with open(url, "rb") as isof:
                        isof.seek(510 * 2048)
                        blob = isof.read(64 * 2048)
                        j_start = blob.find(b"\xff\xd8\xff")
                        if j_start >= 0:
                            j_end = blob.find(b"\xff\xd9", j_start + 3)
                            if j_end > j_start + 500:
                                img_bytes = blob[j_start : j_end + 2]
                # 3. Fallback: iTunes Search API by SACD album name
                if img_bytes is None:
                    alb = item.get("album") or os.path.splitext(os.path.basename(url))[0]
                    q = urllib.parse.quote(alb)
                    api_url = f"https://itunes.apple.com/search?term={q}&entity=album&limit=1"
                    req = urllib.request.Request(api_url, headers={"User-Agent": "Vestty/1.0"})
                    with urllib.request.urlopen(req, timeout=5) as resp:
                        data = json.loads(resp.read().decode("utf-8", "replace"))
                    results = data.get("results") or []
                    if results and results[0].get("artworkUrl100"):
                        art_url = results[0]["artworkUrl100"].replace("100x100bb", "600x600bb")
                        req2 = urllib.request.Request(art_url, headers={"User-Agent": "Vestty/1.0"})
                        with urllib.request.urlopen(req2, timeout=5) as r2:
                            img_bytes = r2.read()

            if not img_bytes:
                return
            p = subprocess.run(
                ["ffmpeg", "-hide_banner", "-loglevel", "quiet", "-i", "pipe:0", "-vf", "scale=320:-1", "-f", "image2pipe", "-vcodec", "png", "pipe:1"],
                input=img_bytes,
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                timeout=6,
            )
            if p.returncode == 0 and len(p.stdout) > 100 and self.play_gen == gen:
                try:
                    os.makedirs(cache_dir, exist_ok=True)
                    with open(cache_png, "wb") as cf:
                        cf.write(p.stdout)
                except Exception:
                    pass
                self.art_png_b64 = base64.b64encode(p.stdout).decode("ascii")
                self.art_drawn_gen = -1
        except Exception:
            pass

    def stop_current_proc(self):
        with self.proc_lock:
            p = self.proc
            self.proc = None
        if p is not None:
            try:
                p.terminate()
                p.wait(timeout=0.5)
            except Exception:
                try:
                    p.kill()
                except Exception:
                    pass
        self.write_tty_raw(
            f"\x1b\\\x1b_Aa=x,i={STREAM_ID},q=2\x1b\\\x1b_Aa=c,i={STREAM_ID},q=2\x1b\\".encode("ascii")
        )

    def start_track(self, idx: int):
        if not self.tracks:
            return
        idx = idx % len(self.tracks)
        self.play_gen += 1
        gen = self.play_gen
        self.stop_current_proc()

        self.playing_idx = idx
        self.paused = False
        self.rms = [0.0] * 8
        self.eq_raw = [0.0] * 16
        self.eq_disp = [0.0] * 16
        self.eq_peak = [0.0] * 16
        self.eq_peak_ts = [0.0] * 16
        self.meter_queue.clear()
        self.db_disp = [-60.0] * 8
        self.peak_db = [-60.0] * 8
        self.peak_ts = [0.0] * 8
        self.clipped = [False] * 8
        self.centroid_x = 0.0
        self.centroid_y = 0.0
        self.wire_kbps = 0.0
        self.elapsed_sec = 0.0
        self.track_start_t = time.monotonic()
        self.dac_buf_ms = -1
        self.clock_synced_for_gen = -1
        self.art_png_b64 = None
        self.art_drawn_gen = -1
        self.clear_kitty_img(KITTY_ART_ID)

        item = self.tracks[idx]
        self.status_msg = f"Loading: {item['title']}"
        self.src_info = "connecting..."

        threading.Thread(target=self.fetch_art_async, args=(item, gen), daemon=True).start()

        cmd = [
            self.bel2_bin,
            "-v",
            "--meter-ms",
            "20",
            "--ctrl-stdin",
            "--ch-mask",
            f"{self.ch_mask:x}",
            "--no-captions",
            "--id",
            str(STREAM_ID),
            "--gain",
            f"{self.gain:.2f}",
        ]
        if self.mode_flag in ("--51", "--71"):
            cmd.append(self.mode_flag)
        if self.extra_play_args:
            cmd.extend(self.extra_play_args)
        else:
            cmd.extend(OUTPUT_PROFILES[self.out_idx][1])
        if item.get("sacd_area"):
            cmd.extend(["--sacd-area", item["sacd_area"]])
        if item.get("sacd_track"):
            cmd.extend(["--sacd-track", str(item["sacd_track"])])
        eq_b, eq_m, eq_t = EQ_PRESETS[self.eq_idx][1]
        if eq_b != 0 or eq_m != 0 or eq_t != 0:
            cmd.extend(["--eq", f"{eq_b},{eq_m},{eq_t}"])
        cmd.append(item["src"])

        try:
            proc = subprocess.Popen(
                cmd,
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                bufsize=0,
            )
        except Exception as e:
            self.status_msg = f"Error launching bel2-play: {e}"
            return

        with self.proc_lock:
            self.proc = proc

        threading.Thread(target=self._pump_stdout, args=(proc, gen), daemon=True).start()
        threading.Thread(target=self._pump_stderr, args=(proc, gen), daemon=True).start()

    def _pump_stdout(self, proc, gen: int):
        # Buffer stdout so we ONLY emit complete ESC _ ... ESC \ APC frames atomically under tty_lock.
        pending = bytearray()
        st_marker = b"\x1b\\"
        try:
            while not self.stop_all and self.play_gen == gen:
                chunk = proc.stdout.read(8192)
                if not chunk:
                    break
                if self.play_gen != gen:
                    break
                pending.extend(chunk)
                # Find the last complete ST (ESC \) terminator and flush up to it atomically
                last_st = pending.rfind(st_marker)
                if last_st >= 0:
                    end_idx = last_st + 2
                    self.write_tty_raw(bytes(pending[:end_idx]))
                    del pending[:end_idx]
                elif len(pending) > 65536:
                    # Safety cap in case of malformed non-APC output
                    pending.clear()
        except Exception:
            pass
        finally:
            try:
                proc.wait(timeout=1.0)
            except Exception:
                pass
            if not self.stop_all and self.play_gen == gen:
                next_idx = self.playing_idx if self.repeat_one else (self.playing_idx + 1) % max(len(self.tracks), 1)
                self.start_track(next_idx)

    def _pump_stderr(self, proc, gen: int):
        rms_re = re.compile(r"wire=([0-9.]+)\s+KB/s\s+\|\s+rms\s+(.+)$")
        val_re = re.compile(r"(?:FL|FR|FC|LFE|BL|BR|SL|SR|L|R)=([0-9.]+)")
        try:
            for raw in proc.stderr:
                if self.stop_all or self.play_gen != gen:
                    break
                line = raw.decode("utf-8", errors="replace").strip()
                if not line:
                    continue
                if line.startswith("[bel2-meter] "):
                    try:
                        body = line[13:]
                        if "|" in body:
                            ch_part, eq_part = body.split("|", 1)
                            eq_vals = [min(1.0, max(0.0, int(x) / 99.0)) for x in eq_part.split()[:16]]
                            if len(eq_vals) < 16:
                                eq_vals.extend([0.0] * (16 - len(eq_vals)))
                        else:
                            ch_part = body
                            eq_vals = [0.0] * 16
                        parts = ch_part.split()
                        if len(parts) >= 3:
                            self.wire_kbps = float(parts[0])
                            vals = [float(x) for x in parts[1:]]
                            sample = [0.0] * 8
                            if len(vals) == 2:
                                sample[0], sample[1] = vals[0], vals[1]
                            else:
                                for i in range(min(8, len(vals))):
                                    sample[i] = vals[i]
                            self.meter_queue.append((time.monotonic(), sample, eq_vals))
                            while len(self.meter_queue) > 150:
                                self.meter_queue.popleft()
                    except ValueError:
                        pass
                    continue
                if "[bel2-play] yt:" in line or "[bel2-play] src:" in line:
                    self.src_info = line.split("] ", 1)[-1][:54]
                    self.status_msg = "Playing"
                elif "[bel2-play] start:" in line:
                    self.status_msg = "Playing"
                elif "ERROR:" in line:
                    self.src_info = line[:54]
                else:
                    m = rms_re.search(line)
                    if m:
                        self.wire_kbps = float(m.group(1))
                        vals = [float(x) for x in val_re.findall(m.group(2))]
                        if vals:
                            sample = [0.0] * 8
                            for i in range(min(8, len(vals))):
                                sample[i] = vals[i]
                            self.rms = sample
        except Exception:
            pass

    def _handle_bel2_apc_reply(self, payload: str):
        # Example: "Ai=77;OK,T=1240000,B=62,L=195,R=48000,O=Spatial,N=AirPods Max,U=0,D=0"
        if not payload.startswith("A") or "OK" not in payload:
            return
        mb = re.search(r"B=(\d+)", payload)
        ml = re.search(r"L=(\d+)", payload)
        mr = re.search(r"R=(\d+)", payload)
        mo = re.search(r"O=([A-Za-z0-9_-]+)", payload)
        mn = re.search(r"N=([^,;]+)", payload)
        if ml:
            self.dac_lat_ms = int(ml.group(1))
        if mr:
            self.hw_rate_hz = int(mr.group(1))
        if mo:
            self.hw_route = mo.group(1)
        if mn:
            self.hw_dev_name = mn.group(1).strip()
        if mb:
            self.dac_buf_ms = int(mb.group(1))
            if self.force_clock_sync or (not self.has_saved_sync and self.clock_synced_for_gen != self.play_gen):
                # True CoreAudio presentationLatency (L=) when reported, else fallback estimate
                hw_ms = self.dac_lat_ms if self.dac_lat_ms > 0 else (340 if self.mode_flag in ("--51", "--71") else 240)
                self.sync_delay_ms = max(0, min(1500, ((self.dac_buf_ms + hw_ms + 60) // 20) * 20))
                self.clock_synced_for_gen = self.play_gen
                if self.force_clock_sync:
                    self.force_clock_sync = False
                    self.has_saved_sync = False
                    self.status_msg = f"Auto-synced: B={self.dac_buf_ms}ms L={self.dac_lat_ms}ms -> Sync {self.sync_delay_ms}ms"
                    self.save_config()

    def apply_filter(self):
        q = self.search_query.strip().lower()
        base = self.all_tracks
        if self.mc_only:
            base = [t for t in base if ("[5.1" in t["title"] or "[5.0" in t["title"] or "[7.1" in t["title"])]
        if self.selected_album:
            base = [t for t in base if (t.get("album_key") or t.get("album")) == self.selected_album]
        if not q:
            self.tracks = list(base)
        else:
            self.tracks = [t for t in base if q in t["title"].lower() or q in t["src"].lower()]

        # Rebuild grouped albums list from (mc_only + search)-filtered all_tracks
        alb_base = self.all_tracks
        if self.mc_only:
            alb_base = [t for t in alb_base if ("[5.1" in t["title"] or "[5.0" in t["title"] or "[7.1" in t["title"])]
        groups = {}
        order = []
        for t in alb_base:
            alb = t.get("album") or os.path.splitext(os.path.basename(t["src"]))[0]
            akey = t.get("album_key") or alb
            if q and (q not in alb.lower() and q not in t["title"].lower()):
                continue
            if akey not in groups:
                groups[akey] = {
                    "album": alb,
                    "album_key": akey,
                    "area_tag": t.get("area_tag", ""),
                    "sacd_area": t.get("sacd_area", ""),
                    "dual_area": bool(t.get("dual_area")),
                    "src": t["src"],
                    "tracks": [],
                }
                order.append(akey)
            groups[akey]["tracks"].append(t)
        self.albums = [groups[a] for a in order]
        self.cursor = 0
        self.scroll = 0
        self.album_cursor = min(self.album_cursor, max(0, len(self.albums) - 1))
        self.album_scroll = 0

    def _update_meters_and_centroid(self, now_m: float):
        target_t = now_m - (self.sync_delay_ms / 1000.0)
        while self.meter_queue and self.meter_queue[0][0] <= target_t:
            _, self.rms, self.eq_raw = self.meter_queue.popleft()

        for bi in range(16):
            rv = 0.0 if (self.paused or self.muted) else self.eq_raw[bi]
            if rv >= self.eq_disp[bi]:
                self.eq_disp[bi] = rv
            else:
                self.eq_disp[bi] = max(rv, self.eq_disp[bi] * 0.78)
            if self.eq_disp[bi] >= self.eq_peak[bi]:
                self.eq_peak[bi] = self.eq_disp[bi]
                self.eq_peak_ts[bi] = now_m
            elif (not self.sticky_peaks) and (now_m - self.eq_peak_ts[bi] > 0.30):
                self.eq_peak[bi] = max(self.eq_disp[bi], self.eq_peak[bi] - 0.036)

        for ci in range(8):
            raw_v = 0.0 if (self.paused or self.muted) else self.rms[ci]
            raw_db = rms_to_dbfs(raw_v)
            if raw_db >= -0.5:
                self.clipped[ci] = True
            if raw_db >= self.db_disp[ci]:
                self.db_disp[ci] = raw_db
            else:
                self.db_disp[ci] = max(raw_db, self.db_disp[ci] - 1.32)
            if self.db_disp[ci] >= self.peak_db[ci]:
                self.peak_db[ci] = self.db_disp[ci]
                self.peak_ts[ci] = now_m
            elif (not self.sticky_peaks) and (now_m - self.peak_ts[ci] > 0.35):
                self.peak_db[ci] = max(self.db_disp[ci], self.peak_db[ci] - 0.72)

        e_fl = dbfs_to_norm(self.db_disp[0]) ** 1.5
        e_fr = dbfs_to_norm(self.db_disp[1]) ** 1.5
        e_fc = dbfs_to_norm(self.db_disp[2]) ** 1.5
        e_bl = dbfs_to_norm(self.db_disp[4]) ** 1.5
        e_br = dbfs_to_norm(self.db_disp[5]) ** 1.5
        e_sl = dbfs_to_norm(self.db_disp[6]) ** 1.5 if self.mode_flag == "--71" else 0.0
        e_sr = dbfs_to_norm(self.db_disp[7]) ** 1.5 if self.mode_flag == "--71" else 0.0
        if self.mode_flag == "--stereo":
            etot = e_fl + e_fr
            tx = (-0.85 * e_fl + 0.85 * e_fr) / etot if etot > 0.02 else 0.0
            ty = -0.55 if etot > 0.02 else 0.0
        else:
            etot = e_fl + e_fr + e_fc + e_bl + e_br + e_sl + e_sr
            if etot > 0.02:
                tx = (-0.75 * e_fl + 0.75 * e_fr - 1.0 * e_sl + 1.0 * e_sr - 0.85 * e_bl + 0.85 * e_br) / etot
                ty = (-0.85 * e_fl - 1.0 * e_fc - 0.85 * e_fr + 0.85 * e_bl + 0.85 * e_br) / etot
            else:
                tx, ty = 0.0, 0.0
        self.centroid_x = self.centroid_x * 0.65 + tx * 0.35
        self.centroid_y = self.centroid_y * 0.65 + ty * 0.35
        return etot

    def draw(self, stdscr):
        stdscr.erase()
        h, w = stdscr.getmaxyx()
        if h < 12 or w < 50:
            stdscr.addstr(0, 0, "Resize terminal wider/taller for bel2-tui")
            stdscr.noutrefresh()
            curses.doupdate()
            return

        c_hdr = curses.color_pair(1) | curses.A_BOLD
        c_sel = curses.color_pair(2) | curses.A_BOLD
        c_play = curses.color_pair(3) | curses.A_BOLD
        c_dim = curses.color_pair(4)
        c_bar_lo = curses.color_pair(3)
        c_bar_mid = curses.color_pair(5)
        c_bar_hi = curses.color_pair(6) | curses.A_BOLD

        mode_lbl = "5.1 Spatial" if self.mode_flag == "--51" else ("7.1 Spatial" if self.mode_flag == "--71" else "Stereo Opus")
        state_lbl = "PAUSED" if self.paused else ("PLAYING" if self.playing_idx >= 0 else "IDLE")
        viz_lbl = "GPU" if self.use_kitty_viz else "TUI"
        flags = []
        if self.mc_only:
            flags.append("MC-ONLY")
        if self.repeat_one:
            flags.append("LOOP")
        if self.muted:
            flags.append("MUTED")
        fstr = (" [" + ",".join(flags) + "]") if flags else ""
        pk_lbl = "Pk:Sticky" if self.sticky_peaks else "Pk:Decay"
        eq_lbl = EQ_PRESETS[self.eq_idx][0]
        if self.extra_play_args:
            # Summarize active CLI rate/fmt/dsd-out flags cleanly
            cli_r, cli_f, cli_d = "", "", ""
            ea = self.extra_play_args
            for ei, tok in enumerate(ea):
                if tok == "--rate" and ei + 1 < len(ea):
                    cli_r = f"{int(ea[ei + 1]) / 1000:g}k"
                elif tok.startswith("--hires="):
                    cli_r = f"{int(tok.split('=', 1)[1]) / 1000:g}k"
                elif tok == "--hires":
                    cli_r = "192k"
                elif tok == "--fmt" and ei + 1 < len(ea):
                    cli_f = ea[ei + 1]
                elif tok == "--dsd-out" and ei + 1 < len(ea):
                    cli_d = ea[ei + 1].upper()
            out_lbl = " ".join(x for x in (cli_d or "PCM", cli_f, cli_r) if x) or "CLI"
        else:
            out_lbl = OUTPUT_PROFILES[self.out_idx][0]
        if self.hw_dev_name or self.hw_route:
            hw_r = f"{self.hw_rate_hz / 1000:g}k" if self.hw_rate_hz > 0 else ""
            dev_short = self.hw_dev_name[:14] if self.hw_dev_name else "DAC"
            dac_lbl = f" -> {dev_short} ({self.hw_route or 'Out'} {hw_r})".replace(" )", ")")
        else:
            dac_lbl = ""
        hdr = f" BEL2 | {mode_lbl} | {out_lbl}{dac_lbl} | EQ:{eq_lbl} | {pk_lbl} | {state_lbl}{fstr} | Vol {int(round(self.gain * 100))}% "
        stdscr.addnstr(0, 0, hdr.ljust(w), w, c_hdr)

        right_w = 44 if w >= 104 else (38 if w >= 88 else 0)
        left_w = w - right_w - (1 if right_w > 0 else 0)
        body_top = 2
        body_h = h - 4

        if self.search_mode:
            stdscr.addnstr(1, 0, f" Filter: /{self.search_query}_  (Enter to apply, Esc to clear)".ljust(w), w, c_play)
        elif self.view_mode == "albums":
            stdscr.addnstr(1, 0, f" [ALBUMS: {len(self.albums)} discs] {self.playlist_name}  (Enter: open album, Tab: all tracks, f: MC-only, /: find)".ljust(w), w, c_dim)
        elif self.selected_album:
            sel_disp = self.tracks[0].get("album") if self.tracks else os.path.splitext(os.path.basename(self.selected_album.split("::", 1)[0]))[0]
            sel_area = self.tracks[0].get("area_tag", "") if self.tracks else ""
            dual_hint = " | d: switch 5.1/2.0" if (self.tracks and self.tracks[0].get("dual_area")) else ""
            stdscr.addnstr(1, 0, f" [ALBUM] {sel_disp} [{sel_area}] ({len(self.tracks)} tr)  (Tab/Bksp: albums{dual_hint})".ljust(w), w, c_dim)
        elif self.search_query:
            stdscr.addnstr(1, 0, f" Filter active: '{self.search_query}' ({len(self.tracks)} matches, / to edit)".ljust(w), w, c_dim)
        else:
            stdscr.addnstr(1, 0, f" [TRACKS: {len(self.tracks)}] {self.playlist_name}  (Tab: albums view, f: MC-only)".ljust(w), w, c_dim)

        if self.view_mode == "albums":
            if self.album_cursor < self.album_scroll:
                self.album_scroll = self.album_cursor
            elif self.album_cursor >= self.album_scroll + body_h:
                self.album_scroll = self.album_cursor - body_h + 1
            cur_play_key = (
                (self.tracks[self.playing_idx].get("album_key") or self.tracks[self.playing_idx]["src"])
                if 0 <= self.playing_idx < len(self.tracks)
                else ""
            )
            for i in range(body_h):
                ai = self.album_scroll + i
                y = body_top + i
                if ai >= len(self.albums):
                    break
                al = self.albums[ai]
                is_cur = (ai == self.album_cursor)
                is_playing = ((al.get("album_key") or al["src"]) == cur_play_key and cur_play_key != "")
                dual_s = " 5.1+2.0" if al.get("dual_area") else ""
                tag_s = f"[{al['area_tag']}{dual_s}] " if al["area_tag"] else ""
                prefix = " > " if is_playing else f"{ai + 1:3d}. "
                line = (f"{prefix}{tag_s}{al['album']} ({len(al['tracks'])} tr)").ljust(left_w)
                attr = c_sel if is_cur else (c_play if is_playing else 0)
                stdscr.addnstr(y, 0, line, left_w, attr)
        else:
            if self.cursor < self.scroll:
                self.scroll = self.cursor
            elif self.cursor >= self.scroll + body_h:
                self.scroll = self.cursor - body_h + 1

            for i in range(body_h):
                ti = self.scroll + i
                y = body_top + i
                if ti >= len(self.tracks):
                    break
                tr = self.tracks[ti]
                is_cur = (ti == self.cursor)
                is_playing = (ti == self.playing_idx)
                prefix = " > " if is_playing else f"{ti + 1:2d}. "
                line = (prefix + tr["title"]).ljust(left_w)
                attr = c_sel if is_cur else (c_play if is_playing else 0)
                stdscr.addnstr(y, 0, line, left_w, attr)

        now_m = time.monotonic()
        # Query Vestty BEL2 a=k clock 1.2s after track start and every 4s thereafter
        if self.playing_idx >= 0 and not self.paused and (now_m - self.track_start_t > 1.2) and (now_m - self.last_clock_q > 4.0):
            self.query_bel2_clock()

        etot = self._update_meters_and_centroid(now_m)
        kitty_viz_payload = None
        kitty_viz_rect = None

        if right_w > 0:
            rx = left_w + 1
            for y in range(body_top, body_top + body_h):
                try:
                    stdscr.addch(y, left_w, curses.ACS_VLINE, c_dim)
                except curses.error:
                    pass
            cur_title = self.tracks[self.playing_idx]["title"] if 0 <= self.playing_idx < len(self.tracks) else "Nothing playing"
            stdscr.addnstr(body_top, rx + 1, "NOW PLAYING", right_w - 2, c_dim | curses.A_BOLD)
            stdscr.addnstr(body_top + 1, rx + 1, cur_title, right_w - 2, c_play)
            stdscr.addnstr(body_top + 2, rx + 1, self.src_info or self.status_msg, right_w - 2, c_dim)

            el = int(now_m - self.track_start_t) if (self.playing_idx >= 0 and not self.paused) else int(self.elapsed_sec)
            if not self.paused and self.playing_idx >= 0:
                self.elapsed_sec = el
            buf_s = f" B:{self.dac_buf_ms}" if self.dac_buf_ms >= 0 else ""
            lat_s = f" L:{self.dac_lat_ms}" if self.dac_lat_ms >= 0 else ""
            stats_line = f"{el // 60:02d}:{el % 60:02d} | {self.wire_kbps:4.1f}KB/s | Sync {self.sync_delay_ms}ms{buf_s}{lat_s}"

            if self.use_kitty_viz and self.viz_renderer is not None and body_h >= 16:
                # Kitty GPU mode: optional art on top, crisp GPU dBFS + 16-band EQ + Radar canvas below
                viz_rows = min(18, max(12, body_h - 11))
                art_rows = min(5, max(0, body_h - 6 - viz_rows))
                art_cols = min(right_w - 4, 22)
                if self.art_png_b64 and self.art_drawn_gen != self.play_gen and art_rows >= 4:
                    self.art_drawn_gen = self.play_gen
                    self.draw_kitty_art(body_top + 3, rx + 2, art_cols, art_rows, self.art_png_b64)
                stats_y = body_top + 3 + (art_rows + 1 if art_rows >= 4 else 0)
                stdscr.addnstr(stats_y, rx + 1, stats_line, right_w - 2, c_dim)

                # Compact numeric dBFS / channel mute readout strip right above the GPU canvas
                def ch_tag(ci: int, name: str) -> str:
                    if not ((self.ch_mask >> ci) & 1):
                        return f"{name}:OFF"
                    return f"{name}:{int(round(self.db_disp[ci])):3d}"

                if self.mode_flag == "--stereo":
                    rd = f"1:{ch_tag(0, 'L')}  2:{ch_tag(1, 'R')} dBFS"
                elif self.mode_flag == "--71":
                    rd = f"{ch_tag(0,'FL')} {ch_tag(1,'FR')} {ch_tag(2,'FC')} {ch_tag(4,'BL')} {ch_tag(5,'BR')}"
                else:
                    rd = f"{ch_tag(0,'FL')} {ch_tag(1,'FR')} {ch_tag(2,'FC')} {ch_tag(3,'LFE')} {ch_tag(4,'BL')} {ch_tag(5,'BR')}"
                stdscr.addnstr(stats_y + 1, rx + 1, rd, right_w - 2, c_dim)

                viz_y = stats_y + 2
                viz_cols = min(right_w - 3, 38)
                avail_rows = (body_top + body_h) - viz_y
                if avail_rows >= 8:
                    kitty_viz_rect = (viz_y, rx + 1, viz_cols, min(viz_rows, avail_rows))
                    if now_m - self.last_viz_draw_t >= 0.025:
                        self.last_viz_draw_t = now_m
                        kitty_viz_payload = self.viz_renderer.render_zlib_b64(
                            self.db_disp, self.peak_db, self.clipped,
                            self.eq_disp, self.eq_peak,
                            self.mode_flag, self.centroid_x, self.centroid_y, etot,
                            self.ch_mask,
                        )
            else:
                # Unicode/ASCII fallback mode
                show_radar = (body_h >= 21)
                ch_count = 2 if self.mode_flag == "--stereo" else (8 if self.mode_flag == "--71" else 6)
                needed_below_art = (ch_count + 3 + (9 if show_radar else 0))
                art_rows = min(7, max(0, body_h - 4 - needed_below_art))
                art_cols = min(right_w - 4, 28)
                if self.art_png_b64 and self.art_drawn_gen != self.play_gen and art_rows >= 4:
                    self.art_drawn_gen = self.play_gen
                    self.draw_kitty_art(body_top + 4, rx + 2, art_cols, art_rows, self.art_png_b64)

                meter_y = body_top + 4 + (art_rows + 1 if art_rows >= 4 else 0)
                if meter_y + ch_count + 2 <= body_top + body_h:
                    stdscr.addnstr(meter_y, rx + 1, stats_line, right_w - 2, c_dim)
                    all_labels = ["FL ", "FR ", "FC ", "LFE", "BL ", "BR ", "SL ", "SR "]
                    bar_w = max(8, right_w - 16)
                    for ci in range(ch_count):
                        ch_on = bool((self.ch_mask >> ci) & 1)
                        norm = dbfs_to_norm(self.db_disp[ci]) if ch_on else 0.0
                        pk_norm = dbfs_to_norm(self.peak_db[ci]) if ch_on else 0.0
                        sub = int(round(norm * bar_w * 2))
                        full = sub // 2
                        half = sub % 2
                        pk_idx = int(round(pk_norm * bar_w)) - 1
                        chars = []
                        for bi in range(bar_w):
                            if bi < full:
                                chars.append("█")
                            elif bi == full and half:
                                chars.append("▌")
                            elif bi == pk_idx and pk_norm > 0.02:
                                chars.append("│")
                            else:
                                chars.append("░")
                        bar = "".join(chars)
                        db_txt = "  OFF" if not ch_on else (" CLIP" if self.clipped[ci] and self.db_disp[ci] >= -3.0 else f"{int(round(self.db_disp[ci])):3d}dB")
                        b_attr = (
                            c_dim if (not ch_on or sub == 0)
                            else (c_bar_hi if self.db_disp[ci] >= -3.0 else (c_bar_mid if self.db_disp[ci] >= -12.0 else c_bar_lo))
                        )
                        stdscr.addnstr(meter_y + 1 + ci, rx + 1, f"{all_labels[ci]} [{bar}] {db_txt}", right_w - 2, b_attr)

                    scale_lbl = "dBFS -60" + " " * max(1, bar_w // 2 - 5) + "-30" + " " * max(1, bar_w - bar_w // 2 - 5) + "-12  0"
                    stdscr.addnstr(meter_y + 1 + ch_count, rx + 1, scale_lbl, right_w - 2, c_dim)
                    sparks = " ▁▂▃▄▅▆▇█"
                    eq_str = "".join(sparks[min(8, int(round(self.eq_disp[bi] * 8)))] for bi in range(16))
                    stdscr.addnstr(meter_y + 2 + ch_count, rx + 1, f"EQ [{eq_str}] 45Hz-18kHz", right_w - 2, c_bar_lo)

                radar_y = meter_y + ch_count + 4
                if show_radar and radar_y + 8 <= body_top + body_h:
                    stdscr.addnstr(radar_y, rx + 1, f"{mode_lbl.upper()} RADAR (TOP-DOWN)", right_w - 2, c_dim | curses.A_BOLD)

                    def spk_glyph(db_val: float):
                        if db_val >= -3.0:
                            return "●", c_bar_hi
                        if db_val >= -12.0:
                            return "◉", c_bar_mid | curses.A_BOLD
                        if db_val >= -24.0:
                            return "◎", c_bar_lo | curses.A_BOLD
                        if db_val >= -45.0:
                            return "◦", c_bar_lo
                        return "·", c_dim

                    rw = 27
                    rh = 7
                    ox = rx + max(1, (right_w - rw) // 2)
                    grid = [
                        "   ┌─────────┬─────────┐   ",
                        "   │         │         │   ",
                        "   │         ·         │   ",
                        "   ├────·───(o)───·────┤   ",
                        "   │         ·         │   ",
                        "   │         │         │   ",
                        "   └─────────┴─────────┘   ",
                    ]
                    for gy in range(rh):
                        stdscr.addnstr(radar_y + 1 + gy, ox, grid[gy], rw, c_dim)

                    spk_pts = (
                        [(0, 0, 3, "FL"), (1, 0, 23, "FR")]
                        if self.mode_flag == "--stereo"
                        else (
                            [(0, 0, 3, "FL"), (2, 0, 13, "FC"), (1, 0, 23, "FR"), (6, 3, 3, "SL"), (7, 3, 23, "SR"), (4, 6, 3, "BL"), (5, 6, 23, "BR")]
                            if self.mode_flag == "--71"
                            else [(0, 0, 3, "FL"), (2, 0, 13, "FC"), (1, 0, 23, "FR"), (4, 6, 3, "BL"), (5, 6, 23, "BR")]
                        )
                    )
                    for ci, sy, sx, tag in spk_pts:
                        g, ga = spk_glyph(self.db_disp[ci])
                        try:
                            stdscr.addnstr(radar_y + 1 + sy, ox + sx, g, 1, ga)
                            lx = ox + (0 if sx == 3 else (25 if sx == 23 else 15))
                            stdscr.addnstr(radar_y + 1 + sy, lx, tag, 2, ga)
                        except curses.error:
                            pass

                    if etot > 0.02:
                        cx_i = max(4, min(22, int(round(13 + self.centroid_x * 9.0))))
                        cy_i = max(1, min(5, int(round(3 + self.centroid_y * 2.4))))
                        try:
                            stdscr.addnstr(radar_y + 1 + cy_i, ox + cx_i, "◆", 1, c_sel)
                        except curses.error:
                            pass

                    if self.mode_flag in ("--51", "--71"):
                        e_lfe = dbfs_to_norm(self.db_disp[3])
                        lfe_w = min(14, right_w - 14)
                        lfe_fill = int(round(e_lfe * lfe_w))
                        lfe_bar = "▓" * lfe_fill + "░" * (lfe_w - lfe_fill)
                        lfe_attr = c_bar_hi if self.db_disp[3] >= -6.0 else (c_bar_mid if e_lfe > 0.45 else c_bar_lo if lfe_fill > 0 else c_dim)
                        stdscr.addnstr(radar_y + 8, ox + 2, f"SUB [{lfe_bar}] {int(round(self.db_disp[3])):3d}dB", right_w - 4, lfe_attr)

        footer = " Enter:Open/Play Tab:Albums/Tracks d:5.1/2.0 1-0:Mute !):Solo A:All o:Out f:MC h:Peak c:Ch q:Quit "
        stdscr.addnstr(h - 1, 0, footer.ljust(w), w - 1, c_hdr)
        stdscr.noutrefresh()
        with self.tty_lock:
            curses.doupdate()
            try:
                sys.stdout.flush()
            except Exception:
                pass

        if kitty_viz_payload and kitty_viz_rect:
            self.draw_kitty_viz(kitty_viz_rect[0], kitty_viz_rect[1], kitty_viz_rect[2], kitty_viz_rect[3], kitty_viz_payload)

    def _consume_apc_if_present(self, stdscr) -> bool:
        """If ESC is followed by '_', consume the BEL2/Kitty APC reply so curses ignores it."""
        nxt = stdscr.getch()
        if nxt != ord("_"):
            if nxt != -1:
                curses.ungetch(nxt)
            return False
        buf = []
        deadline = time.monotonic() + 0.05
        prev_esc = False
        while time.monotonic() < deadline and len(buf) < 512:
            c = stdscr.getch()
            if c == -1:
                time.sleep(0.002)
                continue
            if prev_esc and c == ord("\\"):
                break
            if c == 27:
                prev_esc = True
            else:
                if prev_esc:
                    buf.append("\x1b")
                    prev_esc = False
                if 32 <= c <= 126:
                    buf.append(chr(c))
        self._handle_bel2_apc_reply("".join(buf))
        return True

    def run(self, stdscr):
        curses.curs_set(0)
        stdscr.nodelay(True)
        stdscr.keypad(True)
        curses.start_color()
        curses.use_default_colors()
        curses.init_pair(1, curses.COLOR_WHITE, curses.COLOR_BLUE)
        curses.init_pair(2, curses.COLOR_BLACK, curses.COLOR_CYAN)
        curses.init_pair(3, curses.COLOR_GREEN, -1)
        curses.init_pair(4, curses.COLOR_WHITE, -1)
        curses.init_pair(5, curses.COLOR_YELLOW, -1)
        curses.init_pair(6, curses.COLOR_RED, -1)

        if self.tracks and self.view_mode != "albums":
            self.start_track(0)

        try:
            while not self.stop_all:
                self.draw(stdscr)
                ch = stdscr.getch()
                if ch == -1:
                    time.sleep(0.02)
                    continue

                if ch == 27 and self._consume_apc_if_present(stdscr):
                    continue

                if self.search_mode:
                    if ch == 27:
                        self.search_mode = False
                        self.search_query = ""
                        self.apply_filter()
                    elif ch in (10, 13):
                        self.search_mode = False
                    elif ch in (curses.KEY_BACKSPACE, 127, 8):
                        self.search_query = self.search_query[:-1]
                        self.apply_filter()
                    elif 32 <= ch <= 126:
                        self.search_query += chr(ch)
                        self.apply_filter()
                    continue

                if ch in (ord("q"), ord("Q"), 3):
                    break
                elif ch == 9:  # Tab: toggle Albums vs Tracks view
                    if self.view_mode == "albums":
                        self.selected_album = None
                        self.view_mode = "tracks"
                        self.apply_filter()
                    else:
                        self.selected_album = None
                        self.view_mode = "albums"
                        self.apply_filter()
                elif ch in (curses.KEY_BACKSPACE, 127, 8) and self.selected_album:
                    self.selected_album = None
                    self.view_mode = "albums"
                    self.apply_filter()
                elif ch in (curses.KEY_DOWN, ord("j")):
                    if self.view_mode == "albums":
                        if self.albums:
                            self.album_cursor = min(len(self.albums) - 1, self.album_cursor + 1)
                    elif self.tracks:
                        self.cursor = min(len(self.tracks) - 1, self.cursor + 1)
                elif ch in (curses.KEY_UP, ord("k")):
                    if self.view_mode == "albums":
                        self.album_cursor = max(0, self.album_cursor - 1)
                    else:
                        self.cursor = max(0, self.cursor - 1)
                elif ch == curses.KEY_NPAGE:
                    if self.view_mode == "albums":
                        if self.albums:
                            self.album_cursor = min(len(self.albums) - 1, self.album_cursor + 10)
                    elif self.tracks:
                        self.cursor = min(len(self.tracks) - 1, self.cursor + 10)
                elif ch == curses.KEY_PPAGE:
                    if self.view_mode == "albums":
                        self.album_cursor = max(0, self.album_cursor - 10)
                    else:
                        self.cursor = max(0, self.cursor - 10)
                elif ch in (10, 13):
                    if self.view_mode == "albums":
                        if 0 <= self.album_cursor < len(self.albums):
                            self.selected_album = self.albums[self.album_cursor]["album_key"]
                            self.view_mode = "tracks"
                            self.apply_filter()
                            if self.tracks:
                                self.start_track(0)
                    elif self.tracks:
                        self.start_track(self.cursor)
                elif ch in (ord("d"), ord("D")):
                    cur_item = None
                    if self.view_mode == "albums" and 0 <= self.album_cursor < len(self.albums):
                        cur_item = self.albums[self.album_cursor]
                    elif 0 <= self.playing_idx < len(self.tracks):
                        cur_item = self.tracks[self.playing_idx]
                    elif 0 <= self.cursor < len(self.tracks):
                        cur_item = self.tracks[self.cursor]
                    if cur_item and cur_item.get("dual_area") and cur_item.get("sacd_area"):
                        target_area = "stereo" if cur_item["sacd_area"] == "mc" else "mc"
                        target_key = f"{cur_item['src']}::{target_area}"
                        target_tr = cur_item.get("sacd_track", 1)
                        if target_area == "stereo" and self.mc_only:
                            self.mc_only = False
                        if self.view_mode == "albums":
                            self.apply_filter()
                            for idx_a, al in enumerate(self.albums):
                                if al.get("album_key") == target_key:
                                    self.album_cursor = idx_a
                                    break
                            self.status_msg = f"Switched selection to {target_area.upper()} area"
                        else:
                            if self.selected_album:
                                self.selected_album = target_key
                            self.apply_filter()
                            match_i = 0
                            for idx_t, tr in enumerate(self.tracks):
                                if tr.get("album_key") == target_key and tr.get("sacd_track") == target_tr:
                                    match_i = idx_t
                                    break
                            self.cursor = match_i
                            self.start_track(match_i)
                            self.status_msg = f"Switched SACD area -> {'5.1 Multichannel' if target_area == 'mc' else '2.0 Stereo'}"
                    else:
                        self.status_msg = "Current disc is single-area (no 5.1/2.0 sibling)"
                elif ch in (ord("x"), ord("X")):
                    self.peak_db = [-60.0] * 8
                    self.eq_peak = [0.0] * 16
                    self.clipped = [False] * 8
                    self.status_msg = "Sticky peaks cleared"
                elif ch in (ord(" "), ord("p"), ord("P")):
                    self.paused = not self.paused
                    self.send_bel2_ctrl()
                elif ch in (ord("n"), ord("N"), curses.KEY_RIGHT):
                    if self.tracks:
                        nxt = (self.playing_idx + 1) % len(self.tracks)
                        self.cursor = nxt
                        self.start_track(nxt)
                elif ch in (ord("b"), ord("B"), curses.KEY_LEFT):
                    if self.tracks:
                        prv = (self.playing_idx - 1) % len(self.tracks)
                        self.cursor = prv
                        self.start_track(prv)
                elif ch in (ord("r"), ord("R")):
                    if self.playing_idx >= 0:
                        self.start_track(self.playing_idx)
                elif ch in (ord("c"), ord("C")):
                    order = ["--51", "--71", "--stereo"]
                    self.mode_flag = order[(order.index(self.mode_flag) + 1) % len(order)]
                    self.save_config()
                    if self.playing_idx >= 0:
                        self.start_track(self.playing_idx)
                elif ch in (ord("e"), ord("E")):
                    self.eq_idx = (self.eq_idx + 1) % len(EQ_PRESETS)
                    self.save_config()
                    if self.playing_idx >= 0:
                        self.start_track(self.playing_idx)
                elif ch in (ord("g"), ord("G")):
                    if self.kitty_avail:
                        self.use_kitty_viz = not self.use_kitty_viz
                        if not self.use_kitty_viz:
                            self.clear_kitty_img(KITTY_VIZ_ID)
                        self.save_config()
                elif ch in (ord("h"), ord("H")):
                    self.sticky_peaks = not self.sticky_peaks
                    self.save_config()
                    self.status_msg = "Peak hold: STICKY (per song)" if self.sticky_peaks else "Peak hold: DECAY"
                elif ch in (ord("f"), ord("F")):
                    self.mc_only = not self.mc_only
                    self.apply_filter()
                    self.status_msg = f"Filter: {'Multichannel 5.1/5.0 ONLY' if self.mc_only else 'All tracks'} ({len(self.tracks)} tracks)"
                elif ch in (ord("o"), ord("O")):
                    self.extra_play_args = []
                    self.out_idx = (self.out_idx + 1) % len(OUTPUT_PROFILES)
                    self.save_config()
                    self.status_msg = f"Output: {OUTPUT_PROFILES[self.out_idx][0]}"
                    if self.playing_idx >= 0:
                        self.start_track(self.playing_idx)
                elif ch in (ord("s"), ord("S")):
                    if len(self.tracks) > 1:
                        cur = self.tracks[self.playing_idx] if 0 <= self.playing_idx < len(self.tracks) else None
                        random.shuffle(self.tracks)
                        if cur:
                            self.playing_idx = self.tracks.index(cur)
                        self.cursor = max(0, self.playing_idx)
                elif ch in (ord("l"), ord("L")):
                    self.repeat_one = not self.repeat_one
                elif ch in (ord("+"), ord("=")):
                    self.gain = min(1.0, round(self.gain + 0.1, 2))
                    self.muted = False
                    self.send_bel2_ctrl()
                    self.save_config()
                elif ch in (ord("-"), ord("_")):
                    self.gain = max(0.0, round(self.gain - 0.1, 2))
                    self.send_bel2_ctrl()
                    self.save_config()
                elif ch in (ord("m"), ord("M")):
                    self.muted = not self.muted
                    self.send_bel2_ctrl()
                elif (ord("1") <= ch <= ord("9")) or ch == ord("0"):
                    idx = 9 if ch == ord("0") else (ch - ord("1"))
                    self.ch_mask ^= (1 << idx)
                    with self.proc_lock:
                        p = self.proc
                    if p is not None and p.stdin is not None:
                        try:
                            p.stdin.write(bytes([ch]))
                            p.stdin.flush()
                        except Exception:
                            pass
                    ch_names = ["FL", "FR", "FC", "LFE", "BL", "BR", "SL", "SR", "TFL", "TFR"]
                    state_s = "ON" if ((self.ch_mask >> idx) & 1) else "OFF"
                    self.status_msg = f"Ch {idx + 1} ({ch_names[idx]}): {state_s}"
                elif ch == ord("["):
                    self.sync_delay_ms = max(0, self.sync_delay_ms - 20)
                    self.has_saved_sync = True
                    self.save_config()
                elif ch == ord("]"):
                    self.sync_delay_ms = min(1500, self.sync_delay_ms + 20)
                    self.has_saved_sync = True
                    self.save_config()
                elif ch == ord("a"):
                    self.force_clock_sync = True
                    self.status_msg = "Querying BEL2 a=k clock..."
                    self.query_bel2_clock()
                elif ch == ord("A"):
                    self.ch_mask = 0x03FF
                    with self.proc_lock:
                        p = self.proc
                    if p is not None and p.stdin is not None:
                        try:
                            p.stdin.write(b"A")
                            p.stdin.flush()
                        except Exception:
                            pass
                    self.status_msg = "All channels ON (1-10)"
                elif chr(ch) in "!@#$%^&*()" if 32 <= ch <= 126 else False:
                    shift_map = "!@#$%^&*()"
                    idx = shift_map.index(chr(ch))
                    solo_bit = 1 << idx
                    self.ch_mask = 0x03FF if self.ch_mask == solo_bit else solo_bit
                    with self.proc_lock:
                        p = self.proc
                    if p is not None and p.stdin is not None:
                        try:
                            p.stdin.write(bytes([ch]))
                            p.stdin.flush()
                        except Exception:
                            pass
                    ch_names = ["FL", "FR", "FC", "LFE", "BL", "BR", "SL", "SR", "TFL", "TFR"]
                    self.status_msg = (
                        f"SOLO Ch {idx + 1} ({ch_names[idx]})"
                        if self.ch_mask == solo_bit
                        else "All channels ON (1-10)"
                    )
                elif ch == ord("/"):
                    self.search_mode = True
        finally:
            self.stop_all = True
            self.save_config()
            self.stop_current_proc()
            self.clear_kitty_img(KITTY_ART_ID)
            self.clear_kitty_img(KITTY_VIZ_ID)
            os.close(self.tty_fd)


def main():
    mode_flag = None
    force_ascii = False
    mc_only = False
    extra_play_args = []
    pl_path = os.path.expanduser("~/rock-blues-pop-51.m3u8")
    argv = sys.argv[1:]
    i = 0
    while i < len(argv):
        a = argv[i]
        if a in ("--51", "--71", "--stereo"):
            mode_flag = a
        elif a == "--ascii":
            force_ascii = True
        elif a == "--mc-only":
            mc_only = True
        elif a == "--hires" or a.startswith("--hires="):
            extra_play_args.append(a)
        elif a in ("--rate", "--fmt", "--dsd-out", "--dsd-mode", "--dsd-engine") and i + 1 < len(argv):
            extra_play_args.extend([a, argv[i + 1]])
            i += 1
        elif a in ("-h", "--help"):
            print("Usage: bel2-tui [playlist.m3u8 | album.iso | sacd_dir] [--51|--71|--stereo] [--mc-only] [--hires[=192000]] [--rate Hz] [--fmt opus|s16le|s24le|f32le] [--dsd-out pcm|dop] [--dsd-mode fast|hq] [--ascii]")
            return
        elif not a.startswith("-"):
            pl_path = os.path.expanduser(a)
        i += 1

    if os.path.isdir(pl_path):
        tracks = scan_sacd_directory(pl_path, prefer_mc=(mode_flag != "--stereo"))
    elif pl_path.lower().endswith((".m3u8", ".m3u")):
        tracks = parse_m3u8(pl_path)
    elif pl_path.lower().endswith(".iso") and os.path.exists(pl_path):
        tracks = parse_sacd_iso_tracks(pl_path, prefer_mc=(mode_flag != "--stereo"))
        if not tracks:
            tracks = [{"src": pl_path, "title": os.path.basename(pl_path)}]
    elif os.path.exists(pl_path) or pl_path.startswith(("http://", "https://")):
        tracks = [{"src": pl_path, "title": os.path.basename(pl_path)}]
    else:
        tracks = parse_m3u8(pl_path)
    if not tracks:
        print(f"No tracks found in {pl_path}", file=sys.stderr)
        sys.exit(1)

    player = Bel2TuiPlayer(
        tracks,
        mode_flag=mode_flag,
        playlist_name=os.path.basename(pl_path),
        force_ascii=force_ascii,
        mc_only=mc_only,
        extra_play_args=extra_play_args,
    )
    curses.wrapper(player.run)


if __name__ == "__main__":
    main()
