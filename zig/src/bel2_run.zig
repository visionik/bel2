//! `bel2-run` — Local PTY Proxy / Multiplexer Layer for BEL2 (`ESC _ A`) Audio & Subtitles.
//!
//! Runs any command (`bel2-run zsh`, `bel2-run ssh host`, `bel2-run --allow-mic ...`)
//! inside any unmodified terminal (Ghostty, Rex, Kitty, iTerm2):
//!   - Passes all normal VT output + `ESC _ G` Kitty Graphics straight through.
//!   - Intercepts `ESC _ A` (BEL2) frames -> Layer 1 -> Layer 2 -> Layer 3 (CoreAudio).
//!   - Supports inline PCM/Opus (`t=d`), zero-copy local POSIX SHM rings (`t=s`),
//!     cached SFX (`a=t`/`a=u`), live captions (`a=s`), DAC clock (`a=k`), and
//!     consent-gated 2-way full-duplex mic capture (`d=in`/`d=duplex`, `W=` credits,
//!     Apple VoiceProcessingIO AEC/NS/AGC, and visible `🔴 MIC` title badge).
//!
//! Copyright (c) 2026 Jonathan Taylor
//! License: Zlib (see LICENSE)

const std = @import("std");
const builtin = @import("builtin");
const bel2 = @import("bel2");
const proto = bel2.proto;
const pipeline = bel2.pipeline;
const audio = bel2.audio;
const opus = bel2.opus;

const c = std.c;
const TIOCSCTTY: c_ulong = if (builtin.os.tag == .macos) 0x20007461 else 0x540E;
const TIOCSWINSZ: c_ulong = if (builtin.os.tag == .macos) 0x80087467 else 0x5414;

extern "c" fn ioctl(fd: c_int, request: c_ulong, ...) c_int;
extern "c" fn openpty(
    amaster: *c_int,
    aslave: *c_int,
    name: ?[*:0]u8,
    termp: ?*const c.termios,
    winp: ?*const c.winsize,
) c_int;
extern "c" fn cfmakeraw(termios_p: *c.termios) void;
extern "c" fn execvp(file: [*:0]const u8, argv: [*:null]const ?[*:0]const u8) c_int;
extern "c" fn signal(sig: c_int, handler: *const fn (c_int) callconv(.c) void) ?*const anyopaque;

var g_master_fd: c_int = -1;
var g_winch_pending: std.atomic.Value(bool) = .init(false);

fn handleSigwinch(_: c_int) callconv(.c) void {
    g_winch_pending.store(true, .release);
}

fn writeAllFd(fd: c_int, bytes: []const u8) void {
    var off: usize = 0;
    while (off < bytes.len) {
        const n = c.write(fd, bytes[off..].ptr, bytes.len - off);
        if (n < 0) {
            if (c._errno().* == @intFromEnum(c.E.INTR)) continue;
            return;
        }
        if (n == 0) return;
        off += @intCast(n);
    }
}

fn syncWindowSize(master_fd: c_int) void {
    var ws: c.winsize = undefined;
    if (c.ioctl(c.STDIN_FILENO, c.T.IOCGWINSZ, @intFromPtr(&ws)) == 0) {
        _ = ioctl(master_fd, TIOCSWINSZ, &ws);
    }
}

const ProxyCtx = struct {
    alloc: std.mem.Allocator,
    master_fd: c_int,
    stdout_is_tty: bool,
    allow_mic: bool,
    allow_shm: bool,
    engine: *pipeline.MixerEngine,
    output: *audio.OutputDevice,
    capture: *pipeline.CaptureSession,
    mic_dev: *audio.CaptureDevice,
    idle_ticks: u32 = 0,
    chunk_header: ?proto.OwnedCommand = null,
    chunk_payload: std.ArrayList(u8) = .empty,

    fn deinit(self: *ProxyCtx) void {
        if (self.chunk_header) |*h| h.deinit(self.alloc);
        self.chunk_payload.deinit(self.alloc);
    }

    fn setMicIndicator(self: *ProxyCtx, on: bool) void {
        if (!self.stdout_is_tty) return;
        if (on) {
            writeAllFd(c.STDOUT_FILENO, "\x1b]0;\xf0\x9f\x94\xb4 MIC ACTIVE — bel2-run\x07");
        } else {
            writeAllFd(c.STDOUT_FILENO, "\x1b]0;bel2-run\x07");
        }
    }

    fn stopCapture(self: *ProxyCtx) void {
        if (self.capture.active or self.mic_dev.isRunning()) {
            self.mic_dev.stop();
            self.capture.stop();
            self.setMicIndicator(false);
        }
    }

    fn onPassthrough(_: *ProxyCtx, bytes: []const u8) anyerror!void {
        writeAllFd(c.STDOUT_FILENO, bytes);
    }

    fn onBel2Body(self: *ProxyCtx, body: []const u8) anyerror!void {
        var parsed = proto.parseBody(self.alloc, body, proto.default_max_payload_bytes) catch {
            var rbuf: [128]u8 = undefined;
            if (proto.formatReply(&rbuf, 0, "", "EINVAL:malformed frame")) |rep| {
                writeAllFd(self.master_fd, rep);
            } else |_| {}
            return;
        };

        if (parsed.cmd.action == .continuation) {
            defer parsed.deinit(self.alloc);
            if (self.chunk_header) |*hdr| {
                try self.chunk_payload.appendSlice(self.alloc, parsed.cmd.payload);
                if (!parsed.cmd.more) {
                    var cmd = hdr.cmd;
                    cmd.payload = self.chunk_payload.items;
                    self.dispatch(&cmd);
                    hdr.deinit(self.alloc);
                    self.chunk_header = null;
                    self.chunk_payload.clearRetainingCapacity();
                }
            }
            return;
        }

        if (parsed.cmd.more) {
            if (self.chunk_header) |*old| old.deinit(self.alloc);
            self.chunk_payload.clearRetainingCapacity();
            try self.chunk_payload.appendSlice(self.alloc, parsed.cmd.payload);
            self.chunk_header = parsed;
            return;
        }

        defer parsed.deinit(self.alloc);
        self.dispatch(&parsed.cmd);
    }

    fn sendOk(self: *ProxyCtx, cmd: *const proto.Command, extra_kv: []const u8) void {
        if (cmd.quiet != .all) return;
        var buf: [256]u8 = undefined;
        if (proto.formatReply(&buf, cmd.stream_id, extra_kv, "OK")) |rep| {
            writeAllFd(self.master_fd, rep);
        } else |_| {}
    }

    fn sendErr(self: *ProxyCtx, cmd: *const proto.Command, msg: []const u8) void {
        if (cmd.quiet == .none) return;
        var buf: [256]u8 = undefined;
        if (proto.formatReply(&buf, cmd.stream_id, "", msg)) |rep| {
            writeAllFd(self.master_fd, rep);
        } else |_| {}
    }

    fn dispatch(self: *ProxyCtx, cmd: *const proto.Command) void {
        switch (cmd.action) {
            .query => {
                var buf: [256]u8 = undefined;
                if (proto.formatCapabilityReply(
                    &buf,
                    cmd.stream_id,
                    opus.enabled,
                    self.allow_mic and builtin.os.tag == .macos,
                    self.allow_shm,
                    8,
                )) |rep| {
                    writeAllFd(self.master_fd, rep);
                } else |_| {}
            },
            .open => {
                const wants_in = (cmd.direction == .in or cmd.direction == .duplex);
                const wants_out = (cmd.direction == .out or cmd.direction == .duplex);

                if (wants_in and !self.allow_mic) {
                    self.sendErr(cmd, "EPERM:mic capture denied (run with bel2-run --allow-mic)");
                    return;
                }

                if (wants_out) {
                    self.idle_ticks = 0;
                    self.output.start(self.engine) catch {
                        self.sendErr(cmd, "EIO:failed to start output device");
                        return;
                    };
                    if (cmd.transport == .shm) {
                        if (!self.allow_shm) {
                            self.sendErr(cmd, "ENOTSUP:SHM disabled via --no-shm");
                            return;
                        }
                        _ = self.engine.openShmStream(cmd.stream_id, cmd.payload) catch {
                            self.sendErr(cmd, "EIO:failed to map BEL2 SHM ring");
                            return;
                        };
                    } else {
                        _ = self.engine.openStream(
                            cmd.stream_id,
                            cmd.format,
                            cmd.sample_rate,
                            cmd.channels,
                            cmd.layout,
                        ) catch {
                            self.sendErr(cmd, "ENOSPC:unable to open audio stream");
                            return;
                        };
                    }
                }

                if (wants_in) {
                    const cap_fmt: proto.Format = if (cmd.format == .opus and opus.enabled) .opus else .s16le;
                    self.capture.start(cmd.stream_id, cap_fmt, cmd.credits) catch {
                        self.sendErr(cmd, "EIO:failed to initialize capture encoder");
                        return;
                    };
                    self.mic_dev.start(&self.capture.ring) catch {
                        self.capture.stop();
                        self.sendErr(cmd, "EIO:failed to start microphone device");
                        return;
                    };
                    self.setMicIndicator(true);
                }

                var extra: [96]u8 = undefined;
                const kv = if (wants_in)
                    std.fmt.bufPrint(&extra, "r={d},c={d},E=aec+ns+agc", .{ pipeline.device_sample_rate, if (cmd.direction == .in) @as(u8, 1) else cmd.channels }) catch ""
                else
                    std.fmt.bufPrint(&extra, "r={d},c={d}", .{ pipeline.device_sample_rate, cmd.channels }) catch "";
                self.sendOk(cmd, kv);
            },
            .write => {
                self.idle_ticks = 0;
                _ = self.engine.writeEncoded(cmd.stream_id, cmd.pts_us, cmd.payload) catch {
                    self.sendErr(cmd, "ENOENT:stream not open or decode error");
                    return;
                };
                self.sendOk(cmd, "");
            },
            .credit => {
                if (self.capture.active and self.capture.stream_id == cmd.stream_id) {
                    self.capture.addCredits(cmd.credits);
                }
                self.sendOk(cmd, "");
            },
            .upload => {
                self.engine.uploadClip(
                    cmd.stream_id,
                    cmd.format,
                    cmd.sample_rate,
                    cmd.channels,
                    cmd.layout,
                    cmd.payload,
                ) catch {
                    self.sendErr(cmd, "ENOSPC:unable to cache clip");
                    return;
                };
                self.sendOk(cmd, "");
            },
            .trigger => {
                self.idle_ticks = 0;
                self.output.start(self.engine) catch {
                    self.sendErr(cmd, "EIO:failed to start output device");
                    return;
                };
                _ = self.engine.triggerClip(cmd.stream_id, cmd.gain, cmd.pan) catch {
                    self.sendErr(cmd, "ENOENT:clip not found");
                    return;
                };
                self.sendOk(cmd, "");
            },
            .control => {
                const s = self.engine.findStream(cmd.stream_id) orelse {
                    self.sendErr(cmd, "ENOENT:stream not found");
                    return;
                };
                if (cmd.has_gain) s.setGain(cmd.gain);
                if (cmd.has_pan) s.setPan(cmd.pan);
                if (cmd.muted) |m| s.muted.store(m, .release);
                if (cmd.play_state == .paused) s.paused.store(true, .release);
                if (cmd.play_state == .playing) s.paused.store(false, .release);
                self.sendOk(cmd, "");
            },
            .flush => {
                self.engine.flushStream(cmd.stream_id);
                self.sendOk(cmd, "");
            },
            .clock => {
                const st = self.engine.clockStats(cmd.stream_id) orelse {
                    self.sendErr(cmd, "ENOENT:stream not found");
                    return;
                };
                var buf: [256]u8 = undefined;
                if (proto.formatClockReply(&buf, cmd.stream_id, st.played_pts_us, st.buffered_ms, st.underruns, st.drops)) |rep| {
                    writeAllFd(self.master_fd, rep);
                } else |_| {}
            },
            .subtitle => {
                if (self.stdout_is_tty) {
                    var ws: c.winsize = undefined;
                    if (c.ioctl(c.STDOUT_FILENO, c.T.IOCGWINSZ, @intFromPtr(&ws)) == 0 and ws.row > 1) {
                        var bar: [1280]u8 = undefined;
                        if (cmd.payload.len == 0) {
                            if (std.fmt.bufPrint(&bar, "\x1b7\x1b[{d};1H\x1b[2K\x1b8", .{ws.row})) |seq| {
                                writeAllFd(c.STDOUT_FILENO, seq);
                            } else |_| {}
                        } else {
                            const prefix = if (cmd.speaker.len > 0) cmd.speaker else "CC";
                            if (std.fmt.bufPrint(
                                &bar,
                                "\x1b7\x1b[{d};1H\x1b[2K\x1b[7m {s}: {s} \x1b[0m\x1b8",
                                .{ ws.row, prefix, cmd.payload },
                            )) |seq| {
                                writeAllFd(c.STDOUT_FILENO, seq);
                            } else |_| {}
                        }
                    }
                }
                self.sendOk(cmd, "");
            },
            .close => {
                if (cmd.direction == .all) {
                    self.engine.closeAll();
                    self.stopCapture();
                } else {
                    self.engine.closeStream(cmd.stream_id);
                    if (self.capture.active and self.capture.stream_id == cmd.stream_id) {
                        self.stopCapture();
                    }
                }
                self.sendOk(cmd, "");
            },
            else => {},
        }
    }
};

fn printUsage() void {
    writeAllFd(
        c.STDERR_FILENO,
        "Usage: bel2-run [--allow-mic] [--no-shm] [--] <command> [args...]\n" ++
            "\n" ++
            "Local PTY proxy implementing BEL2 (ESC _ A) 1-way & 2-way terminal audio:\n" ++
            "  --allow-mic   Authorize microphone capture (d=in / d=duplex with OS AEC)\n" ++
            "  --no-shm      Disable local POSIX SHM transport (t=s); advertise inline t=d only\n" ++
            "\n" ++
            "Examples:\n" ++
            "  bel2-run python3 examples/bel2_demo.py\n" ++
            "  bel2-run --allow-mic python3 examples/bel2_duplex_demo.py\n" ++
            "  bel2-run ssh remote-box\n",
    );
}

pub fn main(init: std.process.Init) !void {
    const alloc = std.heap.c_allocator;

    var allow_mic = false;
    var allow_shm = true;
    var cmd_args: std.ArrayList([:0]const u8) = .empty;
    defer cmd_args.deinit(alloc);

    var arg_it = try init.minimal.args.iterateAllocator(alloc);
    defer arg_it.deinit();
    _ = arg_it.next(); // skip argv[0]

    var parsing_flags = true;
    while (arg_it.next()) |a| {
        if (parsing_flags and a.len > 0 and a[0] == '-') {
            if (std.mem.eql(u8, a, "--")) {
                parsing_flags = false;
                continue;
            } else if (std.mem.eql(u8, a, "--allow-mic")) {
                allow_mic = true;
                continue;
            } else if (std.mem.eql(u8, a, "--no-shm")) {
                allow_shm = false;
                continue;
            } else if (std.mem.eql(u8, a, "-h") or std.mem.eql(u8, a, "--help")) {
                printUsage();
                std.process.exit(0);
            }
        }
        parsing_flags = false;
        try cmd_args.append(alloc, a);
    }

    if (cmd_args.items.len == 0) {
        printUsage();
        std.process.exit(2);
    }

    var master_fd: c_int = -1;
    var slave_fd: c_int = -1;
    var ws: c.winsize = std.mem.zeroes(c.winsize);
    const has_tty = c.isatty(c.STDIN_FILENO) == 1;
    if (has_tty) {
        _ = c.ioctl(c.STDIN_FILENO, c.T.IOCGWINSZ, @intFromPtr(&ws));
    } else {
        ws.row = 24;
        ws.col = 80;
    }

    if (openpty(&master_fd, &slave_fd, null, null, &ws) != 0) {
        writeAllFd(c.STDERR_FILENO, "bel2-run: openpty failed\n");
        std.process.exit(1);
    }

    const pid = c.fork();
    if (pid < 0) {
        writeAllFd(c.STDERR_FILENO, "bel2-run: fork failed\n");
        std.process.exit(1);
    }

    if (pid == 0) {
        _ = c.close(master_fd);
        _ = c.setsid();
        _ = ioctl(slave_fd, TIOCSCTTY, @as(c_int, 0));
        _ = c.dup2(slave_fd, c.STDIN_FILENO);
        _ = c.dup2(slave_fd, c.STDOUT_FILENO);
        _ = c.dup2(slave_fd, c.STDERR_FILENO);
        if (slave_fd > 2) _ = c.close(slave_fd);

        var argv_ptrs = try alloc.allocSentinel(?[*:0]const u8, cmd_args.items.len, null);
        for (cmd_args.items, 0..) |arg, i| {
            argv_ptrs[i] = arg.ptr;
        }

        _ = execvp(argv_ptrs[0].?, argv_ptrs.ptr);
        writeAllFd(c.STDERR_FILENO, "bel2-run: execvp failed\n");
        c._exit(127);
    }

    _ = c.close(slave_fd);
    g_master_fd = master_fd;
    _ = signal(@intFromEnum(c.SIG.WINCH), handleSigwinch);

    var orig_termios: c.termios = undefined;
    var raw_enabled = false;
    if (has_tty and c.tcgetattr(c.STDIN_FILENO, &orig_termios) == 0) {
        var raw = orig_termios;
        cfmakeraw(&raw);
        if (c.tcsetattr(c.STDIN_FILENO, c.TCSA.NOW, &raw) == 0) {
            raw_enabled = true;
        }
    }
    defer if (raw_enabled) {
        _ = c.tcsetattr(c.STDIN_FILENO, c.TCSA.NOW, &orig_termios);
    };

    const engine = try alloc.create(pipeline.MixerEngine);
    defer alloc.destroy(engine);
    // Initialize in place without a large by-value return on the stack.
    engine.* = .{ .alloc = alloc };
    defer engine.deinit();
    var output: audio.OutputDevice = .{};
    defer output.stop();
    var capture: pipeline.CaptureSession = .{};
    defer capture.stop();
    var mic_dev: audio.CaptureDevice = .{};
    defer mic_dev.stop();

    var splitter: proto.StreamSplitter = .{};
    defer splitter.deinit(alloc);
    var pctx: ProxyCtx = .{
        .alloc = alloc,
        .master_fd = master_fd,
        .stdout_is_tty = c.isatty(c.STDOUT_FILENO) == 1,
        .allow_mic = allow_mic,
        .allow_shm = allow_shm,
        .engine = engine,
        .output = &output,
        .capture = &capture,
        .mic_dev = &mic_dev,
    };
    defer {
        pctx.stopCapture();
        pctx.deinit();
    }

    var fds = [_]c.pollfd{
        .{ .fd = master_fd, .events = c.POLL.IN, .revents = 0 },
        .{ .fd = c.STDIN_FILENO, .events = c.POLL.IN, .revents = 0 },
    };
    var io_buf: [8192]u8 = undefined;
    var stdin_open = true;

    while (true) {
        if (g_winch_pending.swap(false, .acq_rel)) {
            syncWindowSize(master_fd);
        }

        const poll_ms: c_int = if (capture.active) 10 else 50;
        const nfds: c.nfds_t = if (stdin_open) 2 else 1;
        const rc = c.poll(&fds, nfds, poll_ms);
        if (rc < 0) {
            if (c._errno().* == @intFromEnum(c.E.INTR)) continue;
            break;
        }

        // Priority 1: Keyboard / terminal input ALWAYS preempts audio capture frames (Threat T4).
        if (rc > 0 and stdin_open and (fds[1].revents & c.POLL.IN) != 0) {
            const n = c.read(c.STDIN_FILENO, &io_buf, io_buf.len);
            if (n <= 0) {
                stdin_open = false;
            } else {
                writeAllFd(master_fd, io_buf[0..@intCast(n)]);
            }
        } else if (rc > 0 and stdin_open and (fds[1].revents & c.POLL.HUP) != 0) {
            stdin_open = false;
        }

        // Priority 2: Child stdout -> passthrough + BEL2 Layer 1->2->3 dispatch.
        if (rc > 0 and (fds[0].revents & (c.POLL.IN | c.POLL.HUP)) != 0) {
            const n = c.read(master_fd, &io_buf, io_buf.len);
            if (n <= 0) break;
            try splitter.feed(alloc, io_buf[0..@intCast(n)], &pctx, ProxyCtx.onPassthrough, ProxyCtx.onBel2Body);
        }

        // Priority 3: Drain captured mic frames -> credit-paced `a=r` onto child stdin.
        if (capture.active) {
            var burst: usize = 0;
            while (burst < 4) : (burst += 1) {
                const frame = capture.pollNextFrame(alloc) catch break;
                if (frame) |bytes| {
                    defer alloc.free(bytes);
                    writeAllFd(master_fd, bytes);
                } else break;
            }
        }

        // Idle power management: stop CoreAudio output after ~2s with no active streams.
        if (output.isRunning() and !engine.hasActiveStreams()) {
            pctx.idle_ticks += 1;
            if (pctx.idle_ticks >= 40) { // ~2.0s at 50ms poll
                output.stop();
                pctx.idle_ticks = 0;
            }
        } else {
            pctx.idle_ticks = 0;
        }
    }

    _ = c.close(master_fd);
    var status: c_int = 0;
    _ = c.waitpid(pid, &status, 0);
}
