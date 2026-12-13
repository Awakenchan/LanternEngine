using System.IO;

namespace BloodborneLauncher.Core
{
    /// <summary>
    /// lantern.ini: the port's own settings (upscaler, preset, controls, ...), also edited by the
    /// in-game menu. The edited keys are rewritten in place, missing ones
    /// appended, comments and unknown keys kept, and a key set to null is removed (a control
    /// binding back to its default).
    /// </summary>
    public sealed class IniFile
    {
        public static readonly (string Key, string Value)[] Defaults =
        {
            ("upscaler", OperatingSystem.IsWindows() ? "fsr" : "fsr4"),
            ("preset", "4"),
            ("sharpen", "1"),
            ("sharpness", "0.50"),
            ("object_motion", "1"),
            ("anti_lag", "1"),
            ("show_fps", "1"),
            ("compile_note", "1"),
            ("output_res", "1920x1080"),
            ("model_lod", "0"),
            ("camera_tuning", "original"),
            ("live_resolution", "0"),
            ("dynamic_resolution", "0"),
            ("dynamic_resolution_floor", "0.75"),
            ("dynamic_resolution_max_fps", "72"),
            ("dynamic_resolution_up", "3"),
            ("dynamic_resolution_fx", "1"),
            ("present_mode", "Mailbox"),
            ("frame_gen", "off"),
            ("frame_gen_even_pacing", "0"),
            ("dlss_preset", "k"),
            ("fps_position", "0"),
            ("fps_scale", "1.00"),
            ("fps_text_color", "#FFFFFF"),
            ("fps_bg_color", "#0F0F0F"),
            ("fps_bg_opacity", "0.50"),
            ("fps_text_opacity", "1.00"),
            ("fps_border", "1"),
            (Choices.RtReflectionsKey, "1"),
        };

        private readonly Dictionary<string, string?> _values = new(StringComparer.Ordinal);
        private List<string> _lines = new();
        /// <summary>Keys the launcher changed since the file was read: only these are written over it.
        /// The game edits the same file (in-game menu) while the launcher holds an older copy.</summary>
        private readonly HashSet<string> _changed = new(StringComparer.Ordinal);
        private readonly string? _path;
        private string? _text;

        public IniFile(string? path = null) => _path = path;

        public string FilePath => _path ?? Paths.IniPath;

        public TextState LastRead { get; private set; } = TextState.Absent;

        public void Load() => Fill(SettingsText.Read(FilePath));

        private void Fill(TextRead read)
        {
            _changed.Clear();
            _values.Clear();
            foreach (var (key, value) in Defaults)
                _values[key] = value;
            foreach (var effect in Choices.Effects)
                _values[effect.Key] = effect.Default ? "1" : "0";

            LastRead = read.State;
            _text = read.State == TextState.Read ? read.Text : null;
            _lines = read.State == TextState.Read ? SplitLines(read.Text) : new List<string>();
            foreach (var line in _lines)
            {
                if (!line.Contains('=') || line.TrimStart().StartsWith('#'))
                    continue;
                var at = line.IndexOf('=');
                _values[line[..at].Trim()] = line[(at + 1)..].Trim();
            }
        }

        public bool ReloadIfChanged()
        {
            var read = SettingsText.Read(FilePath);
            if (read.State != TextState.Read || read.Text == _text) return false;
            var before = new Dictionary<string, string?>(_values, StringComparer.Ordinal);
            var mine = _changed.ToDictionary(k => k, k => _values.TryGetValue(k, out var v) ? v : null, StringComparer.Ordinal);
            Fill(read);
            foreach (var (key, value) in mine)
            {
                _values[key] = value;
                _changed.Add(key);
            }
            return _values.Count != before.Count ||
                   _values.Any(kv => !before.TryGetValue(kv.Key, out var old) || old != kv.Value);
        }

        private static List<string> SplitLines(string text)
        {
            var lines = text.Replace("\r\n", "\n").Split('\n').ToList();
            if (lines.Count > 0 && lines[^1].Length == 0)
                lines.RemoveAt(lines.Count - 1);
            return lines;
        }

        public SaveOutcome Save()
        {
            var mine = _changed.ToDictionary(k => k, k => _values.TryGetValue(k, out var v) ? v : null, StringComparer.Ordinal);
            List<string>? output = null;
            var written = false;
            SaveOutcome outcome;
            try
            {
                outcome = SettingsText.Update(FilePath, before =>
                {
                    Fill(before);
                    foreach (var (key, value) in mine)
                        _values[key] = value;
                    output = Compose();
                    return string.Join(NewLine, output) + NewLine;
                });
                written = true;
            }
            finally
            {
                if (written)
                {
                    _lines = output!;
                    _text = string.Join(NewLine, _lines) + NewLine;
                }
                else
                {
                    foreach (var (key, value) in mine)
                    {
                        _values[key] = value;
                        _changed.Add(key);
                    }
                }
            }
            return outcome;
        }

        private const string NewLine = "\n";

        private List<string> Compose()
        {
            var written = new HashSet<string>(StringComparer.Ordinal);
            var output = new List<string>();
            foreach (var line in _lines)
            {
                if (line.Contains('=') && !line.TrimStart().StartsWith('#'))
                {
                    var key = line[..line.IndexOf('=')].Trim();
                    if (_values.TryGetValue(key, out var value))
                    {
                        if (value != null && written.Add(key))
                            output.Add($"{key}={value}");
                        written.Add(key);
                        continue;
                    }
                }
                output.Add(line);
            }

            if (_lines.Count == 0)
                output.Add("# Lantern Engine settings (in-game menu: Insert / L3+R3)");
            foreach (var (key, value) in _values)
                if (!written.Contains(key) && value != null)
                    output.Add($"{key}={value}");
            return output;
        }

        /// <summary>The value, or null when the key is absent (e.g. a binding left at its default).</summary>
        public string? Raw(string key) => _values.TryGetValue(key, out var v) ? v : null;

        public string Get(string key, string fallback = "") => Raw(key) ?? fallback;

        public bool Flag(string key) => Get(key) == "1";

        public void Set(string key, string? value)
        {
            if (_values.TryGetValue(key, out var old) && old == value) return;
            _values[key] = value;
            _changed.Add(key);
        }

        /// <summary>Every key with a value (shared settings).</summary>
        public IEnumerable<KeyValuePair<string, string>> Values =>
            _values.Where(kv => kv.Value != null).Select(kv => new KeyValuePair<string, string>(kv.Key, kv.Value!));
    }
}
