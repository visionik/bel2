//! BEL2 Layer 3 — macOS CoreAudio Output Channel (`AudioToolbox.framework`).
//!
//! Direct CoreAudio C ABI bindings (zero header translation).
//! Pulls interleaved 48 kHz stereo `f32le` directly from Layer 2's wait-free
//! `MixerEngine.renderStereo` inside the CoreAudio real-time IOProc callback.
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
const kAudioUnitManufacturer_Apple = fourCC("appl");
const kAudioFormatLinearPCM = fourCC("lpcm");

const kAudioFormatFlagIsFloat: UInt32 = 1 << 0;
const kAudioFormatFlagIsPacked: UInt32 = 1 << 3;
const kAudioUnitProperty_StreamFormat: UInt32 = 8;
const kAudioUnitProperty_SetRenderCallback: UInt32 = 23;
const kAudioUnitScope_Input: UInt32 = 1;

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
