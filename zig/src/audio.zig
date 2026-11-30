//! BEL2 Layer 3 — Abstract Audio Channel Interface.
//!
//! Dispatches to the platform OS backend (CoreAudio on macOS, null/stub fallback on others).
//!
//! Copyright (c) 2026 Jonathan Taylor
//! License: Zlib (see LICENSE)

const builtin = @import("builtin");
const pipeline = @import("pipeline.zig");

pub const ChannelKind = enum {
    output,
    input,
    voice_duplex,
};

pub const macos = if (builtin.os.tag == .macos) @import("audio_macos.zig") else struct {};

pub const OutputDevice = struct {
    impl: if (builtin.os.tag == .macos) macos.OutputUnit else struct {
        running: bool = false,
        pub fn start(_: *@This(), _: *pipeline.MixerEngine) !void {}
        pub fn stop(_: *@This()) void {}
    } = .{},

    pub fn isRunning(self: *const OutputDevice) bool {
        return self.impl.running;
    }

    pub fn start(self: *OutputDevice, engine: *pipeline.MixerEngine) !void {
        try self.impl.start(engine);
    }

    pub fn stop(self: *OutputDevice) void {
        self.impl.stop();
    }
};

pub const CaptureDevice = struct {
    impl: if (builtin.os.tag == .macos) macos.CaptureUnit else struct {
        running: bool = false,
        pub fn start(_: *@This(), _: *pipeline.CaptureRing) !void {
            return error.CaptureUnsupported;
        }
        pub fn stop(_: *@This()) void {}
    } = .{},

    pub fn isRunning(self: *const CaptureDevice) bool {
        return self.impl.running;
    }

    pub fn start(self: *CaptureDevice, ring: *pipeline.CaptureRing) !void {
        try self.impl.start(ring);
    }

    pub fn stop(self: *CaptureDevice) void {
        self.impl.stop();
    }
};
