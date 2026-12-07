// SPDX-License-Identifier: GPL-3.0-or-later
using System.Globalization;
using System.Reflection;
using System.Text;
using System.Text.Json.Nodes;
using System.Text.RegularExpressions;
using BloodborneLauncher.Core;

const int FixedPid = 4242;
const string FixedNonce = "00000000-0000-4000-8000-000000000000";
var started = new DateTime(2026, 11, 19, 12, 0, 0, DateTimeKind.Utc);
var LocalizationFolder = Enumerable.Range(0, 8).Select(up => Path.GetFullPath(Path.Combine(AppContext.BaseDirectory, string.Concat(Enumerable.Repeat("../", up)), "LanternLauncher", "Localization"))).FirstOrDefault(Directory.Exists) ?? throw new InvalidOperationException("launcher/LanternLauncher/Localization not found above " + AppContext.BaseDirectory);

if (args.Length < 1) return Usage();
var mode = args[0];
switch (mode)
{
    case "write" when args.Length == 3:
        Write(args[1], args[2]);
        Console.WriteLine("in-game checks: goldens written");
        return 0;
    case "check" when args.Length == 3:
        return Check(args[1], args[2]);
    case "real" when args.Length == 3:
        return Real(args[1], args[2]);
    case "sound" when args.Length == 2:
        var wav = TrophySound.CachedWav(Path.GetFullPath(args[1]));
        Console.WriteLine(wav == null ? "sound: not decoded" : $"sound: {new FileInfo(wav).Length} bytes of 16-bit stereo WAV");
        return wav == null ? 1 : 0;
    default:
        return Usage();
}

static int Usage()
{
    Console.Error.WriteLine("usage: InGameChecks write|check <golden dir> <synthetic logs dir> | real <logs dir> <work dir>");
    return 2;
}

void Write(string golden, string logs)
{
    Directory.CreateDirectory(golden);
    foreach (var (name, text) in Goldens(logs))
    {
        var path = Path.Combine(golden, name);
        Directory.CreateDirectory(Path.GetDirectoryName(path)!);
        File.WriteAllText(path, text, new UTF8Encoding(false));
    }
}

int Check(string golden, string logs)
{
    var failed = 0;
    foreach (var (name, text) in Goldens(logs))
    {
        var path = Path.Combine(golden, name);
        var saved = File.Exists(path) ? File.ReadAllText(path, Encoding.UTF8).Replace("\r\n", "\n") : null;
        if (saved == text) continue;
        Console.WriteLine($"FAILED: {name} differs from what the launcher makes today");
        failed++;
    }
    Console.WriteLine(failed == 0 ? "in-game checks: the launcher code from before the move still makes every golden" : $"in-game checks: {failed} golden(s) differ");
    return failed == 0 ? 0 : 1;
}

IEnumerable<(string Name, string Text)> Goldens(string logs)
{
    yield return ("discord.golden", DiscordGolden());
    yield return ("trophies.golden", TrophyGolden());
    foreach (var (name, text) in CrashGoldens(logs))
        yield return (name, text);
    yield return ("trophy-names.golden", TrophyNamesGolden());
    yield return ("icons.golden", IconGolden.Text());
    yield return ("text-keys.txt", string.Concat(Localization.Keys.Select(k => k.Replace("\\", "\\\\").Replace("\n", "\\n") + "\n")));
}

static string Hex(string text) => Convert.ToHexString(Encoding.UTF8.GetBytes(text)).ToLowerInvariant();

static MethodInfo Private(Type type, string name) =>
    type.GetMethod(name, BindingFlags.NonPublic | BindingFlags.Static) ?? throw new InvalidOperationException($"{type.Name}.{name} not found");

string Normalize(string payload)
{
    payload = payload.Replace($"\"pid\":{Environment.ProcessId},", $"\"pid\":{FixedPid},");
    return Regex.Replace(payload, "\"nonce\":\"[0-9a-f-]{36}\"", $"\"nonce\":\"{FixedNonce}\"");
}

string Frame(int opcode, JsonObject body)
{
    using var memory = new MemoryStream();
    Private(typeof(DiscordPresence), "Send").Invoke(null, new object[] { memory, opcode, body });
    return Convert.ToHexString(memory.ToArray()).ToLowerInvariant();
}

string DiscordGolden()
{
    var toActivity = Private(typeof(DiscordPresence), "ToActivity");
    var activityOf = Private(typeof(DiscordPresence), "Activity");
    var text = new StringBuilder();
    var startedUnix = new DateTimeOffset(started).ToUnixTimeSeconds();
    var saved = CultureInfo.CurrentCulture;
    foreach (var c in DiscordCases())
    {
        CultureInfo.CurrentCulture = CultureInfo.GetCultureInfo(c.Culture);
        Updater.CurrentLabel = c.Label;
        var s = new LauncherSettings();
        foreach (var (key, value) in c.Settings) s.Set(key, value);
        LiveGame.Clear();
        if (c.Game is { } g)
            LiveGame.Take($"Game status: map {g.Map:x8}, boss {g.Boss}, level {g.Level}, echoes {g.Echoes}, insight {g.Insight}");
        var ini = new IniFile();
        EngineJobSettings.WriteSettings(ini, s);
        text.Append($"case {c.Name}\n");
        foreach (var (key, value) in ini.Written) text.Append($"set {key} {Hex(value ?? "")}\n");
        text.Append(c.Game is { } h ? $"game {h.Map:x8} {h.Boss} {h.Level} {h.Echoes} {h.Insight}\n" : "game none\n");
        text.Append($"started {startedUnix}\n");
        var look = DiscordPresence.LookOf(s);
        if (look == null)
        {
            text.Append("look none\n");
            continue;
        }
        var activity = (JsonObject)toActivity.Invoke(null, new object?[] { look, started })!;
        text.Append($"activity {activity.ToJsonString()}\n");
        var payload = (JsonObject)activityOf.Invoke(null, new object?[] { activity })!;
        text.Append($"payload {Normalize(payload.ToJsonString())}\n");
        text.Append($"frame {Frame(0, new JsonObject { ["v"] = 1, ["client_id"] = look.AppId })}\n");
    }
    CultureInfo.CurrentCulture = saved;
    var clear = (JsonObject)activityOf.Invoke(null, new object?[] { null })!;
    text.Append($"clear {Normalize(clear.ToJsonString())}\n");
    LiveGame.Clear();
    return text.ToString();
}

static IEnumerable<DiscordCase> DiscordCases()
{
    var central = new GameState(0x18010000, -1, 52, 12480, 9);
    var gascoigne = new GameState(0x18010000, 271000, 30, 1234567, 3);
    const string en = "en-US";
    yield return new("off", en, "v0.9.43", new() { ["discord_status"] = "off" }, central);
    yield return new("off-empty", en, "v0.9.43", new() { ["discord_status"] = "" }, central);
    yield return new("lantern-no-game", en, "v0.9.43 beta 2", new() { ["discord_status"] = "lantern" }, null);
    yield return new("lantern-central", en, "v0.9.43", new() { ["discord_status"] = "lantern" }, central);
    yield return new("lantern-boss", en, "v0.9.43", new() { ["discord_status"] = "lantern" }, gascoigne);
    yield return new("lantern-unknown-boss", en, "v0.9.43", new() { ["discord_status"] = "lantern" }, new GameState(0x15000000, 123, 1, 0, 0));
    yield return new("lantern-workshop", en, "v0.9.43", new() { ["discord_status"] = "lantern" }, new GameState(0x15010000, -1, 999, 999999999, 99));
    yield return new("lantern-upper-ward", en, "v0.9.43", new() { ["discord_status"] = "lantern" }, new GameState(0x18020000, -1, 70, 0, 0));
    yield return new("lantern-no-area", en, "v0.9.43", new() { ["discord_status"] = "lantern" }, new GameState(0x28000000, -1, 5, 100, 1));
    yield return new("lantern-place-off", en, "v0.9.43", new() { ["discord_status"] = "lantern", ["discord_game_place"] = false }, gascoigne);
    yield return new("lantern-stats-off", en, "v0.9.43", new() { ["discord_status"] = "lantern", ["discord_game_stats"] = false }, gascoigne);
    yield return new("lantern-german", "de-DE", "v0.9.43", new() { ["discord_status"] = "lantern" }, gascoigne);
    yield return new("lantern-french", "fr-FR", "v0.9.43", new() { ["discord_status"] = "lantern" }, gascoigne);
    yield return new("lantern-swiss", "de-CH", "v0.9.43", new() { ["discord_status"] = "lantern" }, gascoigne);
    yield return new("custom-full", en, "v0.9.43", new()
    {
        ["discord_status"] = "custom", ["discord_details"] = "{BOSS} in {area} on {Version}", ["discord_state"] = "Lv {level}, {echoes} echoes, {insight} insight",
        ["discord_picture"] = "url", ["discord_image_url"] = " https://example.com/hunter.png ", ["discord_image_text"] = "The hunt \U0001F319",
        ["discord_badge_url"] = "https://example.com/badge.png", ["discord_badge_text"] = "{insight} insight",
        ["discord_button1_label"] = "Lantern Engine downloads and the help pages", ["discord_button1_url"] = "https://awakenchan.github.io/LanternEngine/",
        ["discord_button2_label"] = "Join", ["discord_button2_url"] = "https://discord.gg/example", ["discord_timer"] = false,
    }, gascoigne);
    yield return new("custom-own-app", en, "v0.9.43", new()
    {
        ["discord_status"] = "custom", ["discord_app"] = "own", ["discord_app_id"] = " 123456789012345678 ", ["discord_app_name"] = "My Hunt",
    }, central);
    yield return new("custom-own-app-unnamed", en, "v0.9.43", new()
    {
        ["discord_status"] = "custom", ["discord_app"] = "own", ["discord_app_id"] = "123456789012345", ["discord_picture"] = "url",
        ["discord_image_url"] = "https://example.com/a.png",
    }, central);
    yield return new("custom-own-app-bad-id", en, "v0.9.43", new()
    {
        ["discord_status"] = "custom", ["discord_app"] = "own", ["discord_app_id"] = "12345abc", ["discord_app_name"] = "Nope",
    }, central);
    yield return new("custom-bloodborne-app", en, "v0.9.43", new() { ["discord_status"] = "custom", ["discord_app"] = "bloodborne" }, central);
    yield return new("custom-bad-links", en, "v0.9.43", new()
    {
        ["discord_status"] = "custom", ["discord_picture"] = "url", ["discord_image_url"] = "http://example.com/a.png",
        ["discord_badge_url"] = "https://", ["discord_badge_text"] = "unused",
        ["discord_button1_label"] = "", ["discord_button1_url"] = "https://example.com",
        ["discord_button2_label"] = "Bad", ["discord_button2_url"] = "notalink",
    }, central);
    yield return new("custom-uppercase-https", en, "v0.9.43", new()
    {
        ["discord_status"] = "custom", ["discord_picture"] = "url", ["discord_image_url"] = "HTTPS://Example.com:8443/x.png?a=1&b=<2>",
        ["discord_button1_label"] = "Port", ["discord_button1_url"] = "https://user@example.com:443/path#top",
    }, central);
    yield return new("custom-escapes", en, "v0.9.43", new()
    {
        ["discord_status"] = "custom", ["discord_details"] = "Quote \" back \\ tab \t amp & lt < gt > apos ' plus + tick ` caf\u00e9 \u6f22\u5b57",
        ["discord_state"] = "x", ["discord_image_text"] = "A",
    }, central);
    yield return new("custom-long", en, "v0.9.43", new()
    {
        ["discord_status"] = "custom", ["discord_details"] = new string('a', 127) + "\U0001F319" + "tail",
        ["discord_state"] = new string('b', 130), ["discord_image_text"] = new string('c', 128),
    }, central);
    yield return new("custom-no-game", en, "v0.9.43", new()
    {
        ["discord_status"] = "custom", ["discord_details"] = "{area}{boss}", ["discord_state"] = "[{level}][{echoes}][{insight}]",
    }, null);
    yield return new("custom-place-off", en, "v0.9.43", new()
    {
        ["discord_status"] = "custom", ["discord_game_place"] = false, ["discord_details"] = "at {area} vs {boss}",
    }, gascoigne);
    yield return new("custom-blank-lines", en, "v0.9.43", new()
    {
        ["discord_status"] = "custom", ["discord_details"] = "   ", ["discord_state"] = "  ", ["discord_image_text"] = " ",
    }, gascoigne);
    yield return new("custom-version-text", en, "v1.0.0 beta 7", new()
    {
        ["discord_status"] = "custom", ["discord_details"] = "{version}{VERSION}", ["discord_state"] = "{versio}",
    }, null);
}

string TrophyGolden()
{
    var dir = Path.Combine(Path.GetTempPath(), "lantern-ingame-trophies-" + Guid.NewGuid().ToString("N"));
    Directory.CreateDirectory(dir);
    try
    {
        var initial = "5 42\n14 90 unlocked own\n14 80\n21 100 own-save own\nbad line\n+7 55 unlocked host\n";
        File.WriteAllText(Path.Combine(dir, TrophyTracker.LogName), initial);
        var tracker = new TrophyTracker();
        tracker.SetUserDir(dir);
        var text = new StringBuilder();
        text.Append($"initial {Hex(initial)}\n");
        var events = new List<(string Kind, int Id, string Role)>
        {
            ("unlock", 16, "guest"), ("save", 18, "own"), ("unlock", 16, "host"), ("unlock", 14, "own"), ("save", 15, "host"),
            ("unlock", 35, "own"),
        };
        foreach (var id in new[] { 1, 2, 3, 4, 6, 8, 9, 10, 11, 12, 13, 17, 19, 20, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32 })
            events.Add(("unlock", id, "own"));
        events.Add(("save", 33, "guest"));
        events.Add(("unlock", 36, "own"));
        events.Add(("save", 37, "own"));
        foreach (var (kind, id, role) in events)
        {
            var announced = kind == "unlock"
                ? tracker.Observe($"Runtime: trophy {id} unlocked as {role}")
                : tracker.ObserveSave($"Runtime: trophy {id} earned in this save as {role}");
            text.Append($"event {kind} {id} {role}\n");
            var shown = kind == "unlock" ? announced : announced.Where(a => a == TrophyTracker.PlatinumId).ToList();
            text.Append($"announce{string.Concat(shown.Select(a => $" {a}"))}\n");
        }
        var lines = File.ReadAllText(tracker.LogPath).Split('\n');
        var kept = initial.Split('\n').Length - 1;
        var normalized = lines.Select((line, i) =>
        {
            if (i < kept || line.Length == 0) return line;
            var parts = line.Split(' ');
            parts[1] = "T";
            return string.Join(' ', parts);
        });
        text.Append($"file {Hex(string.Join('\n', normalized))}\n");
        return text.ToString();
    }
    finally
    {
        Directory.Delete(dir, true);
    }
}

(LauncherSettings, IniFile) CrashSettings()
{
    var s = new LauncherSettings();
    s.Set("fps_mode", "custom");
    s.Set("fps_custom", 75);
    s.Set("mods_enabled", false);
    foreach (var (key, i) in EngineCrashSummary.Experimental.Select((k, i) => (k, i)))
        s.Set(key, i % 3 != 0);
    var ini = new IniFile();
    ini.Values["upscaler"] = "dlss";
    ini.Values["preset"] = "quality";
    ini.Values["output_res"] = "2560x1440";
    ini.Values["live_resolution"] = "1";
    return (s, ini);
}

IEnumerable<(string Name, string Text)> CrashGoldens(string logs)
{
    var home = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
    var windows = Environment.OSVersion.Version.ToString();
    var dir = Path.Combine(Path.GetTempPath(), "lantern-ingame-crash-" + Guid.NewGuid().ToString("N"));
    Directory.CreateDirectory(dir);
    var results = new List<(string, string)>();
    var saved = CultureInfo.CurrentCulture;
    CultureInfo.CurrentCulture = CultureInfo.GetCultureInfo("en-US");
    try
    {
        var (s, ini) = CrashSettings();
        Updater.CurrentLabel = "v0.9.43 beta 2";
        var files = Directory.GetFiles(logs, "*.log").OrderBy(f => f, StringComparer.Ordinal).ToList();
        foreach (var language in Localization.Codes)
        {
            Localization.Use(language, LocalizationFolder);
            var text = new StringBuilder();
            foreach (var file in files)
            {
                var stem = Path.GetFileNameWithoutExtension(file);
                var dot = stem.LastIndexOf('.');
                var name = stem[..dot];
                var code = int.Parse(stem[(dot + 1)..], CultureInfo.InvariantCulture);
                var log = Path.Combine(dir, name + ".log");
                File.WriteAllText(log, File.ReadAllText(file).Replace("\r\n", "\n").Replace("{HOME}", home).Replace("{HOME_UPPER}", home.ToUpperInvariant()));
                GameRunner.SessionLog = log;
                string Clean(string value) => value.Replace("\r\n", "\n").Replace(windows, "{WINDOWS}").Replace(home, "{HOME}");
                text.Append($"log {name} {code}\n");
                text.Append($"summary {Hex(Clean(CrashReport.Build(s, ini, code)))}\n");
                text.Append($"cause {Hex(Clean(CrashReport.Explain(code)))}\n");
            }
            results.Add(($"crash-{language}.golden", text.ToString()));
        }
        Localization.T("(the session log could not be read: ");
    }
    finally
    {
        Localization.Use("en", LocalizationFolder);
        CultureInfo.CurrentCulture = saved;
        Directory.Delete(dir, true);
    }
    return results;
}

string TrophyNamesGolden()
{
    var text = new StringBuilder();
    var english = TrophyTracker.All.Select(t => t.Name).ToList();
    foreach (var language in Localization.Codes)
    {
        Localization.Use(language, LocalizationFolder);
        text.Append($"lang {language}\n");
        foreach (var trophy in TrophyTracker.All)
            text.Append($"name {trophy.Id} {Hex(trophy.Id == TrophyTracker.PlatinumId ? trophy.Name : L.T(english[trophy.Id]))}\n");
        text.Append($"earned {Hex(L.T("You have earned a trophy!"))}\n");
    }
    Localization.Use("en", LocalizationFolder);
    return text.ToString();
}

int Real(string logs, string work)
{
    var (s, ini) = CrashSettings();
    var made = 0;
    Directory.CreateDirectory(work);
    foreach (var language in Localization.Codes)
    foreach (var file in Directory.GetFiles(logs, "*", SearchOption.AllDirectories).OrderBy(f => f, StringComparer.Ordinal))
    {
        Localization.Use(language, LocalizationFolder);
        var name = Path.GetFileName(file);
        if (name == "thread.txt" || !(name.EndsWith(".log") || name.EndsWith(".txt") || name.Contains(".txt."))) continue;
        var folder = Path.Combine(work, $"{made:000}");
        Directory.CreateDirectory(folder);
        var log = Path.Combine(folder, "last_session.log");
        File.Copy(file, log, true);
        GameRunner.SessionLog = log;
        var code = File.ReadAllText(file).Contains("bb-probe exited with code") ? 1 : -1073741819;
        var context = EngineCrashSummary.ContextOf(s, ini, code);
        File.WriteAllText(Path.Combine(folder, "crash_context.txt"), EngineCrashSummary.ContextText(context, Hardware.Detect()), new UTF8Encoding(false));
        File.WriteAllText(Path.Combine(folder, "launcher_summary.txt"), CrashReport.Build(s, ini, code), new UTF8Encoding(false));
        File.WriteAllText(Path.Combine(folder, "launcher_cause.txt"), CrashReport.Explain(code), new UTF8Encoding(false));
        File.WriteAllText(Path.Combine(folder, "source.txt"), language + " " + Path.GetRelativePath(logs, file), new UTF8Encoding(false));
        made++;
    }
    Console.WriteLine($"in-game checks: {made} real logs prepared in {work}");
    return made > 0 ? 0 : 1;
}

record GameState(uint Map, int Boss, int Level, long Echoes, int Insight);
record DiscordCase(string Name, string Culture, string Label, Dictionary<string, JsonNode?> Settings, GameState? Game);
