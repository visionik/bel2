//! `bel2-run` — Local PTY Proxy for BEL2 (`ESC _ A`) Audio & Live Subtitles.
//!
//! Runs any command (`bel2-run ssh host`, `bel2-run python3 examples/bel2_demo.py`)
//! inside your unmodified terminal (Ghostty, Rex, Kitty, iTerm2):
//!   - Passes all normal VT output + `ESC _ G` Kitty Graphics straight through.
//!   - Intercepts `ESC _ A` (BEL2) frames -> Layer 1 -> Layer 2 -> Layer 3 (CoreAudio).
//!   - Injects `OK`/`ERR`/`a=k` replies back into the child's PTY stdin.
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
    engine: *pipeline.MixerEngine,
    output: *audio.OutputDevice,
    chunk_header: ?proto.OwnedCommand = null,
    chunk_payload: std.ArrayList(u8) = .empty,

    fn deinit(self: *ProxyCtx) void {
        if (self.chunk_header) |*h| h.deinit(self.alloc);
        self.chunk_payload.deinit(self.alloc);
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
                if (proto.formatCapabilityReply(&buf, cmd.stream_id, opus.enabled, false, false, 8)) |rep| {
                    writeAllFd(self.master_fd, rep);
                } else |_| {}
            },
            .open => {
                if (cmd.direction == .in or cmd.direction == .duplex) {
                    self.sendErr(cmd, "EPERM:capture requires host mic consent (not yet enabled in bel2-run)");
                    return;
                }
                if (cmd.transport == .shm) {
                    self.sendErr(cmd, "ENOTSUP:use t=d inline transport in bel2-run");
                    return;
                }
                self.output.start(self.engine) catch {
                    self.sendErr(cmd, "EIO:failed to start audio device");
                    return;
                };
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
                var extra: [64]u8 = undefined;
                const kv = std.fmt.bufPrint(&extra, "r={d},c={d}", .{ pipeline.device_sample_rate, cmd.channels }) catch "";
                self.sendOk(cmd, kv);
            },
            .write => {
                _ = self.engine.writeEncoded(cmd.stream_id, cmd.pts_us, cmd.payload) catch {
                    self.sendErr(cmd, "ENOENT:stream not open or decode error");
                    return;
                };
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
                self.output.start(self.engine) catch {
                    self.sendErr(cmd, "EIO:failed to start audio device");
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
                } else {
                    self.engine.closeStream(cmd.stream_id);
                }
                self.sendOk(cmd, "");
            },
            else => {},
        }
    }
};

pub fn main(init: std.process.Init) !void {
    const alloc = std.heap.c_allocator;

    var args_list: std.ArrayList([:0]const u8) = .empty;
    defer args_list.deinit(alloc);
    var arg_it = try init.minimal.args.iterateAllocator(alloc);
    defer arg_it.deinit();
    _ = arg_it.next(); // skip argv[0]
    while (arg_it.next()) |a| {
        try args_list.append(alloc, a);
    }

    if (args_list.items.len == 0) {
        writeAllFd(c.STDERR_FILENO, "Usage: bel2-run <command> [args...]\nExample: bel2-run python3 examples/bel2_demo.py\n");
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

        var argv_ptrs = try alloc.allocSentinel(?[*:0]const u8, args_list.items.len, null);
        for (args_list.items, 0..) |arg, i| {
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

    var engine = pipeline.MixerEngine.init(alloc);
    defer engine.deinit();
    var output: audio.OutputDevice = .{};
    defer output.stop();

    var splitter: proto.StreamSplitter = .{};
    defer splitter.deinit(alloc);
    var pctx: ProxyCtx = .{
        .alloc = alloc,
        .master_fd = master_fd,
        .stdout_is_tty = c.isatty(c.STDOUT_FILENO) == 1,
        .engine = &engine,
        .output = &output,
    };
    defer pctx.deinit();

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
        const nfds: c.nfds_t = if (stdin_open) 2 else 1;
        const rc = c.poll(&fds, nfds, 50);
        if (rc < 0) {
            if (c._errno().* == @intFromEnum(c.E.INTR)) continue;
            break;
        }
        if (rc == 0) continue;

        if ((fds[0].revents & (c.POLL.IN | c.POLL.HUP)) != 0) {
            const n = c.read(master_fd, &io_buf, io_buf.len);
            if (n <= 0) break;
            try splitter.feed(alloc, io_buf[0..@intCast(n)], &pctx, ProxyCtx.onPassthrough, ProxyCtx.onBel2Body);
        }

        if (stdin_open and (fds[1].revents & c.POLL.IN) != 0) {
            const n = c.read(c.STDIN_FILENO, &io_buf, io_buf.len);
            if (n <= 0) {
                stdin_open = false;
            } else {
                writeAllFd(master_fd, io_buf[0..@intCast(n)]);
            }
        } else if (stdin_open and (fds[1].revents & c.POLL.HUP) != 0) {
            stdin_open = false;
        }
    }

    _ = c.close(master_fd);
    var status: c_int = 0;
    _ = c.waitpid(pid, &status, 0);
}
