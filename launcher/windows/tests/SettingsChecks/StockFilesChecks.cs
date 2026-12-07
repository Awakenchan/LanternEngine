// SPDX-License-Identifier: GPL-3.0-or-later
using System.Buffers.Binary;
using System.IO.Compression;
using System.Security.Cryptography;
using System.Text;
using BloodborneLauncher.Core;

static class StockFilesChecks
{
    public static void Run(Action<bool, string> require, string root)
    {
        var stock = Encoding.ASCII.GetBytes(string.Concat(Enumerable.Repeat("MSB stock 1.09 ", 400)));
        var modded = Encoding.ASCII.GetBytes(string.Concat(Enumerable.Repeat("MSB 60 FPS mod ", 400)));
        require(StockFiles.Unpack(Dcx(stock)).AsSpan().SequenceEqual(stock), "A DFLT DCX unpacks to its data");
        require(StockFiles.Unpack(stock).AsSpan().SequenceEqual(stock), "A file without DCX is read as it is");

        const string map = "dvdroot_ps4/map/mapstudio/m22_00_00_00.msb.dcx";
        const string events = "dvdroot_ps4/event/m22_00_00_00.emevd.dcx";
        const string absent = "dvdroot_ps4/event/m99_00_00_00.emevd.dcx";
        const string menu = "dvdroot_ps4/msg/engus/menu.msgbnd.dcx";
        var patch = Patch((map, Sha(stock)), (events, Sha(stock)), (absent, Sha(stock)), (menu, Sha(stock)));
        var rows = StockFiles.ReadPatchRows(patch);
        require(rows.Count == 4 && rows[0] == (map, Sha(stock)) && rows[1].Relative == events, "The patch rows give each file's 1.09 hash");
        require(!StockFiles.Counted(menu) && StockFiles.Counted(map) && StockFiles.Counted(events), "Region text files do not count, map and event files do");

        var engine = Path.Combine(root, "stock-engine");
        var game = Path.Combine(root, "stock-game", "CUSA03173");
        var update = Path.Combine(root, "stock-game", "CUSA03173-UPDATE");
        Directory.CreateDirectory(engine);
        File.WriteAllBytes(Path.Combine(engine, "lamp2lamp-bosses.bin"), patch);
        Write(game, map, Dcx(stock));
        Write(game, events, Dcx(stock));
        Write(game, menu, Dcx(modded));

        var references = StockFiles.References(engine);
        require(references.Count == 3 && !references.ContainsKey(menu), "The references come from the engine's Lamp2Lamp files, without region text");
        require(StockFiles.Changed(game, null, references).Count == 0, "Plain 1.09 files are not reported");
        require(StockFiles.Warning(game, null, engine) == null, "Plain 1.09 files give no warning");

        Write(game, map, Dcx(modded));
        var changed = StockFiles.Changed(game, null, references);
        require(changed.SequenceEqual(new[] { map }), "A changed map file is reported");
        var warning = StockFiles.Warning(game, null, engine);
        require(warning != null && warning.Contains("m22_00_00_00.msb.dcx") && warning.Contains("1.09"), "The warning names the changed file and 1.09");

        Write(update, map, Dcx(stock));
        require(StockFiles.Changed(game, update, references).Count == 0, "The update's file is checked before the game's");
        Write(update, events, Dcx(modded));
        require(StockFiles.Changed(game, update, references).SequenceEqual(new[] { events }), "A changed file in the update is reported");

        Write(game, map, Encoding.ASCII.GetBytes("DCX\0broken"));
        require(StockFiles.Changed(game, null, references).Contains(map), "A damaged DCX counts as changed");

        require(StockFiles.Warning(game, null, Path.Combine(root, "no-engine")) == null, "No reference files, no warning");
        require(Throws(() => StockFiles.ReadPatchRows(patch[..(patch.Length / 2)])), "A cut patch file is refused");
        require(Throws(() => StockFiles.ReadPatchRows(Wrap(Row(map, 0xFFFFFFF0u)))), "A huge data length is refused as damaged");
        require(Throws(() => StockFiles.ReadPatchRows(Wrap(Row(map, 0x80000000u)))), "A data length past int is refused as damaged");
        var longer = Wrap(Row(map, 4u));
        BinaryPrimitives.WriteUInt32LittleEndian(longer.AsSpan(4), BinaryPrimitives.ReadUInt32LittleEndian(longer.AsSpan(4)) - 2);
        require(Throws(() => StockFiles.ReadPatchRows(longer)), "A body longer than its header size is refused");

        require(typeof(StockFiles).Assembly.GetName().Name == "LanternEngine", "The checks run against the Avalonia launcher's build");
        var played = Path.Combine(root, "play-game", "CUSA03173");
        Write(played, "eboot.bin", new byte[16]);
        Write(played, "sce_sys/param.sfo", Sfo(("TITLE_ID", "CUSA03173"), ("APP_VER", "01.09")));
        Write(played, map, Dcx(stock));
        Write(played, events, Dcx(stock));
        var clean = GameCheck.InspectWithFiles(played, engine);
        require(clean.Health == Health.Good, $"The Play page shows a plain 1.09 game as good ({clean.Health}: {clean.Summary})");
        Write(played, map, Dcx(modded));
        var flagged = GameCheck.InspectWithFiles(played, engine);
        require(flagged.Health == Health.Warning && flagged.Summary.Contains("m22_00_00_00.msb.dcx") && flagged.TitleId == "CUSA03173",
            "The Play page warns about a modded 1.09 file and keeps the title");

        var template = FindTemplate();
        foreach (var name in StockFiles.ReferenceFiles)
        {
            var real = StockFiles.ReadPatchRows(File.ReadAllBytes(Path.Combine(template, name)));
            require(real.Count > 0 && real.All(r => r.Relative.StartsWith("dvdroot_ps4/", StringComparison.Ordinal) && r.Sha.Length == 64),
                $"The shipped {name} reads as rows of 1.09 hashes");
        }
        var shipped = StockFiles.References(template);
        require(shipped.ContainsKey(map) && !shipped.Keys.Any(k => k.StartsWith("dvdroot_ps4/msg/", StringComparison.Ordinal)),
            "The shipped references cover the Rom map file and leave the region text out");
    }

    public static void Report(string game, string engine)
    {
        var references = StockFiles.References(engine);
        var changed = StockFiles.Changed(game, GameCheck.UpdateFolder(game), references);
        Console.WriteLine($"stock files: {references.Count} checked, {changed.Count} changed{(changed.Count > 0 ? ": " + string.Join(", ", changed) : "")}");
    }

    private static bool Throws(Action action)
    {
        try
        {
            action();
            return false;
        }
        catch (InvalidDataException)
        {
            return true;
        }
    }

    private static string FindTemplate()
    {
        for (var dir = new DirectoryInfo(AppContext.BaseDirectory); dir != null; dir = dir.Parent)
        {
            var path = Path.Combine(dir.FullName, "package-template", "engine");
            if (File.Exists(Path.Combine(path, "lamp2lamp.bin"))) return path;
        }
        throw new FileNotFoundException("package-template/engine/lamp2lamp.bin");
    }

    private static void Write(string folder, string relative, byte[] data)
    {
        var path = Path.Combine(folder, relative.Replace('/', Path.DirectorySeparatorChar));
        Directory.CreateDirectory(Path.GetDirectoryName(path)!);
        File.WriteAllBytes(path, data);
    }

    private static byte[] Sfo(params (string Key, string Value)[] entries)
    {
        var keys = new MemoryStream();
        var values = new MemoryStream();
        var table = new MemoryStream();
        using var t = new BinaryWriter(table);
        foreach (var (key, value) in entries)
        {
            var data = Encoding.UTF8.GetBytes(value + "\0");
            t.Write((ushort)keys.Length);
            t.Write((ushort)0x204);
            t.Write(data.Length);
            t.Write(data.Length);
            t.Write((int)values.Length);
            keys.Write(Encoding.ASCII.GetBytes(key + "\0"));
            values.Write(data);
        }
        t.Flush();
        var keyStart = 20 + (int)table.Length;
        var valueStart = keyStart + (int)keys.Length;
        using var file = new MemoryStream();
        using var w = new BinaryWriter(file);
        w.Write("\0PSF"u8.ToArray());
        w.Write(0x101);
        w.Write(keyStart);
        w.Write(valueStart);
        w.Write(entries.Length);
        w.Write(table.ToArray());
        w.Write(keys.ToArray());
        w.Write(values.ToArray());
        w.Flush();
        return file.ToArray();
    }

    private static string Sha(byte[] data) => Convert.ToHexString(SHA256.HashData(data)).ToLowerInvariant();

    private static byte[] Zlib(byte[] data)
    {
        using var output = new MemoryStream();
        using (var z = new ZLibStream(output, CompressionLevel.Optimal, leaveOpen: true)) z.Write(data);
        return output.ToArray();
    }

    private static byte[] Dcx(byte[] raw)
    {
        var packed = Zlib(raw);
        var file = new byte[0x4C + packed.Length];
        "DCX\0"u8.CopyTo(file);
        BinaryPrimitives.WriteUInt32BigEndian(file.AsSpan(0x1C), (uint)raw.Length);
        BinaryPrimitives.WriteUInt32BigEndian(file.AsSpan(0x20), (uint)packed.Length);
        "DFLT"u8.CopyTo(file.AsSpan(0x28));
        "DCA\0"u8.CopyTo(file.AsSpan(0x44));
        BinaryPrimitives.WriteUInt32BigEndian(file.AsSpan(0x48), 8);
        packed.CopyTo(file, 0x4C);
        return file;
    }

    private static byte[] Row(string name, uint dataLength)
    {
        using var body = new MemoryStream();
        using (var w = new BinaryWriter(body, Encoding.UTF8, leaveOpen: true))
        {
            w.Write(1u);
            var bytes = Encoding.UTF8.GetBytes(name);
            w.Write((ushort)bytes.Length);
            w.Write(bytes);
            w.Write(new byte[64]);
            w.Write(4u);
            w.Write(1u);
            w.Write(0xFFFFFFFFu);
            w.Write(dataLength);
            w.Write("MSB "u8.ToArray());
        }
        return body.ToArray();
    }

    private static byte[] Wrap(byte[] raw)
    {
        var packed = Zlib(raw);
        var file = new byte[8 + packed.Length];
        "L2LP"u8.CopyTo(file);
        BinaryPrimitives.WriteUInt32LittleEndian(file.AsSpan(4), (uint)raw.Length);
        packed.CopyTo(file, 8);
        return file;
    }

    private static byte[] Patch(params (string Name, string Sha)[] rows)
    {
        using var body = new MemoryStream();
        using (var w = new BinaryWriter(body, Encoding.UTF8, leaveOpen: true))
        {
            w.Write((uint)rows.Length);
            foreach (var (name, sha) in rows)
            {
                var bytes = Encoding.UTF8.GetBytes(name);
                w.Write((ushort)bytes.Length);
                w.Write(bytes);
                w.Write(Convert.FromHexString(sha));
                w.Write(new byte[32]);
                w.Write(4u);
                w.Write(1u);
                w.Write(0xFFFFFFFFu);
                w.Write(4u);
                w.Write("MSB "u8.ToArray());
            }
        }
        var raw = body.ToArray();
        var packed = Zlib(raw);
        var file = new byte[8 + packed.Length];
        "L2LP"u8.CopyTo(file);
        BinaryPrimitives.WriteUInt32LittleEndian(file.AsSpan(4), (uint)raw.Length);
        packed.CopyTo(file, 8);
        return file;
    }
}
