//! BEL2 Layer 3 — macOS CoreAudio Output & VoiceProcessingIO Capture Channels (`AudioToolbox.framework`).
//!
//! Direct CoreAudio C ABI bindings (zero header translation):
//! - `OutputUnit`: `kAudioUnitSubType_DefaultOutput` (48 kHz stereo f32le playback).
//! - `CaptureUnit`: `kAudioUnitSubType_VoiceProcessingIO` (48 kHz mono f32le mic with hardware AEC/NS/AGC).
//!
//! Copyright (c) 2026 Jonathan Taylor
//! License: Zlib (see LICENSE)

const pipeline = @import("pipeline.zig");

const OSStatus = i32;
const UInt32 = u32;
const noErr: OSStatus = 0;

fn fourCC(comptime s: *const [4]u8) UInt32 {
    return (@as(UInt32, s[0]) << 24) |
        (@as(UInt32, s[1]) << 16) |
        (@as(UInt32, s[2]) << 8) |
        @as(UInt32, s[3]);
}

const kAudioUnitType_Output = fourCC("auou");
const kAudioUnitSubType_DefaultOutput = fourCC("def ");
const kAudioUnitSubType_VoiceProcessingIO = fourCC("vpio");
const kAudioUnitManufacturer_Apple = fourCC("appl");
const kAudioFormatLinearPCM = fourCC("lpcm");

const kAudioFormatFlagIsFloat: UInt32 = 1 << 0;
const kAudioFormatFlagIsPacked: UInt32 = 1 << 3;
const kAudioUnitProperty_StreamFormat: UInt32 = 8;
const kAudioUnitProperty_SetRenderCallback: UInt32 = 23;
const kAudioOutputUnitProperty_EnableIO: UInt32 = 2003;
const kAudioOutputUnitProperty_SetInputCallback: UInt32 = 2005;
const kAudioUnitScope_Input: UInt32 = 1;
const kAudioUnitScope_Output: UInt32 = 2;

const AudioComponent = ?*opaque {};
const AudioComponentInstance = ?*opaque {};

const AudioComponentDescription = extern struct {
    componentType: UInt32,
    componentSubType: UInt32,
    componentManufacturer: UInt32,
    componentFlags: UInt32,
    componentFlagsMask: UInt32,
};

const AudioStreamBasicDescription = extern struct {
    mSampleRate: f64,
    mFormatID: UInt32,
    mFormatFlags: UInt32,
    mBytesPerPacket: UInt32,
    mFramesPerPacket: UInt32,
    mBytesPerFrame: UInt32,
    mChannelsPerFrame: UInt32,
    mBitsPerChannel: UInt32,
    mReserved: UInt32,
};

const AudioBuffer = extern struct {
    mNumberChannels: UInt32,
    mDataByteSize: UInt32,
    mData: ?*anyopaque,
};

const AudioBufferList = extern struct {
    mNumberBuffers: UInt32,
    mBuffers: [1]AudioBuffer,
};

const AURenderCallback = *const fn (
    inRefCon: ?*anyopaque,
    ioActionFlags: *UInt32,
    inTimeStamp: ?*const anyopaque,
    inBusNumber: UInt32,
    inNumberFrames: UInt32,
    ioData: ?*AudioBufferList,
) callconv(.c) OSStatus;

const AURenderCallbackStruct = extern struct {
    inputProc: AURenderCallback,
    inputProcRefCon: ?*anyopaque,
};

extern "c" fn AudioComponentFindNext(inComponent: AudioComponent, inDesc: *const AudioComponentDescription) AudioComponent;
extern "c" fn AudioComponentInstanceNew(inComponent: AudioComponent, outInstance: *AudioComponentInstance) OSStatus;
extern "c" fn AudioComponentInstanceDispose(inInstance: AudioComponentInstance) OSStatus;
extern "c" fn AudioUnitSetProperty(
    inUnit: AudioComponentInstance,
    inID: UInt32,
    inScope: UInt32,
    inElement: UInt32,
    inData: *const anyopaque,
    inDataSize: UInt32,
) OSStatus;
extern "c" fn AudioUnitRender(
    inUnit: AudioComponentInstance,
    ioActionFlags: *UInt32,
    inTimeStamp: ?*const anyopaque,
    inOutputBusNumber: UInt32,
    inNumberFrames: UInt32,
    ioData: *AudioBufferList,
) OSStatus;
extern "c" fn AudioUnitInitialize(inUnit: AudioComponentInstance) OSStatus;
extern "c" fn AudioUnitUninitialize(inUnit: AudioComponentInstance) OSStatus;
extern "c" fn AudioOutputUnitStart(ci: AudioComponentInstance) OSStatus;
extern "c" fn AudioOutputUnitStop(ci: AudioComponentInstance) OSStatus;

pub const OutputUnit = struct {
    unit: AudioComponentInstance = null,
    running: bool = false,

    pub fn start(self: *OutputUnit, engine: *pipeline.MixerEngine) !void {
        if (self.running) return;

        const desc: AudioComponentDescription = .{
            .componentType = kAudioUnitType_Output,
            .componentSubType = kAudioUnitSubType_DefaultOutput,
            .componentManufacturer = kAudioUnitManufacturer_Apple,
            .componentFlags = 0,
            .componentFlagsMask = 0,
        };

        const comp = AudioComponentFindNext(null, &desc) orelse return error.AudioComponentNotFound;
        var unit: AudioComponentInstance = null;
        if (AudioComponentInstanceNew(comp, &unit) != noErr or unit == null) {
            return error.AudioUnitCreateFailed;
        }
        errdefer _ = AudioComponentInstanceDispose(unit);

        const asbd: AudioStreamBasicDescription = .{
            .mSampleRate = @floatFromInt(pipeline.device_sample_rate),
            .mFormatID = kAudioFormatLinearPCM,
            .mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked,
            .mBytesPerPacket = 8,
            .mFramesPerPacket = 1,
            .mBytesPerFrame = 8,
            .mChannelsPerFrame = 2,
            .mBitsPerChannel = 32,
            .mReserved = 0,
        };

        if (AudioUnitSetProperty(
            unit,
            kAudioUnitProperty_StreamFormat,
            kAudioUnitScope_Input,
            0,
            &asbd,
            @sizeOf(AudioStreamBasicDescription),
        ) != noErr) {
            return error.AudioFormatSetFailed;
        }

        const cb: AURenderCallbackStruct = .{
            .inputProc = renderCallback,
            .inputProcRefCon = @ptrCast(engine),
        };
        if (AudioUnitSetProperty(
            unit,
            kAudioUnitProperty_SetRenderCallback,
            kAudioUnitScope_Input,
            0,
            &cb,
            @sizeOf(AURenderCallbackStruct),
        ) != noErr) {
            return error.AudioCallbackSetFailed;
        }

        if (AudioUnitInitialize(unit) != noErr) return error.AudioInitFailed;
        if (AudioOutputUnitStart(unit) != noErr) return error.AudioStartFailed;

        self.unit = unit;
        self.running = true;
    }

    pub fn stop(self: *OutputUnit) void {
        if (!self.running) return;
        if (self.unit) |u| {
            _ = AudioOutputUnitStop(u);
            _ = AudioUnitUninitialize(u);
            _ = AudioComponentInstanceDispose(u);
            self.unit = null;
        }
        self.running = false;
    }

    fn renderCallback(
        in_ref_con: ?*anyopaque,
        _: *UInt32,
        _: ?*const anyopaque,
        _: UInt32,
        in_number_frames: UInt32,
        io_data: ?*AudioBufferList,
    ) callconv(.c) OSStatus {
        const engine: *pipeline.MixerEngine = @ptrCast(@alignCast(in_ref_con orelse return noErr));
        const list = io_data orelse return noErr;
        if (list.mNumberBuffers == 0) return noErr;
        const data = list.mBuffers[0].mData orelse return noErr;

        const sample_count = @as(usize, in_number_frames) * 2;
        const out_ptr: [*]f32 = @ptrCast(@alignCast(data));
        engine.renderStereo(out_ptr[0..sample_count]);
        return noErr;
    }
};

/// Microphone capture channel backed by Apple VoiceProcessingIO (hardware AEC + NS + AGC).
pub const CaptureUnit = struct {
    unit: AudioComponentInstance = null,
    ring: ?*pipeline.CaptureRing = null,
    running: bool = false,

    pub fn start(self: *CaptureUnit, ring: *pipeline.CaptureRing) !void {
        if (self.running) return;

        const desc: AudioComponentDescription = .{
            .componentType = kAudioUnitType_Output,
            .componentSubType = kAudioUnitSubType_VoiceProcessingIO,
            .componentManufacturer = kAudioUnitManufacturer_Apple,
            .componentFlags = 0,
            .componentFlagsMask = 0,
        };

        const comp = AudioComponentFindNext(null, &desc) orelse return error.AudioComponentNotFound;
        var unit: AudioComponentInstance = null;
        if (AudioComponentInstanceNew(comp, &unit) != noErr or unit == null) {
            return error.AudioUnitCreateFailed;
        }
        errdefer _ = AudioComponentInstanceDispose(unit);

        // Enable input on bus 1, disable output on bus 0 (playback handled by OutputUnit).
        const one: UInt32 = 1;
        const zero: UInt32 = 0;
        if (AudioUnitSetProperty(unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, &one, @sizeOf(UInt32)) != noErr) {
            return error.AudioEnableInputFailed;
        }
        _ = AudioUnitSetProperty(unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0, &zero, @sizeOf(UInt32));

        // Request 48 kHz mono float32 on output scope of input bus 1.
        const asbd: AudioStreamBasicDescription = .{
            .mSampleRate = @floatFromInt(pipeline.device_sample_rate),
            .mFormatID = kAudioFormatLinearPCM,
            .mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked,
            .mBytesPerPacket = 4,
            .mFramesPerPacket = 1,
            .mBytesPerFrame = 4,
            .mChannelsPerFrame = 1,
            .mBitsPerChannel = 32,
            .mReserved = 0,
        };
        if (AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 1, &asbd, @sizeOf(AudioStreamBasicDescription)) != noErr) {
            return error.AudioFormatSetFailed;
        }

        self.unit = unit;
        self.ring = ring;

        const cb: AURenderCallbackStruct = .{
            .inputProc = inputCallback,
            .inputProcRefCon = @ptrCast(self),
        };
        if (AudioUnitSetProperty(unit, kAudioOutputUnitProperty_SetInputCallback, kAudioUnitScope_Input, 1, &cb, @sizeOf(AURenderCallbackStruct)) != noErr) {
            return error.AudioCallbackSetFailed;
        }

        if (AudioUnitInitialize(unit) != noErr) return error.AudioInitFailed;
        if (AudioOutputUnitStart(unit) != noErr) return error.AudioStartFailed;
        self.running = true;
    }

    pub fn stop(self: *CaptureUnit) void {
        if (!self.running) return;
        if (self.unit) |u| {
            _ = AudioOutputUnitStop(u);
            _ = AudioUnitUninitialize(u);
            _ = AudioComponentInstanceDispose(u);
            self.unit = null;
        }
        self.ring = null;
        self.running = false;
    }

    fn inputCallback(
        in_ref_con: ?*anyopaque,
        io_action_flags: *UInt32,
        in_time_stamp: ?*const anyopaque,
        in_bus_number: UInt32,
        in_number_frames: UInt32,
        _: ?*AudioBufferList,
    ) callconv(.c) OSStatus {
        const self: *CaptureUnit = @ptrCast(@alignCast(in_ref_con orelse return noErr));
        const unit = self.unit orelse return noErr;
        const ring = self.ring orelse return noErr;

        const frames: usize = @min(@as(usize, in_number_frames), 2048);
        var scratch: [2048]f32 = undefined;
        var abl: AudioBufferList = .{
            .mNumberBuffers = 1,
            .mBuffers = .{.{
                .mNumberChannels = 1,
                .mDataByteSize = @intCast(frames * @sizeOf(f32)),
                .mData = @ptrCast(&scratch),
            }},
        };

        const st = AudioUnitRender(unit, io_action_flags, in_time_stamp, in_bus_number, @intCast(frames), &abl);
        if (st == noErr) {
            _ = ring.push(scratch[0..frames]);
        }
        return st;
    }
};
