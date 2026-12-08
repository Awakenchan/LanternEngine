// SPDX-License-Identifier: GPL-3.0-or-later
global using L = BloodborneLauncher.Core.Localization;
using System.Globalization;
using System.Text.Json.Nodes;

namespace BloodborneLauncher.Core
{
    public static class Localization
    {
        public static readonly string[] Codes = { "en", "de", "es", "fr", "it", "pl", "pt-BR", "tr", "ru", "uk", "ja", "ko", "zh-CN", "zh-TW" };
        public static readonly SortedSet<string> Keys = new(StringComparer.Ordinal);
        private static Dictionary<string, string> _strings = new();
        public static string Language { get; private set; } = "en";

        public static void Use(string language, string folder)
        {
            _strings = new Dictionary<string, string>();
            Language = language;
            if (language == "en") return;
            using var doc = System.Text.Json.JsonDocument.Parse(File.ReadAllText(Path.Combine(folder, language + ".json")));
            foreach (var entry in doc.RootElement.EnumerateObject())
                if (entry.Value.ValueKind == System.Text.Json.JsonValueKind.String)
                    _strings[entry.Name] = entry.Value.GetString()!;
        }

        public static string T(string text)
        {
            Keys.Add(text);
            return _strings.TryGetValue(text, out var translated) ? translated : text;
        }

        public static string F(FormattableString text) => string.Format(CultureInfo.CurrentCulture, T(text.Format), text.GetArguments());
    }

    public sealed record Choice(string Label, string Value, string? Note = null);

    public static class Choices
    {
        public const string Custom = "custom";
    }

    public sealed class LauncherSettings
    {
        private readonly Dictionary<string, JsonNode?> _data = new(StringComparer.Ordinal)
        {
            ["discord_status"] = "off", ["discord_timer"] = true, ["discord_game_place"] = true, ["discord_game_stats"] = true,
            ["trophy_notifications"] = true, ["trophy_sound"] = true, ["trophy_volume"] = 70, ["trophy_position"] = "top-right",
            ["fps_mode"] = "60", ["fps_custom"] = 75, ["mods_enabled"] = true,
        };

        public void Set(string key, JsonNode? value) => _data[key] = value;

        public string Str(string key) =>
            _data.TryGetValue(key, out var node) && node is JsonValue v ? (v.TryGetValue<string>(out var s) ? s : v.ToJsonString().Trim('"')) : "";

        public bool Bool(string key)
        {
            if (!_data.TryGetValue(key, out var node) || node is not JsonValue v) return false;
            if (v.TryGetValue<bool>(out var b)) return b;
            if (v.TryGetValue<int>(out var i)) return i != 0;
            return v.TryGetValue<string>(out var s) && s is "1" or "true" or "True";
        }

        public int Int(string key) =>
            _data.TryGetValue(key, out var node) && node is JsonValue v && v.TryGetValue<int>(out var i) ? i : 0;
    }

    public sealed class IniFile
    {
        public readonly List<(string Key, string? Value)> Written = new();
        public readonly Dictionary<string, string> Values = new(StringComparer.Ordinal);

        public string Get(string key, string fallback = "") => Values.TryGetValue(key, out var v) ? v : fallback;

        public void Set(string key, string? value)
        {
            Written.Add((key, value));
            if (value != null) Values[key] = value;
        }
    }

    public static class Updater
    {
        public static string CurrentLabel { get; set; } = "v0.9.43 beta 2";
        public static string? Engine { get; set; } = "lantern-test";
        public static string? LocalEngine() => Engine;
    }

    public static class Chime
    {
        internal static byte[]? Scaled(string file, double volume) => null;
    }

    public static class GameEnvironment
    {
        public static string GameDir(LauncherSettings s) => s.Str("game_dir");
        public static string Fps(LauncherSettings s) => s.Str("fps_mode");
        public static int CustomFps(LauncherSettings s) => s.Int("fps_custom");
    }

    public static class GameRunner
    {
        public static string SessionLog { get; set; } = "";
    }

    public sealed record Hardware(string Summary, long RamBytes)
    {
        public static Hardware Current { get; set; } = new("Test GPU (8 GB) · Test CPU (16 threads) · 1920 × 1080 at 60 Hz", 16L << 30);
        public static Hardware Detect() => Current;
    }

    public static class Paths
    {
        public static string EngineDir => "";
        public static string ConfigDir { get; set; } = Path.Combine(Path.GetTempPath(), "lantern-ingame-config");
        public static string BinariesDir => "";
        public static string Program(string name) => name;
    }

    public static class Patches
    {
        public static string ProfilePath => "";
    }
}
