// SPDX-License-Identifier: GPL-3.0-or-later
using BloodborneLauncher.Core;

static class LiveSettingsChecks
{
    private static EngineSwitch Row(string env) => EngineSwitches.All.Single(x => x.Env == env);

    public static void Run(Action<bool, string> require)
    {
        var root = Path.Combine(Path.GetTempPath(), "lantern-live-settings-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(root);
        var before = EngineSwitches.Ini;
        try
        {
            var path = Path.Combine(root, "lantern.ini");
            File.WriteAllText(path, "# Lantern Engine settings (in-game menu: Insert / L3+R3)\nupscaler=fsr\naniso=4\nvolumetric_steady=0\n" +
                                    "point_fog_steady=1\nupscaler_no_blur=1\nbackground_fps=15\nlow_latency=1\npresent_mode=Fifo\n");
            var ini = new IniFile(path);
            ini.Load();
            EngineSwitches.Ini = ini;
            var s = new LauncherSettings();

            require(EngineSwitches.Get(s, Row("BB_ANISO")) == "4", "The engine's saved texture filtering shows in the launcher");
            require(EngineSwitches.Get(s, Row("BB_VOLUMETRIC_STEADY")) == Row("BB_VOLUMETRIC_STEADY").Off, "Steady sunlight 0 shows off");
            require(EngineSwitches.Get(s, Row("BB_POINT_FOG_STEADY")) == Row("BB_POINT_FOG_STEADY").On, "Steady lamp fog 1 shows on");
            require(EngineSwitches.Get(s, Row("BB_UPSCALER_NO_BLUR")) == Row("BB_UPSCALER_NO_BLUR").On, "No-blur 1 shows on");
            require(EngineSwitches.Get(s, Row("BB_BACKGROUND_FPS")) == "15", "Background FPS 15 shows");
            require(EngineSwitches.Get(s, Row("BB_LOW_LATENCY")) == Row("BB_LOW_LATENCY").On, "Low latency 1 shows on");
            require(ini.Get("present_mode") == "Fifo", "The engine's presentation mode shows");

            var changed = EngineSwitches.Changed(s).Select(c => c.Name).ToHashSet();
            require(changed.SetEquals(new[] { "BB_ANISO", "BB_VOLUMETRIC_STEADY", "BB_UPSCALER_NO_BLUR", "BB_BACKGROUND_FPS", "BB_LOW_LATENCY" }),
                "The Engine page counts lantern.ini's changed rows: " + string.Join(",", changed));
            require(!EngineSwitches.ToPass(s).Any(), "lantern.ini's rows are not passed as variables");
            var env = GameEnvironment.Build(s);
            foreach (var name in new[] { "BB_ANISO", "BB_VOLUMETRIC_STEADY", "BB_POINT_FOG_STEADY", "BB_UPSCALER_NO_BLUR",
                                         "BB_BACKGROUND_FPS", "BB_LOW_LATENCY", "BB_PRESENT_MODE" })
                require(!env.ContainsKey(name), name + " is not passed: a variable would win over the menu's saved value at the next start");

            EngineSwitches.Set(s, Row("BB_ANISO"), "8");
            EngineSwitches.Set(s, Row("BB_UPSCALER_NO_BLUR"), Row("BB_UPSCALER_NO_BLUR").Off);
            EngineSwitches.Set(s, Row("BB_BACKGROUND_FPS"), "999");
            require(ini.Raw("aniso") == "8" && ini.Raw("upscaler_no_blur") == "0", "The launcher writes lantern.ini, toggles as 0 and 1");
            require(ini.Raw("background_fps") == Row("BB_BACKGROUND_FPS").Default, "A value outside the row's choices writes the default");
            require(s.Str("env:BB_ANISO").Length == 0, "Nothing goes to settings.json for a lantern.ini row");

            File.WriteAllText(path, File.ReadAllText(path).Replace("low_latency=1", "low_latency=0").Replace("aniso=4", "aniso=2"));
            ini.ReloadIfChanged();
            require(ini.Raw("low_latency") == "0", "A change the game saved meanwhile is read");
            require(ini.Raw("aniso") == "8", "The launcher's own unsaved change is kept over the game's");
            ini.Save();
            var text = File.ReadAllText(path);
            require(text.Contains("\naniso=8\n") && text.Contains("\nlow_latency=0\n") && text.Contains("\nupscaler=fsr\n"),
                "Saving keeps the game's change and the other keys");

            var old = new LauncherSettings();
            old.Set("env:BB_ANISO", "2");
            old.Set("env:BB_LOW_LATENCY", "1");
            old.Set("env:BB_FILE_PREFETCH", "1");
            old.Set("present_mode", "FifoRelaxed");
            var moved = new IniFile(Path.Combine(root, "moved.ini"));
            moved.Load();
            require(!EngineSwitches.MoveLiveSettings(old, moved, () => false), "A failed lantern.ini save moves nothing");
            require(old.Str("env:BB_ANISO") == "2" && old.Str("present_mode") == "FifoRelaxed",
                "settings.json keeps its values while lantern.ini could not be written");
            old.Set("dlss_preset", "l");
            var saves = 0;
            require(EngineSwitches.MoveLiveSettings(old, moved, () => { saves++; moved.Save(); return true; }),
                "An older launcher's values are moved");
            require(saves == 1, "lantern.ini is written before settings.json lets go of them");
            require(moved.Raw("dlss_preset") == "l" && old.Str("dlss_preset") == "k", "The DLSS model moves the same way");
            require(File.ReadAllText(Path.Combine(root, "moved.ini")).Contains("\naniso=2\n"), "The moved values are on disk");
            require(moved.Raw("aniso") == "2" && moved.Raw("low_latency") == "1" && moved.Raw("present_mode") == "FifoRelaxed",
                "They land in lantern.ini");
            require(old.Str("env:BB_ANISO").Length == 0 && old.Str("env:BB_LOW_LATENCY").Length == 0 && old.Str("present_mode").Length == 0,
                "They leave settings.json");
            require(old.Str("env:BB_FILE_PREFETCH") == "1", "Switches the game menu does not change stay in settings.json");
            require(!EngineSwitches.MoveLiveSettings(old, moved, () => true), "The move happens once");

            ini.Set("aniso", "12");
            ini.Set("background_fps", "45");
            ini.Set("upscaler_no_blur", "2");
            require(EngineSwitches.Get(s, Row("BB_ANISO")) == "16", "An off-list 12x shows as the nearest listed choice");
            var fps = EngineSwitches.Get(s, Row("BB_BACKGROUND_FPS"));
            require(fps is "30" or "60", "An off-list 45 FPS shows as a nearest listed choice, not No limit: " + fps);
            require(ini.Raw("aniso") == "12" && ini.Raw("background_fps") == "45", "Showing a value does not rewrite it");
            EngineSwitches.Set(s, Row("BB_UPSCALER_NO_BLUR"), Row("BB_UPSCALER_NO_BLUR").On);
            require(ini.Raw("upscaler_no_blur") == "2", "Turning the no-blur toggle on keeps the variable's 2");
            EngineSwitches.Set(s, Row("BB_UPSCALER_NO_BLUR"), Row("BB_UPSCALER_NO_BLUR").Off);
            require(ini.Raw("upscaler_no_blur") == "0", "Turning it off writes 0");
        }
        finally
        {
            EngineSwitches.Ini = before;
            Directory.Delete(root, true);
        }
    }
}
