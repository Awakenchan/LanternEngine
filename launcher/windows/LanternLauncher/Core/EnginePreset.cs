namespace BloodborneLauncher.Core
{
    /// <summary>
    /// Graphics › Engine preset: the newer engine features on or off in one go. New is the default;
    /// Legacy runs the engine the way the 0.9.33 stable did (the features that were only on in
    /// betas off). The shader compiler and occlusion culling are switches of their own. Changing a single feature by hand shows Custom.
    /// </summary>
    public static class EnginePreset
    {
        public const string New = "new", Legacy = "legacy", Custom = "custom";

        /// <summary>Each feature's setting and its value in New; Legacy has the opposite.</summary>
        private static readonly (string Key, bool New)[] Features =
        {
            ("exp_fast_draws", true),
            ("exp_compile_skip", true),
        };

        public static readonly Choice[] Choices =
        {
            new(L.T("New (recommended)"), New, L.T("The current engine: faster draw thread, quicker shader compiling, more VRAM for textures")),
            new(L.T("Legacy (0.9.33)"), Legacy, L.T("The engine as 0.9.33 ran it, with those features off. Try it if the new engine crashes or draws something wrong")),
            new(L.T("Custom"), Custom, L.T("Features below changed one by one")),
        };

        public static string Current(LauncherSettings s, IniFile ini)
        {
            var vramOn = VramBudget.On(ini);
            if (vramOn && Features.All(f => s.Bool(f.Key) == f.New)) return New;
            if (!vramOn && Features.All(f => s.Bool(f.Key) != f.New)) return Legacy;
            return Custom;
        }

        public static void Apply(LauncherSettings s, IniFile ini, string preset)
        {
            if (preset is not (New or Legacy)) return;
            foreach (var (key, value) in Features)
                s.Set(key, preset == New ? value : !value);
            VramBudget.Set(ini, preset == New);
        }
    }
}
