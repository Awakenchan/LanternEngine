// SPDX-License-Identifier: GPL-3.0-or-later
using System.Buffers.Binary;
using System.IO;
using System.IO.Compression;

namespace BloodborneLauncher.Core
{
    public static class PngPixels
    {
        public const int MaxSide = 1024;
        private static readonly byte[] Signature = { 0x89, (byte)'P', (byte)'N', (byte)'G', 0x0D, 0x0A, 0x1A, 0x0A };

        public sealed record Image(int Width, int Height, byte[] Rgba);

        public static Image? Decode(byte[] png)
        {
            if (png.Length < 8 || !png.AsSpan(0, 8).SequenceEqual(Signature)) return null;
            int width = 0, height = 0, depth = 0, color = -1, interlace = 0;
            byte[]? palette = null, alpha = null;
            using var idat = new MemoryStream();
            for (var at = 8; at + 12 <= png.Length;)
            {
                var length = (int)BinaryPrimitives.ReadUInt32BigEndian(png.AsSpan(at, 4));
                if (length < 0 || at + 12L + length > png.Length) return null;
                var type = System.Text.Encoding.ASCII.GetString(png, at + 4, 4);
                var body = png.AsSpan(at + 8, length);
                switch (type)
                {
                    case "IHDR" when length >= 13:
                        width = (int)BinaryPrimitives.ReadUInt32BigEndian(body);
                        height = (int)BinaryPrimitives.ReadUInt32BigEndian(body[4..]);
                        depth = body[8];
                        color = body[9];
                        interlace = body[12];
                        break;
                    case "PLTE":
                        palette = body.ToArray();
                        break;
                    case "tRNS":
                        alpha = body.ToArray();
                        break;
                    case "IDAT":
                        idat.Write(body);
                        break;
                }
                if (type == "IEND") break;
                at += 12 + length;
            }
            var channels = color switch { 0 => 1, 2 => 3, 3 => 1, 4 => 2, 6 => 4, _ => 0 };
            if (width <= 0 || height <= 0 || width > MaxSide || height > MaxSide || depth != 8 || channels == 0 || interlace != 0 ||
                (color == 3 && palette == null))
                return null;
            var stride = width * channels;
            var raw = new byte[(stride + 1) * height];
            idat.Position = 0;
            using (var inflate = new ZLibStream(idat, CompressionMode.Decompress))
            {
                var read = 0;
                int n;
                while (read < raw.Length && (n = inflate.Read(raw, read, raw.Length - read)) > 0) read += n;
                if (read != raw.Length) return null;
            }
            var pixels = new byte[stride * height];
            for (var y = 0; y < height; y++)
            {
                var filter = raw[y * (stride + 1)];
                for (var x = 0; x < stride; x++)
                {
                    var value = raw[y * (stride + 1) + 1 + x];
                    int left = x >= channels ? pixels[y * stride + x - channels] : 0;
                    int up = y > 0 ? pixels[(y - 1) * stride + x] : 0;
                    int corner = x >= channels && y > 0 ? pixels[(y - 1) * stride + x - channels] : 0;
                    pixels[y * stride + x] = filter switch
                    {
                        0 => value,
                        1 => (byte)(value + left),
                        2 => (byte)(value + up),
                        3 => (byte)(value + (left + up) / 2),
                        4 => (byte)(value + Paeth(left, up, corner)),
                        _ => throw new InvalidDataException("bad PNG filter"),
                    };
                }
            }
            var rgba = new byte[width * height * 4];
            for (var i = 0; i < width * height; i++)
            {
                byte r, g, b, a = 255;
                switch (color)
                {
                    case 0:
                        r = g = b = pixels[i];
                        break;
                    case 4:
                        r = g = b = pixels[i * 2];
                        a = pixels[i * 2 + 1];
                        break;
                    case 2:
                        r = pixels[i * 3];
                        g = pixels[i * 3 + 1];
                        b = pixels[i * 3 + 2];
                        break;
                    case 3:
                        var index = pixels[i];
                        if (index * 3 + 2 >= palette!.Length) return null;
                        r = palette[index * 3];
                        g = palette[index * 3 + 1];
                        b = palette[index * 3 + 2];
                        if (alpha != null && index < alpha.Length) a = alpha[index];
                        break;
                    default:
                        r = pixels[i * 4];
                        g = pixels[i * 4 + 1];
                        b = pixels[i * 4 + 2];
                        a = pixels[i * 4 + 3];
                        break;
                }
                rgba[i * 4] = r;
                rgba[i * 4 + 1] = g;
                rgba[i * 4 + 2] = b;
                rgba[i * 4 + 3] = a;
            }
            return new Image(width, height, rgba);
        }

        private static int Paeth(int a, int b, int c)
        {
            var p = a + b - c;
            int pa = Math.Abs(p - a), pb = Math.Abs(p - b), pc = Math.Abs(p - c);
            return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
        }

        public static byte[] RgbaFile(Image image)
        {
            var file = new byte[8 + image.Rgba.Length];
            BinaryPrimitives.WriteUInt32LittleEndian(file.AsSpan(0, 4), (uint)image.Width);
            BinaryPrimitives.WriteUInt32LittleEndian(file.AsSpan(4, 4), (uint)image.Height);
            image.Rgba.CopyTo(file, 8);
            return file;
        }
    }
}
