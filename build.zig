const std = @import("std");

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{});
    const optimize = b.standardOptimizeOption(.{});
    const mode = b.option([]const u8, "mode", "Make build mode") orelse
        switch (optimize) {
            .Debug => "dbg",
            .ReleaseSmall => "tinyrel",
            else => "rel",
        };
    const target_name = switch (target.result.os.tag) {
        .linux => "Linux",
        .macos => "Darwin",
        .windows => "Windows_NT",
        else => {
            b.getInstallStep().dependOn(&b.addFail("Make supports Linux, macOS, and Windows targets").step);
            return;
        },
    };
    const host = @import("builtin");
    const is_linux_musl = target.result.os.tag == .linux and target.query.abi == .musl;
    if (target.result.os.tag == .linux and target.query.abi != null and !is_linux_musl and
        (host.os.tag != .linux or target.result.cpu.arch != host.cpu.arch or target.result.abi != host.abi))
    {
        b.getInstallStep().dependOn(&b.addFail("Make cannot honor the requested Linux ABI").step);
        return;
    }
    if (target.result.os.tag == .macos and
        @import("builtin").os.tag == .macos and
        target.result.cpu.arch != @import("builtin").cpu.arch)
    {
        b.getInstallStep().dependOn(&b.addFail("Make does not support native macOS cross-architecture builds").step);
        return;
    }
    if (target.result.os.tag == .windows and
        target.result.cpu.arch != .x86_64)
    {
        b.getInstallStep().dependOn(&b.addFail("Make supports only x86_64 Windows targets").step);
        return;
    }
    const is_windows = target.result.os.tag == .windows;
    const exe_name = b.fmt("kosh{s}{s}", .{
        if (std.mem.eql(u8, mode, "rel")) "" else b.fmt("-{s}", .{mode}),
        if (is_windows) ".exe" else if (std.mem.eql(u8, mode, "cosmo")) ".com" else "",
    });
    const make = b.addSystemCommand(&.{ "make", "-C" });
    make.addDirectoryArg(b.path("src"));
    make.addArg("kosh");
    make.has_side_effects = true;
    make.addArgs(&.{ b.fmt("MODE={s}", .{mode}), b.fmt("TARGET={s}", .{target_name}) });
    if (is_linux_musl) make.addArg("LINUX_ZIG=1");
    if (target.query.cpu_arch) |arch| {
        make.addArg(b.fmt("ARCH={s}", .{@tagName(arch)}));
    }
    if (is_windows) {
        if (target.query.abi) |abi| make.addArg(b.fmt("WINDOWS_ABI={s}", .{@tagName(abi)}));
    }
    if (b.option(bool, "no-toiletline", "Build without the interactive editor") orelse false)
        make.addArg("NO_TOILETLINE=1");
    if (b.option(bool, "no-koshkit", "Build without bundled utilities") orelse false)
        make.addArg("NO_KOSHKIT=1");
    if (b.option([]const u8, "pgo", "Make PGO instrumentation mode")) |pgo|
        make.addArg(b.fmt("PGO={s}", .{pgo}));
    if (b.option([]const u8, "pgo-profile", "LLVM profile path")) |profile| {
        const profile_path: std.Build.LazyPath = if (std.fs.path.isAbsolute(profile))
            .{ .cwd_relative = profile }
        else
            b.path(profile);
        make.addPrefixedFileArg("PGO_PROFILE=", profile_path);
    }
    const executable = make.addPrefixedOutputFileArg("OUTPUT_PATH=", exe_name);
    const install_exe = b.addInstallBinFile(executable, exe_name);
    b.getInstallStep().dependOn(&install_exe.step);

    if (b.option([]const u8, "link-moods", "Link bash, dash, or sh beside kosh, separated by commas")) |list| {
        addMoodLinks(b, install_exe, executable, exe_name, list, is_windows);
    }

    const run_step = b.step("run", "Build and run kosh");
    const run_cmd = std.Build.Step.Run.create(b, "run kosh");
    run_cmd.addFileArg(executable);
    if (b.args) |args| run_cmd.addArgs(args);
    run_step.dependOn(&run_cmd.step);
}

/// On non-Windows targets, scripts/link-moods.sh creates a relative link for
/// each mood beside the executable and refuses to replace unrelated files.
/// On Windows, each mood gets its own MOOD.exe copy.
fn addMoodLinks(b: *std.Build, install_exe: *std.Build.Step.InstallFile, executable: std.Build.LazyPath, exe_name: []const u8, list: []const u8, is_windows: bool) void {
    var moods: std.ArrayList([]const u8) = .empty;
    var names = std.mem.splitScalar(u8, list, ',');

    while (names.next()) |name| {
        if (std.mem.eql(u8, name, "kosh")) continue;
        if (!std.mem.eql(u8, name, "bash") and !std.mem.eql(u8, name, "dash") and !std.mem.eql(u8, name, "sh")) {
            const fail = b.addFail(b.fmt("-Dlink-moods takes bash, dash, sh, or kosh, not '{s}'", .{name}));
            b.getInstallStep().dependOn(&fail.step);
            return;
        }
        moods.append(b.allocator, name) catch @panic("out of memory");
    }

    if (is_windows) {
        for (moods.items) |mood| {
            b.getInstallStep().dependOn(&b.addInstallBinFile(executable, b.fmt("{s}.exe", .{mood})).step);
        }
        return;
    }

    const links = b.addSystemCommand(&.{"sh"});
    links.addFileArg(b.path("scripts/link-moods.sh"));
    links.addArg(b.getInstallPath(.bin, ""));
    links.addArg(exe_name);
    links.addArgs(moods.items);
    links.step.dependOn(&install_exe.step);
    b.getInstallStep().dependOn(&links.step);
}
