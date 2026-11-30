//! Optional libopus wrapper for BEL2 Layer 2 (direct C ABI, zero header translation).
//! Enabled via `build_options.enable_opus` (links system/Homebrew libopus).
//!
//! Copyright (c) 2026 Jonathan Taylor
//! License: Zlib (see LICENSE)

const build_options = @import("build_options");

pub const enabled: bool = build_options.enable_opus;

const OPUS_OK: c_int = 0;
const OPUS_APPLICATION_VOIP: c_int = 2048;
const OPUS_APPLICATION_AUDIO: c_int = 2049;
const OPUS_SET_BITRATE_REQUEST: c_int = 4002;

const OpusDecoder = opaque {};
const OpusEncoder = opaque {};

extern "c" fn opus_decoder_create(fs: i32, channels: c_int, error_out: *c_int) ?*OpusDecoder;
extern "c" fn opus_decoder_destroy(st: *OpusDecoder) void;
extern "c" fn opus_decode_float(
    st: *OpusDecoder,
    data: ?[*]const u8,
    len: i32,
    pcm: [*]f32,
    frame_size: c_int,
    decode_fec: c_int,
) c_int;

extern "c" fn opus_encoder_create(fs: i32, channels: c_int, application: c_int, error_out: *c_int) ?*OpusEncoder;
extern "c" fn opus_encoder_destroy(st: *OpusEncoder) void;
extern "c" fn opus_encode_float(
    st: *OpusEncoder,
    pcm: [*]const f32,
    frame_size: c_int,
    data: [*]u8,
    max_data_bytes: i32,
) i32;
extern "c" fn opus_encoder_ctl(st: *OpusEncoder, request: c_int, ...) c_int;

pub const Decoder = struct {
    handle: ?*OpusDecoder = null,
    channels: u8 = 2,

    pub fn init(sample_rate: u32, channels: u8) !Decoder {
        if (!enabled) return error.OpusDisabled;
        if (channels != 1 and channels != 2) return error.UnsupportedChannels;
        var err_code: c_int = 0;
        const dec = opus_decoder_create(@intCast(sample_rate), @intCast(channels), &err_code);
        if (dec == null or err_code != OPUS_OK) return error.OpusInitFailed;
        return .{ .handle = dec, .channels = channels };
    }

    pub fn deinit(self: *Decoder) void {
        if (!enabled) return;
        if (self.handle) |h| {
            opus_decoder_destroy(h);
            self.handle = null;
        }
    }

    /// Decode an Opus packet (or pass empty slice for built-in PLC) into interleaved f32le.
    pub fn decodeFloat(self: *Decoder, packet: []const u8, out_pcm: []f32) !usize {
        if (!enabled) return error.OpusDisabled;
        const h = self.handle orelse return error.NotInitialized;
        const max_frames: c_int = @intCast(out_pcm.len / self.channels);
        const n = if (packet.len == 0)
            opus_decode_float(h, null, 0, out_pcm.ptr, max_frames, 0)
        else
            opus_decode_float(h, packet.ptr, @intCast(packet.len), out_pcm.ptr, max_frames, 0);
        if (n < 0) return error.OpusDecodeFailed;
        return @intCast(n);
    }
};

pub const Encoder = struct {
    handle: ?*OpusEncoder = null,
    channels: u8 = 1,

    pub fn init(sample_rate: u32, channels: u8, bitrate_bps: u32) !Encoder {
        if (!enabled) return error.OpusDisabled;
        if (channels != 1 and channels != 2) return error.UnsupportedChannels;
        var err_code: c_int = 0;
        const app: c_int = if (channels == 1) OPUS_APPLICATION_VOIP else OPUS_APPLICATION_AUDIO;
        const enc = opus_encoder_create(@intCast(sample_rate), @intCast(channels), app, &err_code);
        if (enc == null or err_code != OPUS_OK) return error.OpusInitFailed;
        _ = opus_encoder_ctl(enc.?, OPUS_SET_BITRATE_REQUEST, @as(i32, @intCast(bitrate_bps)));
        return .{ .handle = enc, .channels = channels };
    }

    pub fn deinit(self: *Encoder) void {
        if (!enabled) return;
        if (self.handle) |h| {
            opus_encoder_destroy(h);
            self.handle = null;
        }
    }

    pub fn encodeFloat(self: *Encoder, in_pcm: []const f32, frames: usize, out_bytes: []u8) !usize {
        if (!enabled) return error.OpusDisabled;
        const h = self.handle orelse return error.NotInitialized;
        const n = opus_encode_float(
            h,
            in_pcm.ptr,
            @intCast(frames),
            out_bytes.ptr,
            @intCast(out_bytes.len),
        );
        if (n < 0) return error.OpusEncodeFailed;
        return @intCast(n);
    }
};
