// SPDX-License-Identifier: GPL-3.0-or-later
using BloodborneLauncher.Core;

static class RtReflectionsChecks
{
    public static void Run(Action<bool, string> require)
    {
        var root = Path.Combine(Path.GetTempPath(), "lantern-rt-reflections-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(root);
        try
        {
            require(Choices.RtReflectionsKey == "rt_reflections", "The launcher row writes the engine's lantern.ini key rt_reflections");
            require(Choices.RtReflectionsHint.Contains("takes effect at game start"), "The row says it takes effect at game start");

            var path = Path.Combine(root, "lantern.ini");
            var fresh = new IniFile(path);
            fresh.Load();
            require(fresh.Flag(Choices.RtReflectionsKey), "With no lantern.ini the row shows on, as the engine's default");

            File.WriteAllText(path, "# Lantern Engine settings\nrt_reflections=0\neffect_ray_tracing=1\n");
            var off = new IniFile(path);
            off.Load();
            require(!off.Flag(Choices.RtReflectionsKey), "rt_reflections=0 shows off");
            require(off.Flag("effect_ray_tracing"), "the ray tracing row is untouched");

            off.Set(Choices.RtReflectionsKey, "1");
            require(off.Save() == SaveOutcome.Written, "lantern.ini saves");
            var text = File.ReadAllText(path);
            require(text.Contains("\nrt_reflections=1\n"), "turning the row on writes rt_reflections=1");
            require(!text.Contains("effect_ssr=1"), "the row never turns the Screen-space reflections setting on");
            require(text.Contains("\neffect_ray_tracing=1\n"), "the ray tracing setting is kept");
        }
        finally
        {
            Directory.Delete(root, true);
        }
    }
}
