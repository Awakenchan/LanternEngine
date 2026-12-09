// SPDX-License-Identifier: GPL-3.0-or-later
using BloodborneLauncher.Core;

static class FrameRateChecks
{
    public static void Run(Action<bool, string> require)
    {
        foreach (var preset in new[] { "60", "90", "120", "144", "uncap", "30" })
            require(Choices.FpsModes.Any(c => c.Value == preset), $"The {preset} preset stays in the frame rate list");
        require(Choices.FpsModes.Count(c => c.Value == Choices.Custom) == 1, "The frame rate list has one custom limit entry");

        require(GameEnvironment.ParseCustomFps("45") == 45, "45 is a custom limit");
        require(GameEnvironment.ParseCustomFps(" 72 ") == 72, "Spaces around the number are ignored");
        require(GameEnvironment.ParseCustomFps("30") == 30 && GameEnvironment.ParseCustomFps("1000") == 1000, "30 and 1000 are the ends of the range");
        foreach (var bad in new[] { "29", "1001", "0", "-45", "+45", "45.0", "4 5", "45fps", "", "99999999999" })
            require(GameEnvironment.ParseCustomFps(bad) == null, $"\"{bad}\" is refused as a custom limit");
        require(GameEnvironment.ParseCustomFps(null) == null, "No text is refused");

        var s = new LauncherSettings();
        var env = GameEnvironment.Build(s);
        require(GameEnvironment.Fps(s) == "60" && env["BB_FPS"] == "60" && env["BB_FPS_LIMIT"] == "60" && env["BB_VBLANK_HZ"] == "60",
            "Without a choice the game runs the 60 FPS preset");

        s.Set("fps_mode", "uncap");
        env = GameEnvironment.Build(s);
        require(env["BB_FPS"] == "uncap" && env["BB_FPS_LIMIT"] == "0" && env["BB_VBLANK_HZ"] == "0", "Uncapped stays without a limit");

        s.Set("fps_mode", Choices.Custom);
        env = GameEnvironment.Build(s);
        require(GameEnvironment.Fps(s) == Choices.Custom && env["BB_FPS"] == "uncap" && env["BB_FPS_LIMIT"] == "45" && env["BB_VBLANK_HZ"] == "0",
            "A custom limit with no number yet runs uncapped timing limited to 45 FPS");
        require(GameEnvironment.FpsLabel(s) == "45 FPS", "The Play page names the custom limit by its number");

        s.Set("fps_custom", 72);
        env = GameEnvironment.Build(s);
        require(env["BB_FPS"] == "uncap" && env["BB_FPS_LIMIT"] == "72" && env["BB_VBLANK_HZ"] == "0", "72 reaches the engine as the frame limit");

        s.Set("fps_custom", "240");
        require(GameEnvironment.Build(s)["BB_FPS_LIMIT"] == "240", "A number stored as text is read the same");

        foreach (var preset in new[] { "30", "60", "90", "120", "144" })
        {
            s.Set("fps_custom", int.Parse(preset, System.Globalization.CultureInfo.InvariantCulture));
            env = GameEnvironment.Build(s);
            require(GameEnvironment.Fps(s) == preset && env["BB_FPS"] == preset && env["BB_FPS_LIMIT"] == preset,
                $"A custom {preset} runs the tested {preset} FPS preset");
        }

        foreach (var bad in new[] { 29, 1001, 0, -60 })
        {
            s.Set("fps_custom", bad);
            env = GameEnvironment.Build(s);
            require(env["BB_FPS"] == "uncap" && env["BB_FPS_LIMIT"] == "45", $"A stored {bad} falls back to 45, never to an engine-refused limit");
        }

        s.Set("fps_custom", 45);
        var shared = SharedSettings.Take(new IniFile(), s);
        require(shared.Launcher.ContainsKey("fps_mode") && shared.Launcher.ContainsKey("fps_custom"), "Shared settings carry the custom limit with the frame rate");
    }
}
