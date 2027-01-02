// SPDX-License-Identifier: GPL-3.0-or-later
namespace BloodborneLauncher.Core
{
    public static class VramBudget
    {
        public const string IniKey = "vram_budget";
        public const string LauncherKey = "exp_vram_budget";

        public static bool On(IniFile ini) => ini.Get(IniKey, "1") != "0";

        public static void Set(IniFile ini, bool on) => ini.Set(IniKey, on ? "1" : "0");

        public static bool LauncherOff(LauncherSettings s) => s.Str(LauncherKey).Length > 0 && !s.Bool(LauncherKey);

        public static bool Move(LauncherSettings s, IniFile ini, Func<bool> saveIni)
        {
            if (!LauncherOff(s) || ini.Get(IniKey).Length > 0) return false;
            Set(ini, false);
            saveIni();
            return true;
        }
    }
}
