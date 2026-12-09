// SPDX-License-Identifier: GPL-3.0-or-later
namespace BloodborneLauncher.Core
{
    public enum MenuKeyVerdict { Usable, Unknown, Modifier, Escape, EngineKey, GameKey, TalkKey }

    public static class MenuKey
    {
        public const string IniKey = "menu_key";
        public const string Default = "Insert";

        private static readonly HashSet<string> EngineKeys = new(StringComparer.OrdinalIgnoreCase)
        {
            "Return", "Keypad Enter", "Space", "Tab", "Backspace", "Delete", "Up", "Down", "Left", "Right", "F2", "F11",
        };

        public static string Stored(IniFile ini)
        {
            var text = (ini.Raw(IniKey) ?? "").Trim();
            return text.Length == 0 ? Default : text;
        }

        public static ControlDef? BoundTo(string name, IniFile ini)
        {
            if (ini.Get("pc_controls", "1") == "0") return null;
            return InputMap.Controls.FirstOrDefault(c => Bindings.Get(ini, c)
                .Any(n => !InputMap.IsMouse(n) && InputMap.Base(n).Equals(name, StringComparison.OrdinalIgnoreCase)));
        }

        public static string? TalkKey(IniFile ini)
        {
            if (ini.Get("voice_enabled", "1") == "0" || ini.Get("voice_push_to_talk", "1") == "0") return null;
            if (!int.TryParse(ini.Get("voice_talk_key", "25"), out var code)) return null;
            return code switch
            {
                >= 4 and <= 29 => ((char)('A' + code - 4)).ToString(),
                >= 30 and <= 38 => ((char)('1' + code - 30)).ToString(),
                39 => "0",
                >= 58 and <= 69 => "F" + (code - 57),
                >= 104 and <= 115 => "F" + (code - 91),
                _ => null,
            };
        }

        public static MenuKeyVerdict Check(string name, IniFile ini)
        {
            var key = InputMap.Canonical(name);
            if (key == null || InputMap.IsMouse(key) || key != InputMap.Base(key)) return MenuKeyVerdict.Unknown;
            if (key.Equals(Default, StringComparison.OrdinalIgnoreCase)) return MenuKeyVerdict.Usable;
            if (InputMap.IsModifierName(key) || key is "Left GUI" or "Right GUI") return MenuKeyVerdict.Modifier;
            if (key == "Escape") return MenuKeyVerdict.Escape;
            if (EngineKeys.Contains(key)) return MenuKeyVerdict.EngineKey;
            if (BoundTo(key, ini) != null) return MenuKeyVerdict.GameKey;
            return key.Equals(TalkKey(ini), StringComparison.OrdinalIgnoreCase) ? MenuKeyVerdict.TalkKey : MenuKeyVerdict.Usable;
        }

        public static string Effective(IniFile ini)
        {
            var stored = Stored(ini);
            return Check(stored, ini) == MenuKeyVerdict.Usable ? InputMap.Canonical(stored) ?? Default : Default;
        }

        public static string Display(IniFile ini) => InputMap.Display(Effective(ini));

        public static string Why(MenuKeyVerdict verdict, string name, IniFile ini) => verdict switch
        {
            MenuKeyVerdict.Unknown => L.F($"{name} cannot open the menu: it is not a single key"),
            MenuKeyVerdict.Modifier => L.F($"{name} cannot open the menu: a modifier key alone"),
            MenuKeyVerdict.Escape => L.F($"{name} cannot open the menu: Esc closes menus"),
            MenuKeyVerdict.EngineKey => L.F($"{name} cannot open the menu: the in-game menu or the engine uses it"),
            MenuKeyVerdict.GameKey => L.F($"{name} cannot open the menu: {BoundTo(name, ini)?.Label ?? ""} uses it"),
            MenuKeyVerdict.TalkKey => L.F($"{name} cannot open the menu: it is the push-to-talk key"),
            _ => "",
        };

        public static string? Problem(IniFile ini)
        {
            var stored = Stored(ini);
            var verdict = Check(stored, ini);
            return verdict == MenuKeyVerdict.Usable ? null : L.F($"{Why(verdict, stored, ini)}. Insert opens the menu until you change it");
        }

        public static string Text(string translated, IniFile? ini)
        {
            if (ini == null) return translated;
            var key = Effective(ini);
            return key == Default ? translated : translated.Replace(Default, InputMap.Display(key), StringComparison.Ordinal);
        }

        public static Choice[] Choices(IEnumerable<Choice> choices, IniFile ini) =>
            choices.Select(c => c with { Label = Text(c.Label, ini), Note = c.Note == null ? null : Text(c.Note, ini) }).ToArray();

        public static Dictionary<string, string> Reserved(IniFile ini)
        {
            var key = Effective(ini);
            return new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase)
            {
                [key] = L.F($"{InputMap.Display(key)} opens the port's settings menu"),
            };
        }
    }
}
