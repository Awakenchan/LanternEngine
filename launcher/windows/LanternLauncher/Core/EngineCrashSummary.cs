// SPDX-License-Identifier: GPL-3.0-or-later
using System.Diagnostics;
using System.IO;
using System.Text;

namespace BloodborneLauncher.Core
{
    public static class EngineCrashSummary
    {
        public static readonly string[] Experimental =
            { "exp_vram_cleanup", "exp_frame_pacing", VramBudget.LauncherKey, "exp_thread_priority", "exp_sleep_spin", "exp_async_pipelines", "exp_occlusion", "exp_fast_draws", "exp_compile_skip", "exp_fast_loading", "exp_hot_pages", "exp_sfx_workaround", "exp_camera_easing", "exp_sharp_ui" };

        private static readonly TimeSpan Limit = TimeSpan.FromSeconds(20);

        public sealed record Context(int Code, string Probe, string Log, string Folder, IReadOnlyList<(string Key, string Value)> Fields);

        private sealed record Made(int Code, string Log, DateTime LogWritten, string Summary, string Cause);

        private static Made? _made;

        public static Context ContextOf(LauncherSettings s, IniFile ini, int code)
        {
            var fps = GameEnvironment.Fps(s) == Choices.Custom ? "custom " + GameEnvironment.CustomFps(s) : s.Str("fps_mode");
            var fields = new List<(string, string)>
            {
                ("label", Updater.CurrentLabel), ("engine", Updater.LocalEngine() ?? ""), ("language", L.Language),
                ("upscaler", ini.Get("upscaler")), ("preset", ini.Get("preset")), ("output", ini.Get("output_res")),
                ("fps", fps), ("live_resolution", ini.Get("live_resolution")), ("mods", s.Bool("mods_enabled") ? "1" : "0"),
                ("home", Environment.GetFolderPath(Environment.SpecialFolder.UserProfile)),
            };
            foreach (var key in Experimental)
                fields.Add(("experimental", $"{key} {((key == VramBudget.LauncherKey ? VramBudget.On(ini) : s.Bool(key)) ? "1" : "0")}"));
            var log = GameRunner.SessionLog;
            return new Context(code, Path.Combine(Paths.BinariesDir, Paths.Program("bb-probe")), log, Path.GetDirectoryName(log)!, fields);
        }

        private static string OneLine(string text) => text.Replace('\r', ' ').Replace('\n', ' ');

        public static string ContextText(Context c, Hardware hw)
        {
            var text = new StringBuilder();
            text.Append($"log={c.Log}\ncode={c.Code.ToString(System.Globalization.CultureInfo.InvariantCulture)}\nout={c.Folder}\n");
            text.Append($"pc={OneLine(hw.Summary)}\nram_gb={hw.RamBytes >> 30}\nwindows={Environment.OSVersion.Version}\n");
            foreach (var (key, value) in c.Fields)
                text.Append($"{key}={OneLine(value)}\n");
            return text.ToString();
        }

        public static void Make(Context c)
        {
            _made = null;
            try
            {
                var contextFile = Path.Combine(c.Folder, "crash_context.txt");
                File.WriteAllText(contextFile, ContextText(c, Hardware.Detect()), new UTF8Encoding(false));
                var summaryFile = Path.Combine(c.Folder, "crash_summary.txt");
                var causeFile = Path.Combine(c.Folder, "crash_cause.txt");
                File.Delete(summaryFile);
                File.Delete(causeFile);
                var info = new ProcessStartInfo(c.Probe)
                {
                    UseShellExecute = false,
                    CreateNoWindow = true,
                    RedirectStandardOutput = true,
                    RedirectStandardError = true,
                    WorkingDirectory = Paths.EngineDir,
                };
                info.ArgumentList.Add("--crash-summary");
                info.ArgumentList.Add(contextFile);
                using var process = Process.Start(info);
                if (process == null) return;
                _ = process.StandardOutput.ReadToEndAsync();
                _ = process.StandardError.ReadToEndAsync();
                if (!process.WaitForExit(Limit))
                {
                    try { process.Kill(entireProcessTree: true); } catch (InvalidOperationException) { }
                    return;
                }
                if (process.ExitCode != 0 || !File.Exists(summaryFile) || !File.Exists(causeFile)) return;
                _made = new Made(c.Code, c.Log, File.GetLastWriteTimeUtc(c.Log), File.ReadAllText(summaryFile, Encoding.UTF8),
                    File.ReadAllText(causeFile, Encoding.UTF8));
            }
            catch (Exception e) when (e is IOException or UnauthorizedAccessException or System.ComponentModel.Win32Exception or InvalidOperationException)
            {
                System.Diagnostics.Trace.TraceWarning($"crash summary: the engine did not make it ({e.Message})");
            }
        }

        private static Made? Current(int code)
        {
            var made = _made;
            if (made == null || made.Code != code || made.Log != GameRunner.SessionLog) return null;
            try
            {
                return File.GetLastWriteTimeUtc(made.Log) == made.LogWritten ? made : null;
            }
            catch (IOException)
            {
                return null;
            }
        }

        public static string? Cause(int code) => Current(code)?.Cause;

        public static string Fallback(int code) => L.F($"The game closed unexpectedly (exit code {code}).");

        public static string? Summary(int code) => Current(code)?.Summary;
    }
}
