//! BEL2 Layer 1 — Pure-Zig Protocol Parser, Sanitizer, State Tracker & Formatter.
//!
//! Zero external dependencies, zero OS audio calls, zero threads.
//! Designed as a direct 1-to-1 drop-in for `libghostty-vt` (`src/terminal/bel2/`).
//!
//! Copyright (c) 2026 Jonathan Taylor
//! License: Zlib (see LICENSE)

const std = @import("std");
const Allocator = std.mem.Allocator;

pub const protocol_version: u8 = 1;
pub const default_max_payload_bytes: usize = 64 * 1024;
pub const max_caption_bytes: usize = 1024;
pub const max_shm_name_bytes: usize = 128;
pub const shm_magic: u32 = 0x42454C32; // "BEL2"

pub const Action = enum {
    query, // a=q
    open, // a=o
    write, // a=w
    capture, // a=r (terminal -> client)
    subtitle, // a=s
    upload, // a=t
    trigger, // a=u
    control, // a=p
    flush, // a=x
    clock, // a=k
    credit, // a=b
    close, // a=c
    continuation, // m=0|1 without a=
    reply, // OK / ERR reply without a=

    pub fn fromByte(b: u8) ?Action {
        return switch (b) {
            'q' => .query,
            'o' => .open,
            'w' => .write,
            'r' => .capture,
            's' => .subtitle,
            't' => .upload,
            'u' => .trigger,
            'p' => .control,
            'x' => .flush,
            'k' => .clock,
            'b' => .credit,
            'c' => .close,
            else => null,
        };
    }

    pub fn toByte(self: Action) ?u8 {
        return switch (self) {
            .query => 'q',
            .open => 'o',
            .write => 'w',
            .capture => 'r',
            .subtitle => 's',
            .upload => 't',
            .trigger => 'u',
            .control => 'p',
            .flush => 'x',
            .clock => 'k',
            .credit => 'b',
            .close => 'c',
            .continuation, .reply => null,
        };
    }
};

pub const Direction = enum(u8) {
    out = 0,
    in = 1,
    duplex = 2,
    all = 3, // d=A on a=c

    pub fn parse(s: []const u8) ?Direction {
        if (std.mem.eql(u8, s, "out")) return .out;
        if (std.mem.eql(u8, s, "in")) return .in;
        if (std.mem.eql(u8, s, "duplex")) return .duplex;
        if (std.mem.eql(u8, s, "A")) return .all;
        return null;
    }
};

pub const Format = enum(u8) {
    s16le = 0,
    f32le = 1,
    opus = 2,
    flac = 3,

    pub fn parse(s: []const u8) ?Format {
        if (std.mem.eql(u8, s, "s16le")) return .s16le;
        if (std.mem.eql(u8, s, "f32le")) return .f32le;
        if (std.mem.eql(u8, s, "opus")) return .opus;
        if (std.mem.eql(u8, s, "flac")) return .flac;
        return null;
    }

    pub fn name(self: Format) []const u8 {
        return switch (self) {
            .s16le => "s16le",
            .f32le => "f32le",
            .opus => "opus",
            .flac => "flac",
        };
    }
};

pub const Layout = enum(u8) {
    default = 0,
    mono = 1,
    stereo = 2,
    surround_5_1 = 3,
    surround_7_1 = 4,
    foa = 5,
    discrete = 6,

    pub fn parse(s: []const u8) ?Layout {
        if (std.mem.eql(u8, s, "mono")) return .mono;
        if (std.mem.eql(u8, s, "stereo")) return .stereo;
        if (std.mem.eql(u8, s, "5.1")) return .surround_5_1;
        if (std.mem.eql(u8, s, "7.1")) return .surround_7_1;
        if (std.mem.eql(u8, s, "foa")) return .foa;
        if (std.mem.eql(u8, s, "discrete")) return .discrete;
        return null;
    }

    pub fn expectedChannels(self: Layout) ?u8 {
        return switch (self) {
            .mono => 1,
            .stereo => 2,
            .surround_5_1 => 6,
            .surround_7_1 => 8,
            .foa => 4,
            .default, .discrete => null,
        };
    }
};

pub const Transport = enum(u8) {
    direct = 0, // t=d
    shm = 1, // t=s

    pub fn parse(s: []const u8) ?Transport {
        if (std.mem.eql(u8, s, "d")) return .direct;
        if (std.mem.eql(u8, s, "s")) return .shm;
        return null;
    }
};

pub const DspFlags = packed struct(u8) {
    aec: bool = false,
    ns: bool = false,
    agc: bool = false,
    _pad: u5 = 0,

    pub fn parse(s: []const u8) DspFlags {
        var flags: DspFlags = .{};
        var it = std.mem.splitScalar(u8, s, '+');
        while (it.next()) |tok| {
            if (std.mem.eql(u8, tok, "aec")) flags.aec = true;
            if (std.mem.eql(u8, tok, "ns")) flags.ns = true;
            if (std.mem.eql(u8, tok, "agc")) flags.agc = true;
        }
        return flags;
    }
};

pub const Quiet = enum(u8) {
    all = 0,
    errors_only = 1,
    none = 2,
};

pub const PlayState = enum(u8) {
    unchanged = 0,
    playing = 1,
    paused = 2,
};

pub const Command = struct {
    action: Action = .reply,
    stream_id: u32 = 0,
    seq: u32 = 0,
    pts_us: u64 = 0,
    duration_ms: u32 = 0,
    sample_rate: u32 = 48000,
    channels: u8 = 2,
    layout: Layout = .default,
    format: Format = .s16le,
    direction: Direction = .out,
    transport: Transport = .direct,
    quiet: Quiet = .all,
    dsp: DspFlags = .{},
    credits: u16 = 0,
    latency_ms: u16 = 40,
    gain: f32 = 1.0,
    has_gain: bool = false,
    pan: f32 = 0.0,
    has_pan: bool = false,
    play_state: PlayState = .unchanged,
    muted: ?bool = null,
    final: bool = true,
    more: bool = false,
    level: u8 = 0,
    vad: bool = false,
    /// Decoded binary payload (Opus/PCM/SHM path/sanitized UTF-8 caption).
    payload: []const u8 = &.{},
    /// Optional BCP-47 language tag (`l=`).
    lang: []const u8 = &.{},
    /// Optional speaker label (`k=`).
    speaker: []const u8 = &.{},
    /// For reply frames (`OK` or `ERR:...`).
    reply_text: []const u8 = &.{},
};

pub const ParseError = error{
    EmptyControl,
    InvalidKeyValue,
    InvalidAction,
    InvalidNumber,
    InvalidFormat,
    InvalidDirection,
    InvalidLayout,
    ChannelLayoutMismatch,
    InvalidTransport,
    InvalidBase64,
    InvalidShmPath,
    PayloadTooLarge,
    OutOfMemory,
};

/// Validate a POSIX SHM object path per BEL2 security model §T6:
/// Must begin with `/`, contain no subsequent `/`, no `..`, no control bytes.
pub fn validateShmPath(path: []const u8) bool {
    if (path.len < 2 or path.len > max_shm_name_bytes) return false;
    if (path[0] != '/') return false;
    var prev_dot = false;
    for (path[1..]) |ch| {
        if (ch == '/' or ch == '\\' or ch < 0x20 or ch == 0x7f) return false;
        if (ch == '.') {
            if (prev_dot) return false;
            prev_dot = true;
        } else {
            prev_dot = false;
        }
    }
    return true;
}

/// Sanitize untrusted subtitle/caption UTF-8 text per BEL2 security model §T7:
/// Strips C0/C1/ESC control characters (preserving `\n`), caps length to `max_caption_bytes`.
pub fn sanitizeCaption(alloc: Allocator, raw: []const u8) Allocator.Error![]u8 {
    var out: std.ArrayList(u8) = .empty;
    errdefer out.deinit(alloc);

    var i: usize = 0;
    while (i < raw.len and out.items.len < max_caption_bytes) {
        const b = raw[i];
        // Strip ESC sequences (ESC [ ... final) or raw ESC.
        if (b == 0x1b) {
            i += 1;
            if (i < raw.len and raw[i] == '[') {
                i += 1;
                while (i < raw.len and !(raw[i] >= 0x40 and raw[i] <= 0x7e)) : (i += 1) {}
                if (i < raw.len) i += 1;
            }
            continue;
        }
        // Strip UTF-8 encoded C1 controls (U+0080..U+009F => 0xC2 0x80..0x9F).
        if (b == 0xc2 and i + 1 < raw.len and raw[i + 1] >= 0x80 and raw[i + 1] <= 0x9f) {
            i += 2;
            continue;
        }
        if (b == '\n' or (b >= 0x20 and b != 0x7f)) {
            try out.append(alloc, b);
        }
        i += 1;
    }
    return out.toOwnedSlice(alloc);
}

pub const OwnedCommand = struct {
    cmd: Command,
    owned_payload: ?[]u8 = null,
    owned_lang: ?[]u8 = null,
    owned_speaker: ?[]u8 = null,
    owned_reply: ?[]u8 = null,

    pub fn deinit(self: *OwnedCommand, alloc: Allocator) void {
        if (self.owned_payload) |p| alloc.free(p);
        if (self.owned_lang) |l| alloc.free(l);
        if (self.owned_speaker) |s| alloc.free(s);
        if (self.owned_reply) |r| alloc.free(r);
        self.* = undefined;
    }
};

/// Parse the body of a BEL2 APC frame (everything AFTER `ESC _ A` and BEFORE `ESC \`).
pub fn parseBody(alloc: Allocator, body: []const u8, max_payload_bytes: usize) ParseError!OwnedCommand {
    var owned: OwnedCommand = .{ .cmd = .{} };
    errdefer owned.deinit(alloc);

    const semi_idx = std.mem.indexOfScalar(u8, body, ';');
    const control = if (semi_idx) |idx| body[0..idx] else body;
    const raw_payload: []const u8 = if (semi_idx) |idx| body[idx + 1 ..] else &.{};

    if (control.len == 0) return error.EmptyControl;

    var has_action = false;
    var has_more = false;
    var channels_explicit = false;

    var it = std.mem.splitScalar(u8, control, ',');
    while (it.next()) |pair| {
        if (pair.len == 0) continue;
        const eq = std.mem.indexOfScalar(u8, pair, '=') orelse return error.InvalidKeyValue;
        const key = pair[0..eq];
        const val = pair[eq + 1 ..];
        if (key.len != 1) continue; // Forward-compat: ignore unknown multi-char keys

        switch (key[0]) {
            'a' => {
                if (val.len != 1) return error.InvalidAction;
                owned.cmd.action = Action.fromByte(val[0]) orelse return error.InvalidAction;
                has_action = true;
            },
            'i' => owned.cmd.stream_id = std.fmt.parseInt(u32, val, 10) catch return error.InvalidNumber,
            'n' => owned.cmd.seq = std.fmt.parseInt(u32, val, 10) catch return error.InvalidNumber,
            'T' => owned.cmd.pts_us = std.fmt.parseInt(u64, val, 10) catch return error.InvalidNumber,
            'D' => owned.cmd.duration_ms = std.fmt.parseInt(u32, val, 10) catch return error.InvalidNumber,
            'r' => owned.cmd.sample_rate = std.fmt.parseInt(u32, val, 10) catch return error.InvalidNumber,
            'c' => {
                owned.cmd.channels = std.fmt.parseInt(u8, val, 10) catch return error.InvalidNumber;
                channels_explicit = true;
            },
            'y' => owned.cmd.layout = Layout.parse(val) orelse return error.InvalidLayout,
            'f' => owned.cmd.format = Format.parse(val) orelse return error.InvalidFormat,
            'd' => owned.cmd.direction = Direction.parse(val) orelse return error.InvalidDirection,
            't' => owned.cmd.transport = Transport.parse(val) orelse return error.InvalidTransport,
            'q' => {
                const q = std.fmt.parseInt(u8, val, 10) catch return error.InvalidNumber;
                owned.cmd.quiet = switch (q) {
                    0 => .all,
                    1 => .errors_only,
                    2 => .none,
                    else => return error.InvalidNumber,
                };
            },
            'E' => owned.cmd.dsp = DspFlags.parse(val),
            'W' => owned.cmd.credits = std.fmt.parseInt(u16, val, 10) catch return error.InvalidNumber,
            'l' => {
                // `l=` is latency_ms on a=o, or BCP-47 lang on a=s.
                if (std.fmt.parseInt(u16, val, 10)) |ms| {
                    owned.cmd.latency_ms = ms;
                } else |_| {
                    if (owned.owned_lang) |old| alloc.free(old);
                    owned.owned_lang = try alloc.dupe(u8, val);
                    owned.cmd.lang = owned.owned_lang.?;
                }
            },
            'k' => {
                if (owned.owned_speaker) |old| alloc.free(old);
                owned.owned_speaker = try sanitizeCaption(alloc, val);
                owned.cmd.speaker = owned.owned_speaker.?;
            },
            'g' => {
                const g = std.fmt.parseFloat(f32, val) catch return error.InvalidNumber;
                owned.cmd.gain = std.math.clamp(g, 0.0, 1.0);
                owned.cmd.has_gain = true;
            },
            'P' => {
                const p = std.fmt.parseFloat(f32, val) catch return error.InvalidNumber;
                owned.cmd.pan = std.math.clamp(p, -1.0, 1.0);
                owned.cmd.has_pan = true;
            },
            'S' => {
                if (std.mem.eql(u8, val, "play")) owned.cmd.play_state = .playing;
                if (std.mem.eql(u8, val, "pause")) owned.cmd.play_state = .paused;
            },
            'M' => owned.cmd.muted = std.mem.eql(u8, val, "1"),
            'F' => owned.cmd.final = !std.mem.eql(u8, val, "0"),
            'm' => {
                owned.cmd.more = std.mem.eql(u8, val, "1");
                has_more = true;
            },
            'L' => owned.cmd.level = std.fmt.parseInt(u8, val, 10) catch return error.InvalidNumber,
            'V' => owned.cmd.vad = std.mem.eql(u8, val, "1"),
            else => {}, // Forward-compat: ignore unknown keys
        }
    }

    if (!has_action) {
        owned.cmd.action = if (has_more) .continuation else .reply;
    }

    // Validate channel count vs optional multi-channel layout on a=o.
    if (owned.cmd.action == .open) {
        if (owned.cmd.layout.expectedChannels()) |expected| {
            if (!channels_explicit) {
                owned.cmd.channels = expected;
            } else if (owned.cmd.channels != expected) {
                return error.ChannelLayoutMismatch;
            }
        }
    }

    if (raw_payload.len > 0) {
        if (owned.cmd.action == .reply) {
            owned.owned_reply = try alloc.dupe(u8, raw_payload);
            owned.cmd.reply_text = owned.owned_reply.?;
        } else {
            const decoded_len = std.base64.standard.Decoder.calcSizeForSlice(raw_payload) catch
                return error.InvalidBase64;
            if (decoded_len > max_payload_bytes) return error.PayloadTooLarge;

            const buf = try alloc.alloc(u8, decoded_len);
            errdefer alloc.free(buf);
            std.base64.standard.Decoder.decode(buf, raw_payload) catch return error.InvalidBase64;

            if (owned.cmd.action == .open and owned.cmd.transport == .shm) {
                if (!validateShmPath(buf)) return error.InvalidShmPath;
                owned.owned_payload = buf;
                owned.cmd.payload = buf;
            } else if (owned.cmd.action == .subtitle) {
                const clean = try sanitizeCaption(alloc, buf);
                alloc.free(buf);
                owned.owned_payload = clean;
                owned.cmd.payload = clean;
            } else {
                owned.owned_payload = buf;
                owned.cmd.payload = buf;
            }
        }
    }

    return owned;
}

/// Streaming byte-level splitter for a raw PTY stdout byte stream.
/// Separates normal VT bytes (passed straight through to the host terminal) from
/// complete `ESC _ A ... ESC \` BEL2 APC frames (passed to Layer 1 parser).
pub const StreamSplitter = struct {
    state: State = .normal,
    apc_buf: std.ArrayList(u8) = .empty,
    max_apc_bytes: usize = 128 * 1024,

    const State = enum {
        normal,
        seen_esc,
        seen_apc, // ESC _
        in_bel2, // ESC _ A ...
        in_bel2_esc, // ESC _ A ... ESC
    };

    pub fn deinit(self: *StreamSplitter, alloc: Allocator) void {
        self.apc_buf.deinit(alloc);
    }

    /// Feed raw stdout bytes. Calls `on_passthrough(bytes)` for non-BEL2 bytes
    /// and `on_bel2_body(body)` for each complete `ESC _ A <body> ESC \` frame.
    pub fn feed(
        self: *StreamSplitter,
        alloc: Allocator,
        input: []const u8,
        ctx: anytype,
        comptime on_passthrough: fn (@TypeOf(ctx), []const u8) anyerror!void,
        comptime on_bel2_body: fn (@TypeOf(ctx), []const u8) anyerror!void,
    ) !void {
        var pass_start: usize = 0;

        for (input, 0..) |b, i| {
            switch (self.state) {
                .normal => {
                    if (b == 0x1b) {
                        if (i > pass_start) try on_passthrough(ctx, input[pass_start..i]);
                        self.state = .seen_esc;
                    }
                },
                .seen_esc => {
                    if (b == '_') {
                        self.state = .seen_apc;
                    } else {
                        try on_passthrough(ctx, "\x1b");
                        if (b == 0x1b) {
                            self.state = .seen_esc;
                        } else {
                            pass_start = i;
                            self.state = .normal;
                        }
                    }
                },
                .seen_apc => {
                    if (b == 'A') {
                        self.apc_buf.clearRetainingCapacity();
                        self.state = .in_bel2;
                    } else {
                        // Not BEL2 (e.g. ESC _ G Kitty Graphics) — pass straight through!
                        try on_passthrough(ctx, "\x1b_");
                        if (b == 0x1b) {
                            self.state = .seen_esc;
                        } else {
                            pass_start = i;
                            self.state = .normal;
                        }
                    }
                },
                .in_bel2 => {
                    if (b == 0x1b) {
                        self.state = .in_bel2_esc;
                    } else if (b == 0x18 or b == 0x1a) {
                        // CAN / SUB aborts APC (matching Ghostty #14812!)
                        self.apc_buf.clearRetainingCapacity();
                        pass_start = i + 1;
                        self.state = .normal;
                    } else if (self.apc_buf.items.len < self.max_apc_bytes) {
                        try self.apc_buf.append(alloc, b);
                    }
                },
                .in_bel2_esc => {
                    if (b == '\\') {
                        try on_bel2_body(ctx, self.apc_buf.items);
                        self.apc_buf.clearRetainingCapacity();
                        pass_start = i + 1;
                        self.state = .normal;
                    } else if (b == 0x1b) {
                        self.state = .in_bel2_esc;
                    } else {
                        // Malformed ESC inside APC — abort safely.
                        self.apc_buf.clearRetainingCapacity();
                        pass_start = i + 1;
                        self.state = .normal;
                    }
                },
            }
        }

        if (self.state == .normal and pass_start < input.len) {
            try on_passthrough(ctx, input[pass_start..]);
        }
    }
};

/// Format an `OK` or `ERR` BEL2 reply frame into `out`.
pub fn formatReply(out: []u8, stream_id: u32, extra_kv: []const u8, status: []const u8) ![]const u8 {
    if (extra_kv.len > 0) {
        return std.fmt.bufPrint(out, "\x1b_Ai={d},{s};{s}\x1b\\", .{ stream_id, extra_kv, status });
    }
    return std.fmt.bufPrint(out, "\x1b_Ai={d};{s}\x1b\\", .{ stream_id, status });
}

/// Format a capability query reply (`a=q` response).
pub fn formatCapabilityReply(
    out: []u8,
    stream_id: u32,
    has_opus: bool,
    has_capture: bool,
    has_shm: bool,
    max_channels: u8,
) ![]const u8 {
    const dirs = if (has_capture) "play+capture" else "play";
    const fmts = if (has_opus) "opus+s16le+f32le" else "s16le+f32le";
    const trans = if (has_shm) "d+s" else "d";
    return std.fmt.bufPrint(
        out,
        "\x1b_Ai={d},v={d},d={s},f={s},r=48000,c={d},t={s},s=1;OK\x1b\\",
        .{ stream_id, protocol_version, dirs, fmts, max_channels, trans },
    );
}

/// Format a clock query reply (`a=k` response).
pub fn formatClockReply(
    out: []u8,
    stream_id: u32,
    played_pts_us: u64,
    buffered_ms: u32,
    underruns: u32,
    drops: u32,
) ![]const u8 {
    return std.fmt.bufPrint(
        out,
        "\x1b_Ai={d},T={d},B={d},U={d},D={d};OK\x1b\\",
        .{ stream_id, played_pts_us, buffered_ms, underruns, drops },
    );
}

/// Format a terminal->client captured microphone frame (`a=r`).
pub fn formatCaptureFrame(
    alloc: Allocator,
    stream_id: u32,
    seq: u32,
    pts_us: u64,
    format: Format,
    level: u8,
    vad: bool,
    payload: []const u8,
) ![]u8 {
    const b64_len = std.base64.standard.Encoder.calcSize(payload.len);
    const b64 = try alloc.alloc(u8, b64_len);
    defer alloc.free(b64);
    _ = std.base64.standard.Encoder.encode(b64, payload);

    return std.fmt.allocPrint(
        alloc,
        "\x1b_Aa=r,i={d},n={d},T={d},f={s},L={d},V={d};{s}\x1b\\",
        .{ stream_id, seq, pts_us, format.name(), level, @as(u8, if (vad) 1 else 0), b64 },
    );
}

// -----------------------------------------------------------------------------
// Unit Tests (pure Zig, zero external deps, leak-checked via testing.allocator)
// -----------------------------------------------------------------------------

test "parse open, subtitle, and reject bad shm path" {
    const alloc = std.testing.allocator;

    var open = try parseBody(alloc, "a=o,i=10,d=duplex,f=opus,r=48000,c=6,y=5.1,E=aec+ns,W=16", default_max_payload_bytes);
    defer open.deinit(alloc);
    try std.testing.expectEqual(Action.open, open.cmd.action);
    try std.testing.expectEqual(@as(u32, 10), open.cmd.stream_id);
    try std.testing.expectEqual(Direction.duplex, open.cmd.direction);
    try std.testing.expectEqual(Format.opus, open.cmd.format);
    try std.testing.expectEqual(@as(u8, 6), open.cmd.channels);
    try std.testing.expectEqual(Layout.surround_5_1, open.cmd.layout);
    try std.testing.expect(open.cmd.dsp.aec and open.cmd.dsp.ns and !open.cmd.dsp.agc);
    try std.testing.expectEqual(@as(u16, 16), open.cmd.credits);

    // Mismatched layout (c=2,y=5.1) must fail.
    try std.testing.expectError(
        error.ChannelLayoutMismatch,
        parseBody(alloc, "a=o,i=11,c=2,y=5.1", default_max_payload_bytes),
    );

    // Subtitle with embedded ANSI escape must be sanitized.
    // base64("Hi \x1b[31mred\x1b[0m\nLine2") = "SGkgG1szMW1yZWQbWzBtCkxpbmUy"
    var sub = try parseBody(alloc, "a=s,i=10,n=1,T=1200000,D=2800,F=1,l=en,k=Agent;SGkgG1szMW1yZWQbWzBtCkxpbmUy", default_max_payload_bytes);
    defer sub.deinit(alloc);
    try std.testing.expectEqualStrings("Hi red\nLine2", sub.cmd.payload);
    try std.testing.expectEqualStrings("en", sub.cmd.lang);
    try std.testing.expectEqualStrings("Agent", sub.cmd.speaker);

    // Path traversal on t=s must be rejected: base64("/../etc/passwd") = "Ly4uL2V0Yy9wYXNzd2Q="
    try std.testing.expectError(
        error.InvalidShmPath,
        parseBody(alloc, "a=o,i=12,t=s;Ly4uL2V0Yy9wYXNzd2Q=", default_max_payload_bytes),
    );

    // Valid SHM path: base64("/bel2-4291-10") = "L2JlbDItNDI5MS0xMA=="
    var shm = try parseBody(alloc, "a=o,i=12,t=s;L2JlbDItNDI5MS0xMA==", default_max_payload_bytes);
    defer shm.deinit(alloc);
    try std.testing.expectEqualStrings("/bel2-4291-10", shm.cmd.payload);
}

test "stream splitter preserves kitty graphics and isolates bel2" {
    const alloc = std.testing.allocator;
    const Collector = struct {
        pass: std.ArrayList(u8) = .empty,
        frames: std.ArrayList([]u8) = .empty,
        alloc: Allocator,

        fn onPass(self: *@This(), bytes: []const u8) !void {
            try self.pass.appendSlice(self.alloc, bytes);
        }
        fn onBel2(self: *@This(), body: []const u8) !void {
            try self.frames.append(self.alloc, try self.alloc.dupe(u8, body));
        }
        fn deinit(self: *@This()) void {
            self.pass.deinit(self.alloc);
            for (self.frames.items) |f| self.alloc.free(f);
            self.frames.deinit(self.alloc);
        }
    };

    var col: Collector = .{ .alloc = alloc };
    defer col.deinit();

    var splitter: StreamSplitter = .{};
    defer splitter.deinit(alloc);

    const stream = "hello \x1b_Ga=T,f=32;AAAA\x1b\\ mid \x1b_Aa=q,i=1\x1b\\ tail\n";
    // Feed 3 bytes at a time to stress chunk boundaries!
    var off: usize = 0;
    while (off < stream.len) : (off += 3) {
        const end = @min(off + 3, stream.len);
        try splitter.feed(alloc, stream[off..end], &col, Collector.onPass, Collector.onBel2);
    }

    try std.testing.expectEqualStrings("hello \x1b_Ga=T,f=32;AAAA\x1b\\ mid  tail\n", col.pass.items);
    try std.testing.expectEqual(@as(usize, 1), col.frames.items.len);
    try std.testing.expectEqualStrings("a=q,i=1", col.frames.items[0]);
}
