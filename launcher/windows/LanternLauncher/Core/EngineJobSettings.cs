// SPDX-License-Identifier: GPL-3.0-or-later
using System.Globalization;

namespace BloodborneLauncher.Core
{
    public static class EngineJobSettings
    {
        public static readonly string[] DiscordKeys =
        {
            "discord_status", "discord_app", "discord_app_id", "discord_app_name", "discord_details", "discord_state",
            "discord_picture", "discord_image_url", "discord_image_text", "discord_badge_url", "discord_badge_text",
            "discord_button1_label", "discord_button1_url", "discord_button2_label", "discord_button2_url",
        };

        public static readonly string[] DiscordFlags = { "discord_timer", "discord_game_place", "discord_game_stats" };

        public static readonly string[] TrophyFlags = { "trophy_notifications", "trophy_sound" };

        public static string GroupSeparatorCodes(CultureInfo culture) =>
            string.Join(" ", culture.NumberFormat.NumberGroupSeparator.Select(c => ((int)c).ToString(CultureInfo.InvariantCulture)));

        private static string OneLine(string text) => text.Replace('\r', ' ').Replace('\n', ' ');

        public static void WriteSettings(IniFile ini, LauncherSettings s, Action? ready = null)
        {
            foreach (var key in DiscordKeys)
                ini.Set(key, OneLine(s.Str(key)));
            foreach (var key in DiscordFlags.Concat(TrophyFlags))
                ini.Set(key, s.Bool(key) ? "1" : "0");
            ini.Set("trophy_volume", s.Int("trophy_volume").ToString(CultureInfo.InvariantCulture));
            ini.Set("trophy_position", OneLine(s.Str("trophy_position")));
            ini.Set("trophy_sound_file", OneLine(s.Str("trophy_sound_file")));
            ini.Set("launcher_label", Updater.CurrentLabel);
            ini.Set("launcher_number_group", GroupSeparatorCodes(CultureInfo.CurrentCulture));
            ini.Set("launcher_language", L.Language);
            // In-game menu language "System": Windows' display language, worked out again at every write.
            if (s.Str("menu_language_mode") == "system")
                ini.Set("menu_language", Choices.SystemMenuLanguage());
            var game = GameEnvironment.GameDir(s);
            var sound = s.Str("trophy_sound_file");
            ini.Set("trophy_icons", OneLine(Prepared(ref _icons, game, () => TrophyIcons.RgbaFolder(game), ready)));
            ini.Set("trophy_sound_wav", OneLine(Prepared(ref _sound, sound, () => TrophySound.CachedWav(sound), ready)));
        }

        private sealed class Preparation
        {
            public string Source = "";
            public string? Result;
            public bool Done;
        }

        private static Preparation? _icons, _sound;
        private static readonly object Gate = new();

        private static string Prepared(ref Preparation? slot, string source, Func<string?> make, Action? ready)
        {
            lock (Gate)
            {
                if (slot != null && slot.Source == source) return slot.Done ? slot.Result ?? "" : "";
                var job = new Preparation { Source = source };
                slot = job;
                if (source.Length == 0)
                {
                    job.Done = true;
                    return "";
                }
                System.Threading.Tasks.Task.Run(() =>
                {
                    var result = make();
                    lock (Gate)
                    {
                        job.Result = result;
                        job.Done = true;
                    }
                    ready?.Invoke();
                });
                return "";
            }
        }
    }
}
