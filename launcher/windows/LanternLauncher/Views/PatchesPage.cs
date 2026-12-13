using Avalonia;
using Avalonia.Controls;
using Avalonia.Layout;
using BloodborneLauncher.Core;

namespace BloodborneLauncher.Views
{
    /// <summary>Eboot patches: the built-in ones in groups (the light grid as one choice), then the
    /// patches folder and every other patch (the player's own files).</summary>
    public sealed class PatchesPage : LauncherPage
    {
        private readonly StackPanel _patchList = new();
        private readonly TextBlock _patchesHint;
        private List<(Patches.Patch Patch, bool On)> _patches = new();

        public PatchesPage() : base(L.T("Patches"),
            L.T("shadPS4-format XML patches for version 01.09. Put your own patches in a file of their own: Bloodborne.xml is replaced on every update."))
        {
            foreach (var (group, names) in Patches.Groups)
            {
                Group(L.T(group));
                foreach (var name in names)
                    PatchToggle(GroupIcon(group), L.T(Title(name)), name);
                if (group == "Display & performance")
                    ComboRow(SymbolRegular.Layer24, L.T("Light grid"),
                        L.T("Far fewer light draw calls. Pick the one that matches your window size, not the render size. Takes effect at the next start"),
                        new[] { new Choice(L.T("Off"), "off") }.Concat(Patches.LightGrids.Select(g => new Choice(g.Label, g.Value))).ToArray(),
                        () =>
                        {
                            var profile = Patches.LoadProfile();
                            return Patches.LightGrids.LastOrDefault(g => Patches.IsOn(Patches.BuiltIn(g.Name), profile)).Value ?? "off";
                        },
                        v => SavePatches(Patches.LightGrids.Select(g => (g.Name, g.Value == v)).ToArray()));
            }

            Group(L.T("Your patches"));
            Add(Card(SymbolRegular.Folder24, L.T("Patches folder"), "", Row(
                SmallButton(L.T("Browse"), SymbolRegular.FolderOpen24, (_, _) =>
                {
                    if (PickFolder(L.T("Patches folder"), GameEnvironment.PatchesDir(S)) is { } path)
                    {
                        S.Set("patches_dir", path);
                        Ws.SaveSoon();
                        RefreshPatches();
                    }
                }),
                IconButton(SymbolRegular.Open24, PlayPage.OpenTip, (_, _) => Paths.OpenFolder(GameEnvironment.PatchesDir(S))),
                IconButton(SymbolRegular.ArrowClockwise24, L.T("Refresh the list"), (_, _) => RefreshPatches())), out _patchesHint));
            Body.Children.Add(_patchList);

            Ws.PortChanged += OnShown;
        }

        public override void OnShown() => RefreshPatches();

        /// <summary>The patch's name without its "(Read note)" / "(READ NOTES)" tail: the note is right below.</summary>
        private static string Title(string name) =>
            name.Replace(" (Read note)", "").Replace(" (READ NOTES)", "");

        private static SymbolRegular GroupIcon(string group) => group switch
        {
            "Fixes & system" => SymbolRegular.Wrench24,
            "Display & performance" => SymbolRegular.Gauge24,
            "Gameplay" => SymbolRegular.Games24,
            "Camera" => SymbolRegular.Video24,
            _ => SymbolRegular.Beaker24,
        };

        private int _patchReads;
        private string? _patchesShown;

        /// <summary>Reads the patch files on a worker thread (every XML in the folder is parsed); the
        /// list is made again only when it changed.</summary>
        private async void RefreshPatches()
        {
            var read = ++_patchReads;
            var dir = GameEnvironment.PatchesDir(S);
            List<(Patches.Patch, bool)> patches;
            try
            {
                patches = await Task.Run(() =>
                {
                    var profile = Patches.LoadProfile();
                    return Patches.Discover(dir).Where(p => !(p.File == "Bloodborne.xml" && Patches.NotListed.Contains(p.Name))).Select(p => (p, Patches.IsOn(p, profile))).ToList();
                });
            }
            catch (Exception e)
            {
                Ws.Log(L.T("Could not read the patches folder: ") + e.Message, LogLevel.Warn);
                return;
            }
            if (read != _patchReads) return;
            _patches = patches;
            SetHint(_patchesHint, dir);
            var cheatsOff = Ini.Get("seamless_enabled") == "1" || (Ini.Get("online_enabled") == "1" && !HuntersDream.OnlinePaused);
            var shown = string.Join("\u0001", _patches.Select(p => $"{p.Patch.Key}|{p.Patch.Name}|{p.Patch.File}|{p.Patch.Author}|{p.Patch.Note}={p.On}")) + (cheatsOff ? "\u0002" : "");
            if (shown == _patchesShown) return;
            _patchesShown = shown;

            _patchList.Children.Clear();
            for (var i = 0; i < _patches.Count; i++)
            {
                var index = i;
                var (patch, on) = _patches[i];
                var toggle = new ToggleSwitch { IsChecked = on, VerticalAlignment = VerticalAlignment.Center };
                toggle.Click += (_, _) =>
                {
                    _patches[index] = (patch, toggle.IsChecked == true);
                    try
                    {
                        Patches.Save(_patches);
                    }
                    catch (Exception e)
                    {
                        Ws.Log(L.T("Could not save patches.json: ") + e.Message, LogLevel.Bad);
                    }
                };
                var source = patch.File + (patch.Author.Length > 0 ? L.F($" · by {patch.Author}") : "");
                var hint = patch.Note.Length > 0 ? patch.Note + "\n\n" + source : source;
                var card = Card(SymbolRegular.DocumentText24, patch.Name, hint, toggle, out var note);
                if (cheatsOff && OnlineStatus.CheatLike(patch.Key)) SetHint(note, OnlineStatus.CheatLikeNote);
                card.Margin = new Thickness(24, 0, 0, 4);
                if (patch.Note.Length > 0)
                    card.SetTip(SettingRow.Wrapped(patch.Note));
                _patchList.Children.Add(card);
            }
        }
    }
}
