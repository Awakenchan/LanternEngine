namespace BloodborneLauncher.Core
{
    /// <summary>
    /// Discord status while the game runs ("Playing Lantern Engine"), through the Discord app's own
    /// local connection (the named pipe discord-ipc-N: an 8-byte header, opcode and length, then
    /// JSON). Nothing when Discord is not running; it is looked for again every 20 s.
    /// discord_status: "off" (default), "lantern", or "custom": the player's own lines, picture
    /// (an uploaded asset name or an https link), hover texts, small badge, timer and up to two
    /// buttons. {version} in a line is the launcher's version.
    /// </summary>
    public static class DiscordPresence
    {
        private const string LanternApp = "1561836572364505089";
        private const string LogoLink = "https://awakenchan.github.io/LanternEngine/lantern-logo.png";
        /// <summary>A second app named "Bloodborne"; empty until it is registered.</summary>
        private const string BloodborneApp = "";

        /// <summary>The name in bold is the Discord app's own: one app per name. A player's own
        /// app (any name they gave it on discord.com/developers) by its Application ID.</summary>
        public static Choice[] Names => string.IsNullOrEmpty(BloodborneApp)
            ? new[] { new Choice("Lantern Engine", "lantern"), new Choice("My own Discord app", "own") }
            : new[] { new Choice("Lantern Engine", "lantern"), new Choice("Bloodborne", "bloodborne"), new Choice("My own Discord app", "own") };

        /// <summary>What the status shows; the launcher's preview draws the same.</summary>
        public sealed record Look(string AppId, string Name, string Details, string State, string Image, string ImageText, string Badge,
            string BadgeText, bool Timer, IReadOnlyList<(string Label, string Url)> Buttons);

        /// <summary>Pictures uploaded to the Lantern Engine app (Rich Presence art assets).</summary>
        public static readonly Choice[] Pictures = { new("Lantern", "logo"), new("Your own link", "url") };

        public static string Version => Updater.CurrentLabel;

        /// <summary>The look for the settings; null when the status is off.</summary>
        public static Look? LookOf(LauncherSettings s, LiveGameInfo? example = null)
        {
            var mode = s.Str("discord_status");
            if (mode.Length == 0 || mode == "off") return null;
            var game = LiveGame.Current ?? example;
            bool place = s.Bool("discord_game_place"), stats = s.Bool("discord_game_stats");
            if (mode != "custom")
                return new Look(LanternApp, "Lantern Engine", (place ? Doing(game) : null) ?? "Hunting in Yharnam", (stats ? Progress(game) : null) ?? Version, "logo",
                    "Lantern Engine", "", "", true, Array.Empty<(string, string)>());
            string Fill(string text) => FillIn(text, game, place, stats);
            string Text(string key, string fallback) => Fill(s.Str(key).Trim() is { Length: > 0 } v ? v : fallback);
            var picture = s.Str("discord_picture") == "url" && IsLink(s.Str("discord_image_url")) ? s.Str("discord_image_url").Trim() : "logo";
            var badge = IsLink(s.Str("discord_badge_url")) ? s.Str("discord_badge_url").Trim() : "";
            var buttons = new List<(string, string)>();
            foreach (var n in new[] { 1, 2 })
            {
                var label = s.Str($"discord_button{n}_label").Trim();
                var url = s.Str($"discord_button{n}_url").Trim();
                if (label.Length > 0 && IsLink(url)) buttons.Add((Cut(label, 32), url));
            }
            var (app, name) = s.Str("discord_app") switch
            {
                "bloodborne" when BloodborneApp.Length > 0 => (BloodborneApp, "Bloodborne"),
                "own" when IsAppId(s.Str("discord_app_id")) => (s.Str("discord_app_id").Trim(),
                    s.Str("discord_app_name").Trim() is { Length: > 0 } own ? own : "Your app"),
                _ => (LanternApp, "Lantern Engine"),
            };
            // Another app has none of the Lantern Engine app's uploaded pictures: a link or nothing.
            if (picture == "logo" && app != LanternApp) picture = "";
            return new Look(app, name, Text("discord_details", (place ? Doing(game) : null) ?? "Hunting in Yharnam"), Text("discord_state", (stats ? Progress(game) : null) ?? ""), picture,
                Text("discord_image_text", "Lantern Engine"), badge, Fill(s.Str("discord_badge_text").Trim()),
                s.Bool("discord_timer"), buttons);
        }

        public static bool IsAppId(string text) => text.Trim().Length is >= 15 and <= 22 && text.Trim().All(char.IsDigit);

        public static bool IsLink(string text) =>
            Uri.TryCreate(text.Trim(), UriKind.Absolute, out var uri) && uri.Scheme == Uri.UriSchemeHttps;

        private static string? Doing(LiveGameInfo? game) =>
            game == null ? null
            : game.BossName.Length > 0 ? $"Fighting {game.BossName}"
            : game.Area.Length > 0 ? $"In {game.Area}"
            : null;

        private static string? Progress(LiveGameInfo? game) =>
            game == null ? null : $"Level {game.Level} \u2022 {game.Echoes:N0} Blood Echoes \u2022 Insight {game.Insight}";

        private static string FillIn(string text, LiveGameInfo? game, bool place, bool stats)
        {
            var where = place ? game : null;
            var mine = stats ? game : null;
            return text.Replace("{version}", Version, StringComparison.OrdinalIgnoreCase)
                .Replace("{area}", where?.Area ?? "", StringComparison.OrdinalIgnoreCase)
                .Replace("{boss}", where?.BossName ?? "", StringComparison.OrdinalIgnoreCase)
                .Replace("{level}", mine?.Level.ToString() ?? "", StringComparison.OrdinalIgnoreCase)
                .Replace("{echoes}", mine?.Echoes.ToString("N0") ?? "", StringComparison.OrdinalIgnoreCase)
                .Replace("{insight}", mine?.Insight.ToString() ?? "", StringComparison.OrdinalIgnoreCase);
        }

        private static string Cut(string text, int max) => text.Length > max ? text[..max] : text;
    }
}
