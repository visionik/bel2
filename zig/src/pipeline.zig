//! BEL2 Layer 2 — Codecs, Lock-Free SPSC Rings, ITU Downmix, Ear-Safety Limiter & Bus Mixer.
//!
//! Completely OS-audio-agnostic: converts Layer 1 `proto.Command` streams into a single
//! RT-safe interleaved stereo `f32` pull callback at the device's native sample rate (48 kHz).
//!
//! Copyright (c) 2026 Jonathan Taylor
//! License: Zlib (see LICENSE)

const std = @import("std");
const Allocator = std.mem.Allocator;
const proto = @import("proto.zig");
const opus = @import("opus.zig");
const shm = @import("shm.zig");

pub const device_sample_rate: u32 = 48000;
pub const max_streams: usize = 64;
pub const max_cached_clips: usize = 32;
pub const ring_capacity_frames: usize = 16384; // ~341 ms at 48 kHz (power of 2)

/// Soft knee brick-wall limiter (Threat T3 protection).
/// Linear for |x| <= 0.85; smoothly saturates strictly within (-1.0, +1.0).
pub inline fn softLimit(x: f32) f32 {
    const knee: f32 = 0.85;
    const head: f32 = 0.15;
    const ax = @abs(x);
    if (ax <= knee) return x;
    const compressed = knee + head * std.math.tanh((ax - knee) / head);
    return if (x < 0.0) -compressed else compressed;
}

/// ITU-R BS.775 downmix to interleaved stereo f32.
/// Supports mono (1), stereo (2), 5.1 (6: FL,FR,FC,LFE,BL,BR), 7.1 (8: +SL,SR).
pub fn downmixToStereo(
    in_pcm: []const f32,
    in_channels: u8,
    layout: proto.Layout,
    out_stereo: []f32,
) usize {
    if (in_channels == 0) return 0;
    const frames = @min(in_pcm.len / in_channels, out_stereo.len / 2);
    const c_gain: f32 = 0.70710678;
    const s_gain: f32 = 0.70710678;

    if (in_channels == 1) {
        for (0..frames) |i| {
            const m = in_pcm[i];
            out_stereo[i * 2] = m;
            out_stereo[i * 2 + 1] = m;
        }
    } else if (in_channels == 2) {
        @memcpy(out_stereo[0 .. frames * 2], in_pcm[0 .. frames * 2]);
    } else if (in_channels == 6 and layout == .surround_5_1) {
        for (0..frames) |i| {
            const f = in_pcm[i * 6 ..][0..6];
            out_stereo[i * 2] = f[0] + c_gain * f[2] + s_gain * f[4];
            out_stereo[i * 2 + 1] = f[1] + c_gain * f[2] + s_gain * f[5];
        }
    } else if (in_channels == 8 and layout == .surround_7_1) {
        for (0..frames) |i| {
            const f = in_pcm[i * 8 ..][0..8];
            out_stereo[i * 2] = f[0] + c_gain * f[2] + s_gain * (f[4] + f[6]);
            out_stereo[i * 2 + 1] = f[1] + c_gain * f[2] + s_gain * (f[5] + f[7]);
        }
    } else {
        for (0..frames) |i| {
            const base = i * in_channels;
            out_stereo[i * 2] = in_pcm[base];
            out_stereo[i * 2 + 1] = in_pcm[base + 1];
        }
    }
    return frames;
}

/// Lock-free Single-Producer Single-Consumer stereo f32 ring buffer.
/// Producer = VT/network thread; Consumer = OS real-time audio callback.
pub const StereoRing = struct {
    buf: [ring_capacity_frames * 2]f32 = @splat(0),
    write_pos: std.atomic.Value(u64) = .init(0),
    read_pos: std.atomic.Value(u64) = .init(0),
    underruns: std.atomic.Value(u32) = .init(0),
    drops: std.atomic.Value(u32) = .init(0),

    const mask: u64 = ring_capacity_frames - 1;

    pub fn bufferedFrames(self: *const StereoRing) u64 {
        const w = self.write_pos.load(.acquire);
        const r = self.read_pos.load(.acquire);
        return w -| r;
    }

    pub fn clear(self: *StereoRing) void {
        const w = self.write_pos.load(.acquire);
        self.read_pos.store(w, .release);
    }

    /// Push stereo interleaved f32 frames (producer thread). Drops overflow safely.
    pub fn push(self: *StereoRing, stereo: []const f32) usize {
        const frames = stereo.len / 2;
        if (frames == 0) return 0;
        const w = self.write_pos.load(.monotonic);
        const r = self.read_pos.load(.acquire);
        const avail = ring_capacity_frames - @min(ring_capacity_frames, @as(usize, @intCast(w -| r)));
        const to_write = @min(frames, avail);
        if (to_write < frames) {
            _ = self.drops.fetchAdd(1, .monotonic);
        }
        for (0..to_write) |i| {
            const idx: usize = @intCast((w + i) & mask);
            self.buf[idx * 2] = stereo[i * 2];
            self.buf[idx * 2 + 1] = stereo[i * 2 + 1];
        }
        self.write_pos.store(w + to_write, .release);
        return to_write;
    }

    /// Pull stereo interleaved f32 frames (RT audio callback — wait-free!).
    pub fn pullAdd(self: *StereoRing, dst_stereo: []f32, gain_l: f32, gain_r: f32) usize {
        const want = dst_stereo.len / 2;
        const r = self.read_pos.load(.monotonic);
        const w = self.write_pos.load(.acquire);
        const avail: usize = @intCast(@min(@as(u64, want), w -| r));
        if (avail == 0) return 0;

        for (0..avail) |i| {
            const idx: usize = @intCast((r + i) & mask);
            dst_stereo[i * 2] += self.buf[idx * 2] * gain_l;
            dst_stereo[i * 2 + 1] += self.buf[idx * 2 + 1] * gain_r;
        }
        self.read_pos.store(r + avail, .release);
        if (avail < want) {
            _ = self.underruns.fetchAdd(1, .monotonic);
        }
        return avail;
    }
};

pub const PlaybackStream = struct {
    active: std.atomic.Value(bool) = .init(false),
    paused: std.atomic.Value(bool) = .init(false),
    muted: std.atomic.Value(bool) = .init(false),
    stream_id: u32 = 0,
    format: proto.Format = .s16le,
    sample_rate: u32 = device_sample_rate,
    channels: u8 = 2,
    layout: proto.Layout = .stereo,
    gain_bits: std.atomic.Value(u32) = .init(@bitCast(@as(f32, 1.0))),
    pan_bits: std.atomic.Value(u32) = .init(@bitCast(@as(f32, 0.0))),
    played_frames: std.atomic.Value(u64) = .init(0),
    base_pts_us: std.atomic.Value(u64) = .init(0),
    has_base_pts: std.atomic.Value(bool) = .init(false),
    ring: StereoRing = .{},
    shm_ring: ?shm.ShmRing = null,
    opus_dec: ?opus.Decoder = null,

    pub fn setGain(self: *PlaybackStream, g: f32) void {
        self.gain_bits.store(@bitCast(std.math.clamp(g, 0.0, 1.0)), .release);
    }

    pub fn getGain(self: *const PlaybackStream) f32 {
        return @bitCast(self.gain_bits.load(.acquire));
    }

    pub fn setPan(self: *PlaybackStream, p: f32) void {
        self.pan_bits.store(@bitCast(std.math.clamp(p, -1.0, 1.0)), .release);
    }

    pub fn getPan(self: *const PlaybackStream) f32 {
        return @bitCast(self.pan_bits.load(.acquire));
    }

    pub fn playedPtsUs(self: *const PlaybackStream) u64 {
        const frames = self.played_frames.load(.acquire);
        const base = self.base_pts_us.load(.acquire);
        return base + (frames * 1_000_000) / device_sample_rate;
    }

    pub fn bufferedMs(self: *const PlaybackStream) u32 {
        const frames = if (self.shm_ring) |*sr| sr.bufferedFrames() else self.ring.bufferedFrames();
        return @intCast((frames * 1000) / device_sample_rate);
    }

    pub fn close(self: *PlaybackStream) void {
        self.active.store(false, .release);
        if (self.opus_dec) |*dec| {
            dec.deinit();
            self.opus_dec = null;
        }
        if (self.shm_ring) |*sr| {
            sr.close();
            self.shm_ring = null;
        }
        self.ring.clear();
    }
};

pub const CachedClip = struct {
    id: u32 = 0,
    format: proto.Format = .s16le,
    sample_rate: u32 = device_sample_rate,
    channels: u8 = 2,
    layout: proto.Layout = .stereo,
    stereo_pcm: []f32 = &.{},
};

pub const ClockStats = struct {
    played_pts_us: u64 = 0,
    buffered_ms: u32 = 0,
    underruns: u32 = 0,
    drops: u32 = 0,
};

/// Layer 2 playback engine & RT-safe stereo bus mixer.
pub const MixerEngine = struct {
    alloc: Allocator,
    streams: [max_streams]PlaybackStream = @splat(.{}),
    clips: [max_cached_clips]CachedClip = @splat(.{}),
    master_gain_bits: std.atomic.Value(u32) = .init(@bitCast(@as(f32, 1.0))),
    master_muted: std.atomic.Value(bool) = .init(false),
    enable_limiter: bool = true,
    sfx_stream_id: u32 = 0xFFFF_0001,

    pub fn init(alloc: Allocator) MixerEngine {
        return .{ .alloc = alloc };
    }

    pub fn deinit(self: *MixerEngine) void {
        for (&self.streams) |*s| s.close();
        for (&self.clips) |*c| {
            if (c.stereo_pcm.len > 0) self.alloc.free(c.stereo_pcm);
            c.stereo_pcm = &.{};
            c.id = 0;
        }
    }

    pub fn setMasterMuted(self: *MixerEngine, muted: bool) void {
        self.master_muted.store(muted, .release);
    }

    pub fn setMasterGain(self: *MixerEngine, gain: f32) void {
        self.master_gain_bits.store(@bitCast(std.math.clamp(gain, 0.0, 1.0)), .release);
    }

    pub fn findStream(self: *MixerEngine, stream_id: u32) ?*PlaybackStream {
        for (&self.streams) |*s| {
            if (s.active.load(.acquire) and s.stream_id == stream_id) return s;
        }
        return null;
    }

    pub fn hasActiveStreams(self: *const MixerEngine) bool {
        for (&self.streams) |*s| {
            if (s.active.load(.acquire)) return true;
        }
        return false;
    }

    pub fn openStream(
        self: *MixerEngine,
        stream_id: u32,
        format: proto.Format,
        sample_rate: u32,
        channels: u8,
        layout: proto.Layout,
    ) !*PlaybackStream {
        // Close existing stream with same ID if reopened.
        if (self.findStream(stream_id)) |existing| {
            existing.close();
        }
        for (&self.streams) |*s| {
            if (!s.active.load(.acquire)) {
                s.stream_id = stream_id;
                s.format = format;
                s.sample_rate = if (sample_rate == 0) device_sample_rate else sample_rate;
                s.channels = if (channels == 0) 2 else channels;
                s.layout = layout;
                s.setGain(1.0);
                s.setPan(0.0);
                s.paused.store(false, .release);
                s.muted.store(false, .release);
                s.played_frames.store(0, .release);
                s.base_pts_us.store(0, .release);
                s.has_base_pts.store(false, .release);
                s.ring.clear();
                s.ring.underruns.store(0, .release);
                s.ring.drops.store(0, .release);
                if (format == .opus) {
                    s.opus_dec = try opus.Decoder.init(device_sample_rate, s.channels);
                } else {
                    s.opus_dec = null;
                }
                s.active.store(true, .release);
                return s;
            }
        }
        return error.TooManyStreams;
    }

    pub fn openShmStream(self: *MixerEngine, stream_id: u32, shm_path: []const u8) !*PlaybackStream {
        var sr = try shm.ShmRing.openAndUnlink(shm_path);
        errdefer sr.close();

        if (self.findStream(stream_id)) |existing| {
            existing.close();
        }
        for (&self.streams) |*s| {
            if (!s.active.load(.acquire)) {
                s.stream_id = stream_id;
                s.format = if (sr.format == shm.fmt_f32le) .f32le else .s16le;
                s.sample_rate = sr.sample_rate;
                s.channels = sr.channels;
                s.layout = if (sr.channels == 1) .mono else .stereo;
                s.setGain(1.0);
                s.setPan(0.0);
                s.paused.store(false, .release);
                s.muted.store(false, .release);
                s.played_frames.store(0, .release);
                s.base_pts_us.store(0, .release);
                s.has_base_pts.store(false, .release);
                s.ring.clear();
                s.opus_dec = null;
                s.shm_ring = sr;
                s.active.store(true, .release);
                return s;
            }
        }
        return error.TooManyStreams;
    }

    pub fn closeStream(self: *MixerEngine, stream_id: u32) void {
        if (self.findStream(stream_id)) |s| s.close();
    }

    pub fn closeAll(self: *MixerEngine) void {
        for (&self.streams) |*s| s.close();
    }

    pub fn flushStream(self: *MixerEngine, stream_id: u32) void {
        if (self.findStream(stream_id)) |s| {
            if (s.shm_ring) |*sr| sr.clear() else s.ring.clear();
        }
    }

    pub fn clockStats(self: *MixerEngine, stream_id: u32) ?ClockStats {
        const s = self.findStream(stream_id) orelse return null;
        return .{
            .played_pts_us = s.playedPtsUs(),
            .buffered_ms = s.bufferedMs(),
            .underruns = s.ring.underruns.load(.monotonic),
            .drops = s.ring.drops.load(.monotonic),
        };
    }

    /// Decode wire payload (s16le / f32le / opus), downmix + resample to 48 kHz stereo,
    /// and push into the stream's lock-free ring buffer.
    pub fn writeEncoded(
        self: *MixerEngine,
        stream_id: u32,
        pts_us: u64,
        payload: []const u8,
    ) !usize {
        const s = self.findStream(stream_id) orelse return error.StreamNotFound;
        if (!s.has_base_pts.load(.acquire) and pts_us > 0) {
            s.base_pts_us.store(pts_us, .release);
            s.has_base_pts.store(true, .release);
        }

        const stereo = try self.decodeToStereo48k(s, payload);
        defer self.alloc.free(stereo);
        return s.ring.push(stereo);
    }

    /// Upload a cached one-shot SFX clip (`a=t`).
    pub fn uploadClip(
        self: *MixerEngine,
        clip_id: u32,
        format: proto.Format,
        sample_rate: u32,
        channels: u8,
        layout: proto.Layout,
        payload: []const u8,
    ) !void {
        var tmp: PlaybackStream = .{
            .format = format,
            .sample_rate = if (sample_rate == 0) device_sample_rate else sample_rate,
            .channels = if (channels == 0) 2 else channels,
            .layout = layout,
        };
        if (format == .opus) {
            tmp.opus_dec = try opus.Decoder.init(device_sample_rate, tmp.channels);
        }
        defer tmp.close();

        const stereo = try self.decodeToStereo48k(&tmp, payload);
        errdefer self.alloc.free(stereo);

        var slot: ?*CachedClip = null;
        for (&self.clips) |*c| {
            if (c.id == clip_id) {
                slot = c;
                break;
            }
            if (c.id == 0 and slot == null) slot = c;
        }
        const target = slot orelse return error.ClipCacheFull;
        if (target.stereo_pcm.len > 0) self.alloc.free(target.stereo_pcm);
        target.* = .{
            .id = clip_id,
            .format = format,
            .sample_rate = tmp.sample_rate,
            .channels = tmp.channels,
            .layout = layout,
            .stereo_pcm = stereo,
        };
    }

    /// Trigger a cached one-shot SFX clip (`a=u`) on a warm SFX bus stream.
    pub fn triggerClip(self: *MixerEngine, clip_id: u32, gain: f32, pan: f32) !usize {
        var clip: ?*const CachedClip = null;
        for (&self.clips) |*c| {
            if (c.id == clip_id and c.stereo_pcm.len > 0) {
                clip = c;
                break;
            }
        }
        const found = clip orelse return error.ClipNotFound;
        const s = self.findStream(self.sfx_stream_id) orelse
            try self.openStream(self.sfx_stream_id, .f32le, device_sample_rate, 2, .stereo);
        s.setGain(gain);
        s.setPan(pan);
        return s.ring.push(found.stereo_pcm);
    }

    fn decodeToStereo48k(self: *MixerEngine, s: *PlaybackStream, payload: []const u8) ![]f32 {
        var raw_f32: []f32 = undefined;
        var src_rate: u32 = s.sample_rate;

        switch (s.format) {
            .s16le => {
                const sample_count = payload.len / 2;
                raw_f32 = try self.alloc.alloc(f32, sample_count);
                for (0..sample_count) |i| {
                    const lo: u16 = payload[i * 2];
                    const hi: u16 = payload[i * 2 + 1];
                    const sample: i16 = @bitCast(lo | (hi << 8));
                    raw_f32[i] = @as(f32, @floatFromInt(sample)) / 32768.0;
                }
            },
            .f32le => {
                const sample_count = payload.len / 4;
                raw_f32 = try self.alloc.alloc(f32, sample_count);
                for (0..sample_count) |i| {
                    const bits = std.mem.readInt(u32, payload[i * 4 ..][0..4], .little);
                    raw_f32[i] = @bitCast(bits);
                }
            },
            .opus => {
                var dec = &(s.opus_dec orelse return error.OpusNotInitialized);
                const max_frames: usize = 5760; // 120 ms @ 48 kHz max Opus packet
                const tmp = try self.alloc.alloc(f32, max_frames * s.channels);
                defer self.alloc.free(tmp);
                const frames = try dec.decodeFloat(payload, tmp);
                raw_f32 = try self.alloc.dupe(f32, tmp[0 .. frames * s.channels]);
                src_rate = device_sample_rate;
            },
            .flac => return error.UnsupportedFormat,
        }
        defer self.alloc.free(raw_f32);

        const in_frames = raw_f32.len / @max(@as(usize, 1), s.channels);
        const stereo_in = try self.alloc.alloc(f32, in_frames * 2);
        const written = downmixToStereo(raw_f32, s.channels, s.layout, stereo_in);

        if (src_rate == device_sample_rate or written == 0) {
            return stereo_in;
        }
        defer self.alloc.free(stereo_in);

        // Linear interpolation resampler to 48 kHz.
        const out_frames: usize = @intCast((@as(u64, written) * device_sample_rate) / src_rate);
        if (out_frames == 0) return try self.alloc.alloc(f32, 0);
        const stereo_out = try self.alloc.alloc(f32, out_frames * 2);
        const ratio = @as(f64, @floatFromInt(written)) / @as(f64, @floatFromInt(out_frames));
        for (0..out_frames) |i| {
            const pos = @as(f64, @floatFromInt(i)) * ratio;
            const idx0: usize = @min(written - 1, @as(usize, @intFromFloat(pos)));
            const idx1: usize = @min(written - 1, idx0 + 1);
            const frac: f32 = @floatCast(pos - @as(f64, @floatFromInt(idx0)));
            stereo_out[i * 2] = stereo_in[idx0 * 2] * (1.0 - frac) + stereo_in[idx1 * 2] * frac;
            stereo_out[i * 2 + 1] = stereo_in[idx0 * 2 + 1] * (1.0 - frac) + stereo_in[idx1 * 2 + 1] * frac;
        }
        return stereo_out;
    }

    /// Real-time audio callback entry point! Wait-free, zero allocations.
    pub fn renderStereo(self: *MixerEngine, out_stereo: []f32) void {
        @memset(out_stereo, 0.0);
        if (self.master_muted.load(.acquire)) return;

        const master: f32 = @bitCast(self.master_gain_bits.load(.acquire));
        if (master <= 0.0) return;

        for (&self.streams) |*s| {
            if (!s.active.load(.acquire)) continue;
            if (s.paused.load(.acquire) or s.muted.load(.acquire)) continue;
            const g = s.getGain();
            if (g <= 0.0) continue;

            const pan = s.getPan();
            const gl = g * (if (pan > 0.0) (1.0 - pan) else 1.0);
            const gr = g * (if (pan < 0.0) (1.0 + pan) else 1.0);
            const got = if (s.shm_ring) |*sr|
                sr.pullStereoAdd(out_stereo, gl, gr)
            else
                s.ring.pullAdd(out_stereo, gl, gr);
            if (got > 0) {
                _ = s.played_frames.fetchAdd(got, .release);
            }
        }

        for (out_stereo) |*sample| {
            const scaled = sample.* * master;
            sample.* = if (self.enable_limiter) softLimit(scaled) else scaled;
        }
    }
};

/// Lock-free Single-Producer Single-Consumer mono f32 capture ring (Mic RT callback -> PTY thread).
pub const CaptureRing = struct {
    buf: [ring_capacity_frames]f32 = @splat(0),
    write_pos: std.atomic.Value(u64) = .init(0),
    read_pos: std.atomic.Value(u64) = .init(0),
    overruns: std.atomic.Value(u32) = .init(0),

    const mask: u64 = ring_capacity_frames - 1;

    pub fn clear(self: *CaptureRing) void {
        const w = self.write_pos.load(.acquire);
        self.read_pos.store(w, .release);
    }

    pub fn bufferedFrames(self: *const CaptureRing) usize {
        const w = self.write_pos.load(.acquire);
        const r = self.read_pos.load(.acquire);
        return @intCast(@min(@as(u64, ring_capacity_frames), w -| r));
    }

    /// Push captured mono f32 samples from OS mic RT callback (wait-free, drop-newest on full).
    pub fn push(self: *CaptureRing, samples: []const f32) usize {
        if (samples.len == 0) return 0;
        const w = self.write_pos.load(.monotonic);
        const r = self.read_pos.load(.acquire);
        const avail = ring_capacity_frames - @min(ring_capacity_frames, @as(usize, @intCast(w -| r)));
        const to_write = @min(samples.len, avail);
        if (to_write < samples.len) {
            _ = self.overruns.fetchAdd(1, .monotonic);
        }
        for (0..to_write) |i| {
            self.buf[@intCast((w + i) & mask)] = samples[i];
        }
        self.write_pos.store(w + to_write, .release);
        return to_write;
    }

    /// Pop exactly `dst.len` samples if available; returns true if a full frame was popped.
    pub fn popExact(self: *CaptureRing, dst: []f32) bool {
        const r = self.read_pos.load(.monotonic);
        const w = self.write_pos.load(.acquire);
        if (w -| r < dst.len) return false;
        for (0..dst.len) |i| {
            dst[i] = self.buf[@intCast((r + i) & mask)];
        }
        self.read_pos.store(r + dst.len, .release);
        return true;
    }

    /// Drop `n` oldest samples (used when W= capture credits hit 0 — Threat T4).
    pub fn dropOldest(self: *CaptureRing, n: usize) void {
        const r = self.read_pos.load(.monotonic);
        const w = self.write_pos.load(.acquire);
        const skip: u64 = @min(@as(u64, n), w -| r);
        self.read_pos.store(r + skip, .release);
    }
};

/// Compute RMS meter level (0..100) and simple energy VAD for a captured frame.
pub fn computeRmsAndVad(samples: []const f32) struct { level: u8, vad: bool } {
    if (samples.len == 0) return .{ .level = 0, .vad = false };
    var sum_sq: f64 = 0.0;
    for (samples) |s| sum_sq += @as(f64, s) * @as(f64, s);
    const rms = @sqrt(sum_sq / @as(f64, @floatFromInt(samples.len)));
    // Map -60 dBFS..0 dBFS onto 0..100
    const db = if (rms > 1e-6) 20.0 * std.math.log10(rms) else -60.0;
    const norm = std.math.clamp((db + 60.0) / 60.0, 0.0, 1.0);
    const level: u8 = @intFromFloat(@round(norm * 100.0));
    return .{ .level = level, .vad = rms > 0.012 };
}

/// Active microphone capture session state (credit-controlled per BEL2 §7).
pub const CaptureSession = struct {
    active: bool = false,
    stream_id: u32 = 0,
    format: proto.Format = .opus,
    seq: u32 = 0,
    credits: u32 = 0,
    pts_us: u64 = 0,
    ring: CaptureRing = .{},
    opus_enc: ?opus.Encoder = null,

    pub fn start(self: *CaptureSession, stream_id: u32, format: proto.Format, initial_credits: u16) !void {
        self.stop();
        if (format == .opus) {
            self.opus_enc = try opus.Encoder.init(device_sample_rate, 1, 24000);
        }
        self.stream_id = stream_id;
        self.format = format;
        self.seq = 0;
        self.credits = if (initial_credits == 0) 16 else initial_credits;
        self.pts_us = 0;
        self.ring.clear();
        self.active = true;
    }

    pub fn stop(self: *CaptureSession) void {
        self.active = false;
        if (self.opus_enc) |*enc| {
            enc.deinit();
            self.opus_enc = null;
        }
        self.ring.clear();
    }

    pub fn addCredits(self: *CaptureSession, w: u16) void {
        self.credits = @min(self.credits + w, 256);
    }

    /// Drain one 20ms (960-frame @ 48 kHz) capture packet if ready.
    /// Returns formatted `ESC _ A a=r ... ST` bytes (caller frees), or null if not ready/no credits.
    pub fn pollNextFrame(self: *CaptureSession, alloc: Allocator) !?[]u8 {
        if (!self.active) return null;
        const frame_samples: usize = 960; // 20 ms @ 48 kHz
        if (self.ring.bufferedFrames() < frame_samples) return null;

        // Threat T4: never deadlock PTY stdin when credits hit 0 — drop oldest.
        if (self.credits == 0) {
            self.ring.dropOldest(frame_samples);
            return null;
        }

        var pcm: [frame_samples]f32 = undefined;
        if (!self.ring.popExact(&pcm)) return null;

        const stats = computeRmsAndVad(&pcm);
        self.seq += 1;
        self.credits -= 1;
        const frame_pts = self.pts_us;
        self.pts_us += 20_000;

        if (self.format == .opus) {
            var enc_buf: [512]u8 = undefined;
            const n = try self.opus_enc.?.encodeFloat(&pcm, frame_samples, &enc_buf);
            return try proto.formatCaptureFrame(
                alloc,
                self.stream_id,
                self.seq,
                frame_pts,
                .opus,
                stats.level,
                stats.vad,
                enc_buf[0..n],
            );
        } else {
            var s16_buf: [frame_samples * 2]u8 = undefined;
            for (pcm, 0..) |sample, i| {
                const clamped = std.math.clamp(sample, -1.0, 1.0);
                const s: i16 = @intFromFloat(@round(clamped * 32767.0));
                std.mem.writeInt(i16, s16_buf[i * 2 ..][0..2], s, .little);
            }
            return try proto.formatCaptureFrame(
                alloc,
                self.stream_id,
                self.seq,
                frame_pts,
                .s16le,
                stats.level,
                stats.vad,
                &s16_buf,
            );
        }
    }
};

// -----------------------------------------------------------------------------
// Unit Tests
// -----------------------------------------------------------------------------

test "ITU 5.1 downmix, mixer pan, mute, and 64-stream ear-safety limiter" {
    const alloc = std.testing.allocator;

    // 1. 5.1 -> 2.0 ITU-R BS.775 downmix
    const in51 = [_]f32{ 0.2, 0.4, 0.5, 1.0, 0.1, 0.3 };
    var out20: [2]f32 = .{ 0, 0 };
    _ = downmixToStereo(&in51, 6, .surround_5_1, &out20);
    try std.testing.expectApproxEqAbs(@as(f32, 0.2 + 0.70710678 * 0.5 + 0.70710678 * 0.1), out20[0], 1e-5);
    try std.testing.expectApproxEqAbs(@as(f32, 0.4 + 0.70710678 * 0.5 + 0.70710678 * 0.3), out20[1], 1e-5);

    // 2. Multi-stream mixer + pan + master mute + clipping safety
    const eng = try alloc.create(MixerEngine);
    defer alloc.destroy(eng);
    // Initialize in place without a large by-value return on the stack.
    eng.* = .{ .alloc = alloc };
    defer eng.deinit();

    const s1 = try eng.openStream(1, .f32le, 48000, 2, .stereo);
    s1.setGain(0.5);
    s1.setPan(-1.0); // hard left
    const s2 = try eng.openStream(2, .f32le, 48000, 2, .stereo);
    s2.setGain(1.0);
    s2.setPan(1.0); // hard right

    const f_a = [_]f32{ 0.4, 0.4, 0.4, 0.4 };
    const f_b = [_]f32{ 0.2, 0.2, 0.2, 0.2 };
    _ = try eng.writeEncoded(1, 0, std.mem.sliceAsBytes(&f_a));
    _ = try eng.writeEncoded(2, 0, std.mem.sliceAsBytes(&f_b));

    var out: [4]f32 = undefined;
    eng.renderStereo(&out);
    try std.testing.expectApproxEqAbs(@as(f32, 0.2), out[0], 1e-5);
    try std.testing.expectApproxEqAbs(@as(f32, 0.2), out[1], 1e-5);

    // 3. 64 full-scale streams must stay safely bounded <= 1.0
    eng.closeAll();
    const blast = [_]f32{ 1.0, -1.0, 1.0, -1.0 };
    try std.testing.expectEqual(@as(usize, 64), max_streams);
    for (1..65) |id| {
        _ = try eng.openStream(@intCast(id), .f32le, 48000, 2, .stereo);
        _ = try eng.writeEncoded(@intCast(id), 0, std.mem.sliceAsBytes(&blast));
    }
    try std.testing.expectError(error.TooManyStreams, eng.openStream(65, .f32le, 48000, 2, .stereo));
    eng.renderStereo(&out);
    try std.testing.expect(out[0] > 0.85 and out[0] <= 1.0);
    try std.testing.expect(out[1] < -0.85 and out[1] >= -1.0);

    // The clip bus shares the same pool and can use the last slot, not a fixed index.
    try eng.uploadClip(100, .f32le, 48000, 2, .stereo, std.mem.sliceAsBytes(&blast));
    try std.testing.expectError(error.TooManyStreams, eng.triggerClip(100, 1.0, 0.0));
    eng.closeStream(64);
    try std.testing.expectEqual(@as(usize, 2), try eng.triggerClip(100, 1.0, 0.0));
    try std.testing.expect(eng.findStream(eng.sfx_stream_id).? == &eng.streams[63]);
    try std.testing.expectEqual(@as(usize, 2), try eng.triggerClip(100, 1.0, 0.0));
    try std.testing.expectError(error.TooManyStreams, eng.openStream(65, .f32le, 48000, 2, .stereo));
}

test "opus encode/decode roundtrip when enabled" {
    if (!opus.enabled) return;
    var enc = try opus.Encoder.init(48000, 1, 24000);
    defer enc.deinit();
    var dec = try opus.Decoder.init(48000, 1);
    defer dec.deinit();

    var sine: [960]f32 = undefined;
    for (&sine, 0..) |*s, i| {
        s.* = 0.5 * @sin(2.0 * std.math.pi * 440.0 * @as(f32, @floatFromInt(i)) / 48000.0);
    }
    var pkt: [256]u8 = undefined;
    const pkt_len = try enc.encodeFloat(&sine, 960, &pkt);
    try std.testing.expect(pkt_len > 2 and pkt_len < 120);

    var decoded: [960]f32 = undefined;
    const n = try dec.decodeFloat(pkt[0..pkt_len], &decoded);
    try std.testing.expectEqual(@as(usize, 960), n);
}
