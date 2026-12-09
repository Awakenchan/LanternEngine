// SPDX-License-Identifier: GPL-3.0-or-later
using BloodborneLauncher.Core;

static class SafeModeChecks
{
    public static void Run(Action<bool, string> require)
    {
        var env = new Dictionary<string, string>(StringComparer.Ordinal);
        GameEnvironment.ApplySafeMode(env);
        foreach (var name in new[] { "LANTERN_RING_CONSTANTS", "LANTERN_JOB_LOCK", "LANTERN_JOB_NODE_CACHE", "LANTERN_MAIN_JOBS_BARRIER", "LANTERN_RT_CAMERA_MAP", "LANTERN_RT_KEEP_PREVIOUS", "LANTERN_RT_NEW_BUDGET", "LANTERN_RT_POOL", "LANTERN_RT_EVICT_HOLD", "LANTERN_RT_RIGID", "LANTERN_RT_CUTOUT", "LANTERN_RT_CUTOUT_LAMPS", "LANTERN_RT_BOUNCE_MOTION", "LANTERN_RT_SETUP_WORKER", "LANTERN_RT_PERSISTENT_SCENE", "LANTERN_RT_GAME_LIGHTS" })
            require(env.GetValueOrDefault(name) == "0", $"Safe mode turns {name} off");
        require(env.GetValueOrDefault("BB_PATH_TRACING") == "0", "Safe mode turns path tracing off");
        require(env.Count == GameEnvironment.SafeModeOff.Length + GameEnvironment.SafeModeEffectsOff.Length, "Safe mode sets only the speed and ray tracing switches and path tracing");

        var source = File.ReadAllText(FindEnvironment());
        var at = source.IndexOf("if (!s.Bool(\"safe_mode_next\"))\r\n                foreach (var (variable, value) in EngineSwitches.ToPass(s))", StringComparison.Ordinal);
        if (at < 0)
            at = source.IndexOf("if (!s.Bool(\"safe_mode_next\"))\n                foreach (var (variable, value) in EngineSwitches.ToPass(s))", StringComparison.Ordinal);
        var call = source.IndexOf("ApplySafeMode(env);", StringComparison.Ordinal);
        var extra = source.IndexOf("foreach (var (variable, value) in ExtraVariables(s))", StringComparison.Ordinal);
        require(at >= 0 && call > at && call < extra, "Safe mode turns the switches off before the extra variables, which still win");
        var s = new LauncherSettings();
        s.Set("safe_mode_next", true);
        var safe = GameEnvironment.Build(s);
        foreach (var (name, value) in EngineSwitches.IniDefaults())
            require(safe.GetValueOrDefault(name) == value, $"Safe mode starts {name} at its default over lantern.ini's value, without saving it");
        require(safe.GetValueOrDefault("BB_UPSCALER_NO_BLUR") == "0" && safe.GetValueOrDefault("BB_ANISO") == "16",
            "Safe mode's defaults are the engine's");
        ButtonChecks(require);
    }

    private static void ButtonChecks(Action<bool, string> require)
    {
        var s = new LauncherSettings();
        require(GameEnvironment.Build(s).GetValueOrDefault("LANTERN_RING_CONSTANTS") != "0", "A normal start is not in safe mode");
        var before = GameEnvironment.ArmSafeMode(s);
        require(!before && s.Bool("safe_mode_next"), "The safe mode button arms safe mode for its start");
        var env = GameEnvironment.Build(s);
        foreach (var name in GameEnvironment.SafeModeOff.Concat(GameEnvironment.SafeModeEffectsOff))
            require(env.GetValueOrDefault(name) == "0", $"The safe mode button's start turns {name} off, as the crash prompt's does");
        GameEnvironment.DisarmSafeMode(s, before);
        require(!s.Bool("safe_mode_next") && GameEnvironment.Build(s).GetValueOrDefault("LANTERN_RING_CONSTANTS") != "0",
            "A start that failed leaves the next Play in normal mode");

        s.Set("safe_mode_next", true);
        before = GameEnvironment.ArmSafeMode(s);
        GameEnvironment.DisarmSafeMode(s, before);
        require(before && s.Bool("safe_mode_next"), "A failed button start keeps safe mode the crash prompt had already chosen");
        StartPathChecks(require);
    }

    private static void StartPathChecks(Action<bool, string> require)
    {
        var s = new LauncherSettings();
        var disarmed = 0;
        var sawSafe = false;
        var error = GameEnvironment.StartInSafeMode(s, () =>
        {
            sawSafe = GameEnvironment.Build(s).GetValueOrDefault("LANTERN_RING_CONSTANTS") == "0";
            return "no eboot.bin";
        }, () => disarmed++);
        require(sawSafe, "The start the button makes builds the safe-mode environment");
        require(error == "no eboot.bin" && !s.Bool("safe_mode_next") && disarmed == 1, "A start that returns an error leaves the next Play in normal mode");

        var threw = false;
        try
        {
            GameEnvironment.StartInSafeMode(s, () => throw new IOException("settings.json locked"), () => disarmed++);
        }
        catch (IOException)
        {
            threw = true;
        }
        require(threw && !s.Bool("safe_mode_next") && disarmed == 2, "A start that throws before the game runs leaves the next Play in normal mode and the error still reaches the caller");

        s.Set("safe_mode_next", true);
        try
        {
            GameEnvironment.StartInSafeMode(s, () => throw new InvalidOperationException("build"), () => disarmed++);
        }
        catch (InvalidOperationException)
        {
        }
        require(s.Bool("safe_mode_next"), "A start that throws keeps safe mode the crash prompt had already chosen");

        s.Set("safe_mode_next", false);
        require(GameEnvironment.StartInSafeMode(s, () => null, () => disarmed++) == null && disarmed == 3 && s.Bool("safe_mode_next"),
            "A start that runs leaves the flag to the start's own one-run reset");
    }

    private static string FindEnvironment()
    {
        for (var dir = new DirectoryInfo(AppContext.BaseDirectory); dir != null; dir = dir.Parent)
        {
            var path = Path.Combine(dir.FullName, "launcher", "windows", "LanternLauncher", "Core", "GameEnvironment.cs");
            if (File.Exists(path)) return path;
        }
        throw new FileNotFoundException("GameEnvironment.cs");
    }
}
