// SPDX-License-Identifier: GPL-3.0-or-later
using System.Buffers.Binary;
using System.IO;
using System.IO.Compression;
using System.Security.Cryptography;
using System.Text;

namespace BloodborneLauncher.Core
{
    public static class StockFiles
    {
        public static readonly string[] ReferenceFiles = { "lamp2lamp.bin", "lamp2lamp-bosses.bin" };

        private static readonly string[] RegionFolders = { "dvdroot_ps4/msg/" };

        public static bool Counted(string relative) =>
            !RegionFolders.Any(folder => relative.StartsWith(folder, StringComparison.OrdinalIgnoreCase));

        private const int LargestUnpacked = 64 << 20;

        public static Dictionary<string, string> References(string engineDir)
        {
            var result = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
            foreach (var name in ReferenceFiles)
            {
                var file = Path.Combine(engineDir, name);
                try
                {
                    if (!File.Exists(file)) continue;
                    foreach (var (relative, sha) in ReadPatchRows(File.ReadAllBytes(file)))
                        if (Counted(relative)) result.TryAdd(relative, sha);
                }
                catch (Exception e) when (e is IOException or UnauthorizedAccessException or InvalidDataException)
                {
                }
            }
            return result;
        }

        public static List<(string Relative, string Sha)> ReadPatchRows(byte[] file)
        {
            if (file.Length < 8 || file[0] != 'L' || file[1] != '2' || file[2] != 'L' || file[3] != 'P')
                throw new InvalidDataException("not a Lamp2Lamp patch file");
            var size = BinaryPrimitives.ReadUInt32LittleEndian(file.AsSpan(4));
            if (size > LargestUnpacked) throw new InvalidDataException("damaged Lamp2Lamp patch file");
            byte[] body;
            using (var stream = new ZLibStream(new MemoryStream(file, 8, file.Length - 8), CompressionMode.Decompress))
            {
                body = new byte[size];
                var made = 0;
                int read;
                while (made < body.Length && (read = stream.Read(body, made, body.Length - made)) > 0) made += read;
                if (made != body.Length || stream.ReadByte() != -1) throw new InvalidDataException("damaged Lamp2Lamp patch file");
            }

            var at = 0;
            ReadOnlySpan<byte> Take(int count)
            {
                if (count < 0 || count > body.Length - at) throw new InvalidDataException("damaged Lamp2Lamp patch file");
                var here = body.AsSpan(at, count);
                at += count;
                return here;
            }
            uint U32() => BinaryPrimitives.ReadUInt32LittleEndian(Take(4));

            var rows = new List<(string, string)>();
            var count = U32();
            for (var i = 0u; i < count; i++)
            {
                var nameLength = BinaryPrimitives.ReadUInt16LittleEndian(Take(2));
                var name = Encoding.UTF8.GetString(Take(nameLength));
                var input = Convert.ToHexString(Take(32)).ToLowerInvariant();
                Take(32);
                U32();
                var operations = U32();
                for (var k = 0u; k < operations; k++)
                {
                    var where = U32();
                    var length = U32();
                    if (where != 0xFFFFFFFFu) continue;
                    if (length > int.MaxValue) throw new InvalidDataException("damaged Lamp2Lamp patch file");
                    Take((int)length);
                }
                rows.Add((name, input));
            }
            if (at != body.Length) throw new InvalidDataException("damaged Lamp2Lamp patch file");
            return rows;
        }

        public static byte[] Unpack(byte[] data)
        {
            if (data.Length < 4 || data[0] != 'D' || data[1] != 'C' || data[2] != 'X' || data[3] != 0) return data;
            if (data.Length < 0x4C || Encoding.ASCII.GetString(data, 0x28, 4) != "DFLT")
                throw new InvalidDataException("unsupported DCX format");
            var dca = data.AsSpan(0x2C).IndexOf("DCA\0"u8);
            if (dca < 0) throw new InvalidDataException("DCX without a DCA header");
            dca += 0x2C;
            if (dca + 8 > data.Length) throw new InvalidDataException("DCX without a DCA header");
            var begin = (long)dca + BinaryPrimitives.ReadUInt32BigEndian(data.AsSpan(dca + 4));
            var size = BinaryPrimitives.ReadUInt32BigEndian(data.AsSpan(0x1C));
            if (begin < dca + 8 || begin >= data.Length || size == 0 || size > LargestUnpacked)
                throw new InvalidDataException("invalid DCX header");
            using var stream = new ZLibStream(new MemoryStream(data, (int)begin, data.Length - (int)begin), CompressionMode.Decompress);
            var raw = new byte[size];
            var made = 0;
            int read;
            while (made < raw.Length && (read = stream.Read(raw, made, raw.Length - made)) > 0) made += read;
            if (made != size || stream.ReadByte() != -1) throw new InvalidDataException("invalid DCX compressed data or size");
            return raw;
        }

        public static List<string> Changed(string gameDir, string? updateDir, IReadOnlyDictionary<string, string> references)
        {
            var changed = new List<string>();
            foreach (var (relative, sha) in references.OrderBy(r => r.Key, StringComparer.Ordinal))
            {
                var source = new[] { updateDir, gameDir }
                    .Where(d => !string.IsNullOrEmpty(d))
                    .Select(d => Path.Combine(d!, relative.Replace('/', Path.DirectorySeparatorChar)))
                    .FirstOrDefault(File.Exists);
                if (source == null) continue;
                byte[] packed;
                try
                {
                    packed = File.ReadAllBytes(source);
                }
                catch (Exception e) when (e is IOException or UnauthorizedAccessException)
                {
                    continue;
                }
                string found;
                try
                {
                    found = Convert.ToHexString(SHA256.HashData(Unpack(packed))).ToLowerInvariant();
                }
                catch (InvalidDataException)
                {
                    found = "";
                }
                if (found != sha) changed.Add(relative);
            }
            return changed;
        }

        public static string? Warning(string gameDir, string? updateDir, string engineDir)
        {
            var references = References(engineDir);
            if (references.Count == 0) return null;
            var changed = Changed(gameDir, updateDir, references);
            if (changed.Count == 0) return null;
            var shown = string.Join(", ", changed.Take(4).Select(Path.GetFileName));
            var more = changed.Count > 4 ? L.F($" and {changed.Count - 4} more") : "";
            return L.F($"These game files are not the plain 1.09 ones: {shown}{more}. A modded 1.09 update (a 60 FPS patch, for example) changes them, and with it the screen can stay black after Rom, and Lamp2Lamp and the Dream mirror stay off. Put the plain 1.09 update back: dump it again, or copy its files over these.");
        }
    }
}
