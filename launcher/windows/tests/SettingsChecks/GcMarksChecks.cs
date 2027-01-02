// SPDX-License-Identifier: GPL-3.0-or-later
using System.Globalization;
using BloodborneLauncher.Core;

static class GcMarksChecks
{
    private const long GiB = 1L << 30;
    private const string NotSent = "-";

    private static Dictionary<string, string> Env(bool budgetOn, long vram, bool integrated)
    {
        var env = new Dictionary<string, string>(StringComparer.Ordinal);
        if (!budgetOn) env["BB_GC_PRESSURE_PERCENT"] = "0";
        GameEnvironment.ApplyGcMarks(env, budgetOn, vram, integrated);
        return env;
    }

    public static void Run(Action<bool, string> require)
    {
        var six = Env(false, 6 * GiB, false);
        require(!six.ContainsKey("BB_GC_PRESSURE_PERCENT"), "VRAM budget off on a 6 GB discrete GPU must not send BB_GC_PRESSURE_PERCENT=0");
        require(six.GetValueOrDefault("BB_GC_PRESSURE_SECONDS") == "0", "VRAM budget off keeps BB_GC_PRESSURE_SECONDS=0");
        var eight = Env(false, 8 * GiB, false);
        require(!eight.ContainsKey("BB_GC_PRESSURE_PERCENT"), "VRAM budget off on an 8 GB discrete GPU must not send BB_GC_PRESSURE_PERCENT=0");
        var four = Env(false, 4 * GiB, false);
        require(!four.ContainsKey("BB_GC_PRESSURE_PERCENT"), "VRAM budget off on a 4 GB discrete GPU must not send BB_GC_PRESSURE_PERCENT=0");
        var sixteen = Env(false, 16 * GiB, false);
        require(sixteen.GetValueOrDefault("BB_GC_PRESSURE_PERCENT") == "0" && sixteen.GetValueOrDefault("BB_GC_PRESSURE_SECONDS") == "0",
            "VRAM budget off on a 16 GB GPU keeps the old marks");
        var unknown = Env(false, 0, false);
        require(unknown.GetValueOrDefault("BB_GC_PRESSURE_PERCENT") == "0", "An unknown VRAM size keeps the old launcher rule");
        var igpu = Env(false, 512L << 20, true);
        require(igpu.GetValueOrDefault("BB_GC_PRESSURE_PERCENT") == "0", "An integrated GPU keeps the old launcher rule");
        var on = Env(true, 6 * GiB, false);
        require(on.Count == 0, "VRAM budget on (the default) sends neither variable");
        var onBig = Env(true, 16 * GiB, false);
        require(onBig.Count == 0, "VRAM budget on (the default) sends neither variable on 16 GB");
        require(GameEnvironment.SmallDiscreteGpu(8 * GiB, false) && !GameEnvironment.SmallDiscreteGpu(8 * GiB + 1, false),
            "8 GB is the last small discrete size");

        SharedTable(require);
        EngineDecides(require);
        Migration(require);
        Preset(require);

        var source = File.ReadAllText(FindRepoFile("launcher", "LanternLauncher", "Core", "GameEnvironment.cs"));
        require(source.Split("\"BB_GC_PRESSURE_PERCENT\"] = \"0\"").Length == 2,
            "Only ApplyGcMarks sets BB_GC_PRESSURE_PERCENT=0, safe mode included");
        require(source.Split("ApplyGcMarks(env, ").Length == 2 && source.Contains("ApplyGcMarks(env, false, vram, integrated);"),
            "The launcher computes the marks only for safe mode, with the budget off as before");
    }

    private static void SharedTable(Action<bool, string> require)
    {
        var rows = 0;
        foreach (var line in File.ReadAllLines(FindRepoFile("engine", "tests", "vram_budget_cases.txt")))
        {
            if (line.Trim().Length == 0) continue;
            var f = line.Split(' ', StringSplitOptions.RemoveEmptyEntries);
            require(f.Length == 5 && f[0] is "0" or "1" && f[2] is "0" or "1", "A shared case line reads: " + line);
            var env = new Dictionary<string, string>(StringComparer.Ordinal);
            GameEnvironment.ApplyGcMarks(env, f[0] == "1", long.Parse(f[1], CultureInfo.InvariantCulture), f[2] == "1");
            require(env.GetValueOrDefault("BB_GC_PRESSURE_PERCENT", NotSent) == f[3], "The launcher's percent matches the engine's case table: " + line);
            require(env.GetValueOrDefault("BB_GC_PRESSURE_SECONDS", NotSent) == f[4], "The launcher's seconds match the engine's case table: " + line);
            require(env.Keys.All(k => k is "BB_GC_PRESSURE_PERCENT" or "BB_GC_PRESSURE_SECONDS"), "ApplyGcMarks sets nothing else: " + line);
            rows++;
        }
        require(rows >= 20, "The shared case table has its rows");
    }

    private static void EngineDecides(Action<bool, string> require)
    {
        var s = new LauncherSettings();
        var env = GameEnvironment.Build(s);
        require(!env.ContainsKey("BB_GC_PRESSURE_PERCENT") && !env.ContainsKey("BB_GC_PRESSURE_SECONDS"),
            "Outside safe mode the launcher leaves the marks to the engine (lantern.ini vram_budget)");
        s.Set("extra_env", "BB_GC_PRESSURE_PERCENT=60 BB_GC_PRESSURE_SECONDS=3");
        var extra = GameEnvironment.Build(s);
        require(extra.GetValueOrDefault("BB_GC_PRESSURE_PERCENT") == "60" && extra.GetValueOrDefault("BB_GC_PRESSURE_SECONDS") == "3",
            "Extra variables still override the engine's marks");
        s.Set("extra_env", "");
        s.Set("safe_mode_next", true);
        var safe = GameEnvironment.Build(s);
        require(safe.GetValueOrDefault("BB_GC_PRESSURE_SECONDS") == "0", "Safe mode still sends the budget-off marks");
    }

    private static void Migration(Action<bool, string> require)
    {
        var root = Path.Combine(Path.GetTempPath(), "lantern-vram-budget-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(root);
        try
        {
            var off = new LauncherSettings();
            off.Set(VramBudget.LauncherKey, false);
            var offPath = Path.Combine(root, "off.ini");
            var offIni = new IniFile(offPath);
            offIni.Load();
            var saves = 0;
            require(VramBudget.Move(off, offIni, () => { saves++; offIni.Save(); return true; }), "An off budget from settings.json is moved");
            require(saves == 1 && File.ReadAllText(offPath).Contains("\nvram_budget=0\n"), "lantern.ini holds vram_budget=0 on disk");
            require(!VramBudget.On(offIni), "The moved value reads as off");
            require(!VramBudget.Move(off, offIni, () => true), "A folder whose lantern.ini has the key is moved once");
            VramBudget.Set(offIni, true);
            require(!VramBudget.Move(off, offIni, () => true) && VramBudget.On(offIni), "After the move settings.json no longer decides");

            var other = new IniFile(Path.Combine(root, "other.ini"));
            other.Load();
            require(VramBudget.Move(off, other, () => false) && !VramBudget.On(other),
                "Another engine folder without the key takes the old launcher-wide choice too, even before its save succeeds");

            var zero = new LauncherSettings();
            zero.Set(VramBudget.LauncherKey, 0);
            var zeroIni = new IniFile(Path.Combine(root, "zero.ini"));
            zeroIni.Load();
            require(VramBudget.Move(zero, zeroIni, () => true) && !VramBudget.On(zeroIni), "A 0 in settings.json counts as off, as the launcher read it");

            var onPath = Path.Combine(root, "on.ini");
            const string onText = "# Lantern Engine settings (in-game menu: Insert / L3+R3)\nupscaler=fsr\n";
            File.WriteAllText(onPath, onText);
            var onIni = new IniFile(onPath);
            onIni.Load();
            var on = new LauncherSettings();
            on.Set(VramBudget.LauncherKey, true);
            var onSaves = 0;
            require(!VramBudget.Move(on, onIni, () => { onSaves++; return true; }), "An on budget moves nothing");
            require(!VramBudget.Move(new LauncherSettings(), onIni, () => { onSaves++; return true; }), "No launcher value moves nothing");
            require(onSaves == 0 && onIni.Get(VramBudget.IniKey).Length == 0 && File.ReadAllText(onPath) == onText,
                "The default needs no lantern.ini write: the file stays byte for byte as it was");
            require(VramBudget.On(onIni), "A lantern.ini without the key reads as on, the engine's default");

            var menuPath = Path.Combine(root, "menu.ini");
            File.WriteAllText(menuPath, "vram_budget=1\n");
            var menuIni = new IniFile(menuPath);
            menuIni.Load();
            require(!VramBudget.Move(off, menuIni, () => true) && VramBudget.On(menuIni), "A value the menu already saved in lantern.ini wins");
        }
        finally
        {
            try { Directory.Delete(root, recursive: true); } catch (IOException) { }
        }
    }

    private static void Preset(Action<bool, string> require)
    {
        var s = new LauncherSettings();
        var ini = new IniFile(Path.Combine(Path.GetTempPath(), "lantern-vram-preset-" + Guid.NewGuid().ToString("N") + ".ini"));
        ini.Load();
        EngineFeatures.Reset(s, ini);
        require(EnginePreset.Current(s, ini) == EnginePreset.New && VramBudget.On(ini), "The defaults are the New preset with the budget on");
        EnginePreset.Apply(s, ini, EnginePreset.Legacy);
        require(!VramBudget.On(ini) && EnginePreset.Current(s, ini) == EnginePreset.Legacy, "Legacy turns the VRAM budget off in lantern.ini");
        require(EngineFeatures.Changed(s, ini).Contains(VramBudget.IniKey), "An off budget counts as a changed engine feature");
        EngineFeatures.Reset(s, ini);
        require(VramBudget.On(ini) && EnginePreset.Current(s, ini) == EnginePreset.New && !EngineFeatures.Changed(s, ini).Any(),
            "A reset turns the budget back on");
        VramBudget.Set(ini, false);
        require(EnginePreset.Current(s, ini) == EnginePreset.Custom, "Only the budget off is a custom preset");
        require(TestedSettings.All.Any(t => t.Key == VramBudget.IniKey && !t.Launcher), "The tested settings read the budget from lantern.ini");
    }

    private static string FindRepoFile(params string[] parts)
    {
        for (var dir = new DirectoryInfo(AppContext.BaseDirectory); dir != null; dir = dir.Parent)
        {
            var candidate = Path.Combine(new[] { dir.FullName }.Concat(parts).ToArray());
            if (File.Exists(candidate)) return candidate;
        }
        throw new InvalidOperationException(Path.Combine(parts) + " not found above " + AppContext.BaseDirectory);
    }
}
