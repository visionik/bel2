const std = @import("std");
const builtin = @import("builtin");

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{});
    const optimize = b.standardOptimizeOption(.{});
    const enable_opus = b.option(bool, "opus", "Link libopus for Opus codec support (default: true)") orelse true;

    const opts = b.addOptions();
    opts.addOption(bool, "enable_opus", enable_opus);

    const bel2_mod = b.addModule("bel2", .{
        .root_source_file = b.path("src/root.zig"),
        .target = target,
        .optimize = optimize,
        .link_libc = true,
    });
    bel2_mod.addOptions("build_options", opts);
    linkPlatformDeps(b, bel2_mod, target.result.os.tag, enable_opus);

    // Executable: bel2-run PTY proxy
    const exe_mod = b.createModule(.{
        .root_source_file = b.path("src/bel2_run.zig"),
        .target = target,
        .optimize = optimize,
        .link_libc = true,
    });
    exe_mod.addImport("bel2", bel2_mod);
    exe_mod.addOptions("build_options", opts);
    linkPlatformDeps(b, exe_mod, target.result.os.tag, enable_opus);

    const exe = b.addExecutable(.{
        .name = "bel2-run",
        .root_module = exe_mod,
    });
    b.installArtifact(exe);

    // Unit tests (Layers 1, 2, 3)
    const test_mod = b.createModule(.{
        .root_source_file = b.path("src/root.zig"),
        .target = target,
        .optimize = optimize,
        .link_libc = true,
    });
    test_mod.addOptions("build_options", opts);
    linkPlatformDeps(b, test_mod, target.result.os.tag, enable_opus);

    const unit_tests = b.addTest(.{
        .root_module = test_mod,
    });
    const run_unit_tests = b.addRunArtifact(unit_tests);
    const test_step = b.step("test", "Run pure-Zig Layer 1/2/3 unit tests");
    test_step.dependOn(&run_unit_tests.step);
}

fn linkPlatformDeps(
    b: *std.Build,
    mod: *std.Build.Module,
    os_tag: std.Target.Os.Tag,
    enable_opus: bool,
) void {
    if (os_tag == .macos) {
        mod.linkFramework("AudioToolbox", .{});
        mod.linkFramework("CoreAudio", .{});
        mod.linkFramework("CoreFoundation", .{});
        if (enable_opus) {
            // Support both Apple Silicon (/opt/homebrew) and Intel (/usr/local) Homebrew prefixes.
            mod.addIncludePath(.{ .cwd_relative = "/opt/homebrew/include" });
            mod.addLibraryPath(.{ .cwd_relative = "/opt/homebrew/lib" });
            mod.addIncludePath(.{ .cwd_relative = "/usr/local/include" });
            mod.addLibraryPath(.{ .cwd_relative = "/usr/local/lib" });
            mod.linkSystemLibrary("opus", .{});
        }
    } else if (enable_opus) {
        _ = b;
        mod.linkSystemLibrary("opus", .{});
    }
}
