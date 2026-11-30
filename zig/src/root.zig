//! BEL2 Pure-Zig 3-Layer Library Root.
//!
//! - `proto`    (Layer 1): Zero-dep APC (`ESC _ A`) protocol parser, sanitizer & formatter.
//! - `pipeline` (Layer 2): Codecs (s16le/f32le/Opus), SPSC rings, ITU downmix, bus mixer.
//! - `audio`    (Layer 3): Thin OS audio channel backend (CoreAudio on macOS).
//!
//! Copyright (c) 2026 Jonathan Taylor
//! License: Zlib (see LICENSE)

pub const proto = @import("proto.zig");
pub const opus = @import("opus.zig");
pub const shm = @import("shm.zig");
pub const pipeline = @import("pipeline.zig");
pub const audio = @import("audio.zig");

test {
    _ = proto;
    _ = shm;
    _ = pipeline;
}
