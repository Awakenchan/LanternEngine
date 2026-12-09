// SPDX-License-Identifier: GPL-3.0-or-later
using System.Buffers.Binary;
using System.IO.Compression;
using System.Text;
using BloodborneLauncher.Core;

static class IconGolden
{
    public static readonly (int Width, int Height, int Color, int[] Filters, byte[] Pixels, byte[]? Palette, byte[]? Alpha)[] Images =
    {
        (3, 2, 6, new[] { 1, 4 }, new byte[] { 10, 20, 30, 255, 200, 100, 50, 128, 1, 2, 3, 4, 250, 240, 230, 220, 9, 8, 7, 6, 128, 64, 32, 0 }, null, null),
        (2, 2, 3, new[] { 2, 3 }, new byte[] { 0, 1, 2, 1 }, new byte[] { 255, 0, 0, 0, 255, 0, 0, 0, 255 }, new byte[] { 255, 100 }),
        (2, 1, 2, new[] { 0 }, new byte[] { 1, 2, 3, 4, 5, 6 }, null, null),
    };

    public static string Text()
    {
        var text = new StringBuilder();
        foreach (var image in Images)
        {
            var decoded = PngPixels.Decode(Encode(image)) ?? throw new InvalidOperationException("the launcher could not decode a test PNG");
            text.Append($"icon {Convert.ToHexString(PngPixels.RgbaFile(decoded)).ToLowerInvariant()}\n");
        }
        return text.ToString();
    }

    private static int Channels(int color) => color switch { 6 => 4, 2 => 3, _ => 1 };

    private static int Paeth(int a, int b, int c)
    {
        var p = a + b - c;
        int pa = Math.Abs(p - a), pb = Math.Abs(p - b), pc = Math.Abs(p - c);
        return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
    }

    private static byte[] Encode((int Width, int Height, int Color, int[] Filters, byte[] Pixels, byte[]? Palette, byte[]? Alpha) image)
    {
        var channels = Channels(image.Color);
        var stride = image.Width * channels;
        var raw = new List<byte>();
        for (var y = 0; y < image.Height; y++)
        {
            var filter = image.Filters[y];
            raw.Add((byte)filter);
            for (var x = 0; x < stride; x++)
            {
                int value = image.Pixels[y * stride + x];
                int left = x >= channels ? image.Pixels[y * stride + x - channels] : 0;
                int up = y > 0 ? image.Pixels[(y - 1) * stride + x] : 0;
                int corner = x >= channels && y > 0 ? image.Pixels[(y - 1) * stride + x - channels] : 0;
                var predicted = filter switch { 1 => left, 2 => up, 3 => (left + up) / 2, 4 => Paeth(left, up, corner), _ => 0 };
                raw.Add((byte)(value - predicted));
            }
        }
        using var packed = new MemoryStream();
        using (var deflate = new ZLibStream(packed, CompressionLevel.Optimal, true)) deflate.Write(raw.ToArray());
        using var png = new MemoryStream();
        png.Write(new byte[] { 0x89, (byte)'P', (byte)'N', (byte)'G', 0x0D, 0x0A, 0x1A, 0x0A });
        var header = new byte[13];
        BinaryPrimitives.WriteUInt32BigEndian(header, (uint)image.Width);
        BinaryPrimitives.WriteUInt32BigEndian(header.AsSpan(4), (uint)image.Height);
        header[8] = 8;
        header[9] = (byte)image.Color;
        Chunk(png, "IHDR", header);
        if (image.Palette != null) Chunk(png, "PLTE", image.Palette);
        if (image.Alpha != null) Chunk(png, "tRNS", image.Alpha);
        Chunk(png, "IDAT", packed.ToArray());
        Chunk(png, "IEND", Array.Empty<byte>());
        return png.ToArray();
    }

    private static void Chunk(Stream png, string type, byte[] data)
    {
        var length = new byte[4];
        BinaryPrimitives.WriteUInt32BigEndian(length, (uint)data.Length);
        png.Write(length);
        var typed = Encoding.ASCII.GetBytes(type).Concat(data).ToArray();
        png.Write(typed);
        var crc = new byte[4];
        BinaryPrimitives.WriteUInt32BigEndian(crc, Crc(typed));
        png.Write(crc);
    }

    private static uint Crc(byte[] data)
    {
        var crc = 0xFFFFFFFFu;
        foreach (var b in data)
        {
            crc ^= b;
            for (var k = 0; k < 8; k++) crc = (crc & 1) != 0 ? 0xEDB88320u ^ (crc >> 1) : crc >> 1;
        }
        return crc ^ 0xFFFFFFFFu;
    }
}
