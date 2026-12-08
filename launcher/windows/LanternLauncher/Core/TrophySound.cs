// SPDX-License-Identifier: GPL-3.0-or-later
using System.Buffers.Binary;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;

namespace BloodborneLauncher.Core
{
    public static partial class TrophySound
    {
        public const int Rate = 44100;
        public const int Channels = 2;
        private static readonly TimeSpan DecodeLimit = TimeSpan.FromSeconds(30);

        public static string? CachedWav(string file)
        {
            try
            {
                if (file.Length == 0 || !File.Exists(file)) return null;
                var info = new FileInfo(file);
                var stamp = $"{info.FullName}|{info.Length}|{info.LastWriteTimeUtc.Ticks}";
                var name = Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(stamp)))[..16].ToLowerInvariant();
                var folder = Path.Combine(Paths.ConfigDir, "trophy-sound");
                var cached = Path.Combine(folder, name + ".wav");
                if (File.Exists(cached)) return cached;
                var wav = Chime.Scaled(file, 1.0) ?? Decode(info.FullName);
                if (wav == null) return null;
                Directory.CreateDirectory(folder);
                var temporary = cached + ".part";
                File.WriteAllBytes(temporary, wav);
                File.Move(temporary, cached, true);
                return cached;
            }
            catch (Exception e) when (e is IOException or UnauthorizedAccessException)
            {
                return null;
            }
        }

        public static byte[] Wav(ReadOnlySpan<byte> pcm, int rate, int channels)
        {
            var wav = new byte[44 + pcm.Length];
            Encoding.ASCII.GetBytes("RIFF").CopyTo(wav, 0);
            BinaryPrimitives.WriteInt32LittleEndian(wav.AsSpan(4), 36 + pcm.Length);
            Encoding.ASCII.GetBytes("WAVEfmt ").CopyTo(wav, 8);
            BinaryPrimitives.WriteInt32LittleEndian(wav.AsSpan(16), 16);
            BinaryPrimitives.WriteInt16LittleEndian(wav.AsSpan(20), 1);
            BinaryPrimitives.WriteInt16LittleEndian(wav.AsSpan(22), (short)channels);
            BinaryPrimitives.WriteInt32LittleEndian(wav.AsSpan(24), rate);
            BinaryPrimitives.WriteInt32LittleEndian(wav.AsSpan(28), rate * channels * 2);
            BinaryPrimitives.WriteInt16LittleEndian(wav.AsSpan(32), (short)(channels * 2));
            BinaryPrimitives.WriteInt16LittleEndian(wav.AsSpan(34), 16);
            Encoding.ASCII.GetBytes("data").CopyTo(wav, 36);
            BinaryPrimitives.WriteInt32LittleEndian(wav.AsSpan(40), pcm.Length);
            pcm.CopyTo(wav.AsSpan(44));
            return wav;
        }

        private static byte[]? Decode(string file) => OperatingSystem.IsWindows() ? DecodeWindows(file) : DecodeWithFfmpeg(file);

        private static byte[]? DecodeWithFfmpeg(string file)
        {
            try
            {
                var info = new ProcessStartInfo("ffmpeg") { UseShellExecute = false, RedirectStandardOutput = true, RedirectStandardError = true };
                foreach (var arg in new[] { "-nostdin", "-loglevel", "error", "-i", file, "-f", "s16le", "-ac", "2", "-ar", "44100", "-" })
                    info.ArgumentList.Add(arg);
                using var process = Process.Start(info);
                if (process == null) return null;
                _ = process.StandardError.ReadToEndAsync();
                using var pcm = new MemoryStream();
                var copy = process.StandardOutput.BaseStream.CopyToAsync(pcm);
                if (!copy.Wait(DecodeLimit) || !process.WaitForExit(DecodeLimit))
                {
                    try { process.Kill(entireProcessTree: true); } catch (InvalidOperationException) { }
                    return null;
                }
                return process.ExitCode == 0 && pcm.Length > 0 ? Wav(pcm.ToArray(), Rate, Channels) : null;
            }
            catch (Exception e) when (e is System.ComponentModel.Win32Exception or InvalidOperationException or IOException or AggregateException)
            {
                return null;
            }
        }

        private const uint MfVersion = 0x00020070;
        private const uint FirstAudioStream = 0xFFFFFFFD;
        private const uint EndOfStream = 0x2;
        private const int CoInitMultithreaded = 0;
        private static readonly Guid MajorType = new("48eba18e-f8c9-4687-bf11-0a74c9f96a8f");
        private static readonly Guid SubType = new("f7e34c9a-42e8-4714-b74b-cb29d72c35e5");
        private static readonly Guid AudioChannels = new("37e48bf5-645e-4c5b-89de-ada9e29b696a");
        private static readonly Guid AudioRate = new("5faeeae7-0290-4c31-9e8a-c534f68d9dba");
        private static readonly Guid AudioBits = new("f2deb57f-40fa-4764-aa33-ed4f2d1ff669");
        private static readonly Guid Audio = new("73647561-0000-0010-8000-00aa00389b71");
        private static readonly Guid Pcm = new("00000001-0000-0010-8000-00aa00389b71");

        private const int ReleaseSlot = 2;
        private const int SetUInt32Slot = 21;
        private const int SetGuidSlot = 24;
        private const int SetCurrentMediaTypeSlot = 7;
        private const int ReadSampleSlot = 9;
        private const int ConvertToContiguousBufferSlot = 41;
        private const int LockSlot = 3;
        private const int UnlockSlot = 4;

        [LibraryImport("ole32.dll")]
        private static partial int CoInitializeEx(IntPtr reserved, int flags);

        [LibraryImport("ole32.dll")]
        private static partial void CoUninitialize();

        [LibraryImport("mfplat.dll")]
        private static partial int MFStartup(uint version, uint flags);

        [LibraryImport("mfplat.dll")]
        private static partial int MFShutdown();

        [LibraryImport("mfplat.dll")]
        private static partial int MFCreateMediaType(out IntPtr type);

        [LibraryImport("mfreadwrite.dll", StringMarshalling = StringMarshalling.Utf16)]
        private static partial int MFCreateSourceReaderFromURL(string url, IntPtr attributes, out IntPtr reader);

        private static unsafe void* Slot(IntPtr com, int index) => (*(void***)com)[index];

        private static unsafe void Release(IntPtr com)
        {
            if (com != IntPtr.Zero) ((delegate* unmanaged[Stdcall]<IntPtr, uint>)Slot(com, ReleaseSlot))(com);
        }

        private static unsafe bool SetGuid(IntPtr attributes, Guid key, Guid value) =>
            ((delegate* unmanaged[Stdcall]<IntPtr, Guid*, Guid*, int>)Slot(attributes, SetGuidSlot))(attributes, &key, &value) >= 0;

        private static unsafe bool SetUInt32(IntPtr attributes, Guid key, uint value) =>
            ((delegate* unmanaged[Stdcall]<IntPtr, Guid*, uint, int>)Slot(attributes, SetUInt32Slot))(attributes, &key, value) >= 0;

        private static byte[]? DecodeWindows(string file)
        {
            byte[]? result = null;
            var worker = new Thread(() => result = DecodeOnThread(file)) { IsBackground = true };
            worker.Start();
            return worker.Join(DecodeLimit) ? result : null;
        }

        private static unsafe byte[]? DecodeOnThread(string file)
        {
            var com = CoInitializeEx(IntPtr.Zero, CoInitMultithreaded) >= 0;
            var mf = false;
            IntPtr reader = IntPtr.Zero, type = IntPtr.Zero;
            try
            {
                mf = MFStartup(MfVersion, 0) >= 0;
                if (!mf || MFCreateSourceReaderFromURL(file, IntPtr.Zero, out reader) < 0 || MFCreateMediaType(out type) < 0) return null;
                if (!SetGuid(type, MajorType, Audio) || !SetGuid(type, SubType, Pcm) || !SetUInt32(type, AudioChannels, Channels) ||
                    !SetUInt32(type, AudioRate, Rate) || !SetUInt32(type, AudioBits, 16))
                    return null;
                var setType = (delegate* unmanaged[Stdcall]<IntPtr, uint, IntPtr, IntPtr, int>)Slot(reader, SetCurrentMediaTypeSlot);
                if (setType(reader, FirstAudioStream, IntPtr.Zero, type) < 0) return null;
                var readSample = (delegate* unmanaged[Stdcall]<IntPtr, uint, uint, uint*, uint*, long*, IntPtr*, int>)Slot(reader, ReadSampleSlot);
                using var pcm = new MemoryStream();
                for (;;)
                {
                    uint stream, flags;
                    long time;
                    IntPtr sample = IntPtr.Zero;
                    if (readSample(reader, FirstAudioStream, 0, &stream, &flags, &time, &sample) < 0) return null;
                    try
                    {
                        if (sample != IntPtr.Zero && !Append(sample, pcm)) return null;
                    }
                    finally
                    {
                        Release(sample);
                    }
                    if ((flags & EndOfStream) != 0) break;
                }
                return pcm.Length > 0 ? Wav(pcm.ToArray(), Rate, Channels) : null;
            }
            catch (Exception e) when (e is DllNotFoundException or EntryPointNotFoundException)
            {
                return null;
            }
            finally
            {
                Release(type);
                Release(reader);
                if (mf) MFShutdown();
                if (com) CoUninitialize();
            }
        }

        private static unsafe bool Append(IntPtr sample, MemoryStream pcm)
        {
            IntPtr buffer = IntPtr.Zero;
            var contiguous = (delegate* unmanaged[Stdcall]<IntPtr, IntPtr*, int>)Slot(sample, ConvertToContiguousBufferSlot);
            if (contiguous(sample, &buffer) < 0) return false;
            try
            {
                byte* data;
                uint max, length;
                var lockBuffer = (delegate* unmanaged[Stdcall]<IntPtr, byte**, uint*, uint*, int>)Slot(buffer, LockSlot);
                if (lockBuffer(buffer, &data, &max, &length) < 0) return false;
                pcm.Write(new ReadOnlySpan<byte>(data, (int)length));
                ((delegate* unmanaged[Stdcall]<IntPtr, int>)Slot(buffer, UnlockSlot))(buffer);
                return true;
            }
            finally
            {
                Release(buffer);
            }
        }
    }
}
