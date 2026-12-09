// SPDX-License-Identifier: GPL-3.0-or-later
using System.Diagnostics;
using BloodborneLauncher.Core;

static class MenuKeyChecks
{
    private static readonly string[] Strings =
    {
        "Back to Insert", "In-game menu key", "Press a key", "In-game menu key: {0}.",
        "{0} cannot open the menu: it is not a single key", "{0} cannot open the menu: a modifier key alone",
        "{0} cannot open the menu: Esc closes menus", "{0} cannot open the menu: the in-game menu or the engine uses it",
        "{0} cannot open the menu: {1} uses it", "{0}. Insert opens the menu until you change it",
        "{0} cannot open the menu: it is the push-to-talk key",
        "{0} opens the port's settings menu",
    };

    private static IniFile Ini(string root, string text)
    {
        var path = Path.Combine(root, Guid.NewGuid().ToString("N") + ".ini");
        File.WriteAllText(path, text);
        var ini = new IniFile(path);
        ini.Load();
        return ini;
    }

    public static void Run(Action<bool, string> require)
    {
        var root = Path.Combine(Path.GetTempPath(), "lantern-menu-key-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(root);
        try
        {
            var fresh = Ini(root, "# launcher\n");
            require(MenuKey.Stored(fresh) == "Insert" && MenuKey.Effective(fresh) == "Insert", "With no menu_key the menu opens with Insert");
            require(MenuKey.Problem(fresh) == null, "Insert is never a problem");
            require(MenuKey.Check("F8", fresh) == MenuKeyVerdict.Usable, "F8 can open the menu");
            require(MenuKey.Effective(Ini(root, "menu_key=f8\n")) == "F8", "A name is read whatever its case and kept as the engine writes it");
            require(MenuKey.Effective(Ini(root, "menu_key=  Home  \n")) == "Home", "Spaces around the name are ignored");
            foreach (var name in new[] { "", "Banana", "Ctrl+F8", "Shift+Insert", "Mouse4", "WheelUp" })
                require(MenuKey.Check(name, fresh) == MenuKeyVerdict.Unknown, "Not a single key: " + name);
            foreach (var name in new[] { "Left Shift", "Right Ctrl", "Left Alt", "Left GUI", "Right GUI" })
                require(MenuKey.Check(name, fresh) == MenuKeyVerdict.Modifier, "A modifier alone is refused: " + name);
            require(MenuKey.Check("Escape", fresh) == MenuKeyVerdict.Escape, "Escape is refused");
            foreach (var name in new[] { "Return", "Space", "Tab", "Backspace", "Delete", "Up", "Down", "Left", "Right", "F2", "F11" })
                require(MenuKey.Check(name, fresh) == MenuKeyVerdict.EngineKey, "A key the menu or the engine uses is refused: " + name);
            require(MenuKey.Check("W", fresh) == MenuKeyVerdict.GameKey, "W is Move forward by default and is refused");
            require(MenuKey.Why(MenuKeyVerdict.GameKey, "W", fresh).Contains("Move forward"), "The warning names the action that uses the key");
            require(MenuKey.Check("W", Ini(root, "pc_controls=0\n")) == MenuKeyVerdict.Usable, "Without PC controls the action keys are not checked");
            require(MenuKey.Check("Insert", Ini(root, "bind.dpad_up=Insert\n")) == MenuKeyVerdict.Usable, "Insert always opens the menu");
            require(MenuKey.TalkKey(fresh) == "V", "The default push-to-talk key is V");
            require(MenuKey.Check("F9", Ini(root, "voice_talk_key=66\n")) == MenuKeyVerdict.TalkKey, "The push-to-talk key is refused");
            require(MenuKey.Check("K", Ini(root, "voice_talk_key=14\npc_controls=0\n")) == MenuKeyVerdict.TalkKey, "A letter push-to-talk key is refused");
            require(MenuKey.Check("F9", Ini(root, "voice_talk_key=66\nvoice_push_to_talk=0\n")) == MenuKeyVerdict.Usable, "Without push to talk its key is free");
            require(MenuKey.Check("F9", Ini(root, "voice_talk_key=66\nvoice_enabled=0\n")) == MenuKeyVerdict.Usable, "Without voice chat its key is free");
            require(MenuKey.Check("F9", Ini(root, "voice_talk_key=-2\n")) == MenuKeyVerdict.Usable, "A mouse talk button does not block a key");
            require(MenuKey.Effective(Ini(root, "menu_key=F13\nvoice_talk_key=104\n")) == "Insert", "A menu key on the talk key falls back to Insert");

            var taken = Ini(root, "menu_key=F8\nbind.dpad_up=Shift+F8\n");
            require(MenuKey.Check("F8", taken) == MenuKeyVerdict.GameKey, "A combination with the key counts as the game using it");
            require(MenuKey.Effective(taken) == "Insert", "A menu key a game action uses falls back to Insert");
            require(MenuKey.Problem(taken) is { } problem && problem.Contains("D-pad up") && problem.Contains("Insert"),
                "The launcher says which action holds the key and that Insert opens the menu");
            foreach (var value in new[] { "Escape", "Left Shift", "Banana", "   ", "Return" })
                require(MenuKey.Effective(Ini(root, "menu_key=" + value + "\n")) == "Insert", "An unusable menu_key falls back to Insert: " + value);

            var f8 = Ini(root, "menu_key=F8\n");
            require(MenuKey.Text("Also in game: Insert or L3 + R3", f8) == "Also in game: F8 or L3 + R3", "Texts name the bound key");
            require(MenuKey.Text("Also in game: Insert or L3 + R3", fresh) == "Also in game: Insert or L3 + R3", "Texts keep Insert by default");
            require(MenuKey.Text("Insert", null) == "Insert", "Without lantern.ini a text keeps Insert");
            var choices = MenuKey.Choices(Choices.OverlayKeys, f8);
            require(choices.Length == Choices.OverlayKeys.Length && choices[0].Label.Contains("F8") && !choices[0].Label.Contains("Insert"),
                "The menu shortcut choices name the bound key");
            require(choices.Select(c => c.Value).SequenceEqual(Choices.OverlayKeys.Select(c => c.Value)), "The shortcut values are unchanged");
            require(MenuKey.Reserved(f8).ContainsKey("F8") && !MenuKey.Reserved(f8).ContainsKey("Insert"), "Only the bound key is reserved");
            require(MenuKey.Reserved(fresh).ContainsKey("Insert"), "Insert is reserved by default");

            f8.Set(MenuKey.IniKey, "Home");
            require(f8.Save() == SaveOutcome.Written, "lantern.ini saves");
            var reread = new IniFile(f8.FilePath);
            reread.Load();
            require(reread.Raw(MenuKey.IniKey) == "Home", "The menu key is written to lantern.ini");

            foreach (var (code, _) in Localization.Languages.Where(l => l.Code != "en"))
            {
                var catalog = Localization.Catalog(code)!;
                foreach (var (english, translated) in catalog)
                    require(!english.Contains("Insert") || translated.Contains("Insert"),
                        code + ": a text about the Insert key must say Insert so it can show the bound key: " + english);
                foreach (var text in Strings)
                    require(catalog.ContainsKey(text), code + ": missing menu key text: " + text);
            }
        }
        finally
        {
            Directory.Delete(root, true);
        }
    }

    public static int RoundTrip(string engineWriter, Action<bool, string> require)
    {
        var root = Path.Combine(Path.GetTempPath(), "lantern-menu-key-trip-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(root);
        try
        {
            var path = Path.Combine(root, "lantern.ini");
            File.WriteAllText(path, "# launcher\n");
            var ini = new IniFile(path);
            ini.Load();
            ini.Set(MenuKey.IniKey, "F8");
            ini.Set(Choices.RtReflectionsKey, "0");
            require(ini.Save() == SaveOutcome.Written, "The launcher saves lantern.ini");

            var start = new ProcessStartInfo(engineWriter) { UseShellExecute = false, RedirectStandardOutput = true };
            start.ArgumentList.Add("--round-trip");
            start.ArgumentList.Add(path);
            start.Environment.Remove("LANTERN_RT_REFLECTIONS");
            using var engine = Process.Start(start)!;
            var output = engine.StandardOutput.ReadToEnd();
            engine.WaitForExit();
            Console.Write(output);
            require(engine.ExitCode == 0, "The engine saves lantern.ini");
            require(output.Contains("engine-read menu_key=F8 rt_reflections=0"), "The engine reads the launcher's menu key and reflections row");

            var back = new IniFile(path);
            back.Load();
            require(back.Raw(MenuKey.IniKey) == "Home" && MenuKey.Effective(back) == "Home", "The launcher reads the menu key the game menu saved");
            require(back.Flag(Choices.RtReflectionsKey), "The launcher reads the reflections row the game menu saved");
            Console.WriteLine("PASS: lantern.ini round trip launcher to engine to launcher (menu_key, rt_reflections)");
            return 0;
        }
        finally
        {
            Directory.Delete(root, true);
        }
    }
}
