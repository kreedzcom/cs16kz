const std = @import("std");
const Io = std.Io;
const Md5 = std.crypto.hash.Md5;

pub fn main(init: std.process.Init) !void {
    const args = try init.minimal.args.toSlice(init.arena.allocator());
    if (args.len != 4) return error.InvalidArguments;

    const file = try Io.Dir.cwd().openFile(init.io, args[1], .{});
    defer file.close(init.io);

    var md5 = Md5.init(.{});
    var buffer: [65536]u8 = undefined;
    while (true) {
        const size = file.readStreaming(init.io, &.{&buffer}) catch |err| switch (err) {
            error.EndOfStream => break,
            else => return err,
        };
        if (size == 0) break;
        md5.update(buffer[0..size]);
    }

    var digest: [Md5.digest_length]u8 = undefined;
    md5.final(&digest);
    const hex = std.fmt.bytesToHex(digest, .lower);

    // CI and release consume the module name, version and binary checksum.
    var output_buffer: [256]u8 = undefined;
    var output = Io.File.Writer.init(.stdout(), init.io, &output_buffer);
    try output.interface.print("  {s:<14} {s:<26} md5 {s}\n", .{ args[2], args[3], &hex });
    try output.interface.flush();
}
