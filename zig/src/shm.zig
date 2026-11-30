//! BEL2 Layer 2 — Zero-Copy POSIX Shared Memory (`t=s`) Lock-Free SPSC Ring Reader.
//!
//! ABI-identical to `bel2_shm_header_t` in `reference/bel2.h` (3 x 64-byte cache lines).
//! Unlinks the POSIX SHM object immediately after `mmap()` per security model §T6.
//!
//! Copyright (c) 2026 Jonathan Taylor
//! License: Zlib (see LICENSE)

const std = @import("std");
const proto = @import("proto.zig");

const c = std.c;

extern "c" fn shm_open(name: [*:0]const u8, oflag: c_int, ...) c_int;
extern "c" fn shm_unlink(name: [*:0]const u8) c_int;
extern "c" fn mmap(addr: ?*anyopaque, len: usize, prot: c_int, flags: c_int, fd: c_int, offset: i64) ?*anyopaque;
extern "c" fn munmap(addr: *anyopaque, len: usize) c_int;

const PROT_RW: c_int = 0x1 | 0x2; // PROT_READ | PROT_WRITE (POSIX macOS & Linux)
const MAP_SHARED: c_int = 0x0001;
const MAP_FAILED_PTR: *anyopaque = @ptrFromInt(~@as(usize, 0));

pub const fmt_s16le: u32 = 1;
pub const fmt_f32le: u32 = 2;

pub const ShmHeader = extern struct {
    // Cache line 0 (immutable after open)
    magic: u32,
    version: u32,
    format: u32,
    sample_rate: u32,
    channels: u32,
    ring_bytes: u32,
    flags: u32,
    channel_layout: u32,
    pad0: [4]u64,

    // Cache line 1 (producer-owned)
    write_pos: u64,
    write_pts_us: u64,
    pad1: [6]u64,

    // Cache line 2 (consumer-owned)
    read_pos: u64,
    played_pts_us: u64,
    underruns: u32,
    overruns: u32,
    pad2: [5]u64,
};

comptime {
    if (@sizeOf(ShmHeader) != 192) {
        @compileError("ShmHeader must be exactly 192 bytes (3 cache lines)");
    }
}

pub const ShmRing = struct {
    base: [*]align(8) u8,
    map_len: usize,
    ring_bytes: u32,
    format: u32,
    channels: u8,
    sample_rate: u32,

    pub fn header(self: *const ShmRing) *ShmHeader {
        return @ptrCast(@alignCast(self.base));
    }

    pub fn dataPtr(self: *const ShmRing) [*]const u8 {
        return self.base + @sizeOf(ShmHeader);
    }

    /// Open a client-created POSIX SHM ring, validate header, mmap(), and immediately unlink().
    pub fn openAndUnlink(path: []const u8) !ShmRing {
        if (!proto.validateShmPath(path)) return error.InvalidShmPath;

        var name_buf: [proto.max_shm_name_bytes + 1]u8 = undefined;
        @memcpy(name_buf[0..path.len], path);
        name_buf[path.len] = 0;
        const c_name: [*:0]const u8 = @ptrCast(&name_buf);

        const fd = shm_open(c_name, @bitCast(c.O{ .ACCMODE = .RDWR }));
        if (fd < 0) return error.ShmOpenFailed;
        defer _ = c.close(fd);
        // Unlink immediately after opening fd (security model §T6: zero leaks on crash).
        _ = shm_unlink(c_name);

        var st: c.Stat = undefined;
        if (c.fstat(fd, &st) != 0) return error.ShmStatFailed;
        if (st.size < @sizeOf(ShmHeader)) return error.ShmTooSmall;
        const map_len: usize = @intCast(st.size);

        const ptr = mmap(null, map_len, PROT_RW, MAP_SHARED, fd, 0) orelse return error.ShmMmapFailed;
        if (ptr == MAP_FAILED_PTR) return error.ShmMmapFailed;
        errdefer _ = munmap(ptr, map_len);

        const base: [*]align(8) u8 = @ptrCast(@alignCast(ptr));
        const hdr: *const ShmHeader = @ptrCast(@alignCast(base));
        if (hdr.magic != proto.shm_magic or hdr.version != proto.protocol_version) {
            return error.ShmInvalidHeader;
        }
        if (hdr.ring_bytes == 0 or (hdr.ring_bytes & (hdr.ring_bytes - 1)) != 0) {
            return error.ShmInvalidRingSize;
        }
        if (@sizeOf(ShmHeader) + @as(usize, hdr.ring_bytes) > map_len) {
            return error.ShmTooSmall;
        }
        if (hdr.format != fmt_s16le and hdr.format != fmt_f32le) {
            return error.ShmUnsupportedFormat;
        }
        if (hdr.channels == 0 or hdr.channels > 8) {
            return error.ShmUnsupportedChannels;
        }

        return .{
            .base = base,
            .map_len = map_len,
            .ring_bytes = hdr.ring_bytes,
            .format = hdr.format,
            .channels = @intCast(hdr.channels),
            .sample_rate = if (hdr.sample_rate == 0) 48000 else hdr.sample_rate,
        };
    }

    pub fn close(self: *ShmRing) void {
        _ = munmap(@ptrCast(self.base), self.map_len);
        self.* = undefined;
    }

    pub fn clear(self: *ShmRing) void {
        const hdr = self.header();
        const w = @atomicLoad(u64, &hdr.write_pos, .acquire);
        @atomicStore(u64, &hdr.read_pos, w, .release);
    }

    pub fn bufferedFrames(self: *const ShmRing) u64 {
        const hdr = self.header();
        const w = @atomicLoad(u64, &hdr.write_pos, .acquire);
        const r = @atomicLoad(u64, &hdr.read_pos, .acquire);
        const bytes_per_sample: u64 = if (self.format == fmt_f32le) 4 else 2;
        const frame_bytes: u64 = bytes_per_sample * self.channels;
        return (w -| r) / frame_bytes;
    }

    /// Wait-free RT audio callback pull: reads PCM directly from SHM ring,
    /// mixes stereo into `dst_stereo`, and atomically updates `read_pos` + `played_pts_us`.
    pub fn pullStereoAdd(self: *ShmRing, dst_stereo: []f32, gain_l: f32, gain_r: f32) usize {
        const want_frames = dst_stereo.len / 2;
        if (want_frames == 0) return 0;

        const hdr = self.header();
        const bytes_per_sample: usize = if (self.format == fmt_f32le) 4 else 2;
        const frame_bytes: usize = bytes_per_sample * self.channels;
        const mask: u64 = @as(u64, self.ring_bytes) - 1;

        const r = @atomicLoad(u64, &hdr.read_pos, .monotonic);
        const w = @atomicLoad(u64, &hdr.write_pos, .acquire);
        const avail_bytes: usize = @intCast(@min(@as(u64, want_frames * frame_bytes), w -| r));
        const avail_frames = avail_bytes / frame_bytes;
        if (avail_frames == 0) return 0;

        const ring = self.dataPtr();
        for (0..avail_frames) |fi| {
            const foff = r + @as(u64, fi * frame_bytes);
            const fl = readSample(ring, mask, foff, self.format);
            const fr = if (self.channels >= 2)
                readSample(ring, mask, foff + bytes_per_sample, self.format)
            else
                fl;
            dst_stereo[fi * 2] += fl * gain_l;
            dst_stereo[fi * 2 + 1] += fr * gain_r;
        }

        const new_r = r + @as(u64, avail_frames * frame_bytes);
        @atomicStore(u64, &hdr.read_pos, new_r, .release);

        // Update atomic played_pts_us for zero-cost client A/V lip-sync.
        const total_frames_played = new_r / frame_bytes;
        const pts_us = (total_frames_played * 1_000_000) / self.sample_rate;
        @atomicStore(u64, &hdr.played_pts_us, pts_us, .release);

        if (avail_frames < want_frames) {
            _ = @atomicRmw(u32, &hdr.underruns, .Add, 1, .monotonic);
        }
        return avail_frames;
    }

    inline fn readSample(ring: [*]const u8, mask: u64, byte_pos: u64, fmt: u32) f32 {
        if (fmt == fmt_f32le) {
            var b: [4]u8 = undefined;
            inline for (0..4) |k| b[k] = ring[@intCast((byte_pos + k) & mask)];
            return @bitCast(std.mem.readInt(u32, &b, .little));
        } else {
            const lo: u16 = ring[@intCast(byte_pos & mask)];
            const hi: u16 = ring[@intCast((byte_pos + 1) & mask)];
            const s: i16 = @bitCast(lo | (hi << 8));
            return @as(f32, @floatFromInt(s)) / 32768.0;
        }
    }
};

test "POSIX SHM ring roundtrip and immediate unlink" {
    const path = "/bel2-zig-unit-test";
    const ring_bytes: u32 = 4096;
    const total_len: usize = @sizeOf(ShmHeader) + ring_bytes;

    // Producer creates and fills SHM object.
    const fd = shm_open(path, @bitCast(c.O{ .ACCMODE = .RDWR, .CREAT = true }), @as(c.mode_t, 0o600));
    if (fd < 0) return; // Skip cleanly if sandbox forbids shm_open
    defer _ = c.close(fd);
    try std.testing.expectEqual(@as(c_int, 0), c.ftruncate(fd, @intCast(total_len)));

    const ptr = mmap(null, total_len, PROT_RW, MAP_SHARED, fd, 0) orelse return error.ShmMmapFailed;
    try std.testing.expect(ptr != MAP_FAILED_PTR);
    defer _ = munmap(ptr, total_len);

    const base: [*]u8 = @ptrCast(ptr);
    @memset(base[0..total_len], 0);
    const hdr: *ShmHeader = @ptrCast(@alignCast(base));
    hdr.magic = proto.shm_magic;
    hdr.version = proto.protocol_version;
    hdr.format = fmt_f32le;
    hdr.sample_rate = 48000;
    hdr.channels = 2;
    hdr.ring_bytes = ring_bytes;

    // Write 4 stereo f32 frames = {0.5, -0.5}
    const samples = [_]f32{ 0.5, -0.5, 0.5, -0.5, 0.5, -0.5, 0.5, -0.5 };
    @memcpy(base[@sizeOf(ShmHeader)..][0 .. samples.len * 4], std.mem.sliceAsBytes(&samples));
    @atomicStore(u64, &hdr.write_pos, samples.len * 4, .release);

    // Consumer opens + unlinks immediately, then pulls wait-free.
    var ring = try ShmRing.openAndUnlink(path);
    defer ring.close();

    var out: [8]f32 = @splat(0);
    const got = ring.pullStereoAdd(&out, 1.0, 1.0);
    try std.testing.expectEqual(@as(usize, 4), got);
    try std.testing.expectApproxEqAbs(@as(f32, 0.5), out[0], 1e-5);
    try std.testing.expectApproxEqAbs(@as(f32, -0.5), out[1], 1e-5);
    try std.testing.expectEqual(@as(u64, samples.len * 4), @atomicLoad(u64, &hdr.read_pos, .acquire));
}
