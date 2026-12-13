using Avalonia;
using Avalonia.Controls;
using Avalonia.Layout;
using BloodborneLauncher.Core;

namespace BloodborneLauncher.Views
{
    /// <summary>Gameplay and camera switches (built-in patches), then mod folders with their load order.</summary>
    public sealed class ModsPage : LauncherPage
    {
        private readonly StackPanel _modList = new();
        private readonly TextBlock _modsHint;
        private List<Mods.Entry> _mods = new();

        public ModsPage() : base(L.T("Mods"),
            L.T("Extract each mod into its own folder (with dvdroot_ps4, or straight chr/, parts/ and so on). Applied when the game starts."))
        {
            Group(L.T("Gameplay"));
            PatchToggle(SymbolRegular.Flash24, L.T(Patches.Lamp2Lamp), Patches.Lamp2Lamp);
            PatchToggle(SymbolRegular.Flash24, L.T(Patches.Lamp2LampBosses), Patches.Lamp2LampBosses);
            PatchToggle(SymbolRegular.Heart24, L.T(Patches.DisableRally), Patches.DisableRally);
            PatchToggle(SymbolRegular.XboxController24, L.T(Patches.SensitiveAnalog), Patches.SensitiveAnalog);
            PatchToggle(SymbolRegular.Cube24, L.T(Patches.Ds1Physics), Patches.Ds1Physics);
            PatchToggle(SymbolRegular.Cube24, L.T(Patches.LowerPhysics), Patches.LowerPhysics);

            Group(L.T("Camera"));
            PatchToggle(SymbolRegular.Video24, L.T(Patches.NoAutoCamera), Patches.NoAutoCamera);
            PatchToggle(SymbolRegular.Video24, L.T(Patches.CameraDistance), Patches.CameraDistance);

            Group(L.T("Mods"));
            SettingToggle(SymbolRegular.PuzzlePiece24, L.T("Load mods"), L.T("When two mods replace the same file, the one lower in the list wins"),
                "mods_enabled");
            Add(Card(SymbolRegular.Folder24, L.T("Mods folder"), "", Row(
                SmallButton(L.T("Browse"), SymbolRegular.FolderOpen24, (_, _) =>
                {
                    if (PickFolder(L.T("Mods folder"), GameEnvironment.ModsDir(S)) is { } path)
                    {
                        S.Set("mods_dir", path);
                        Ws.SaveSoon();
                        RefreshMods();
                    }
                }),
                IconButton(SymbolRegular.Open24, PlayPage.OpenTip, (_, _) => Paths.OpenFolder(GameEnvironment.ModsDir(S))),
                IconButton(SymbolRegular.ArrowClockwise24, L.T("Refresh the list"), (_, _) => RefreshMods())), out _modsHint));
            Body.Children.Add(_modList);

            Ws.PortChanged += OnShown;
        }

        public override void OnShown()
        {
            RefreshMods();
        }

        private int _modReads;
        private string? _modsShown;

        /// <summary>Reads the mods folder on a worker thread; the list is made again only when it changed.</summary>
        private async void RefreshMods()
        {
            var read = ++_modReads;
            var dir = GameEnvironment.ModsDir(S);
            List<Mods.Entry> mods;
            try { mods = await Task.Run(() => Mods.Load(dir)); }
            catch (Exception e)
            {
                Ws.Log(L.T("Could not read the mods folder: ") + e.Message, LogLevel.Warn);
                return;
            }
            if (read != _modReads) return;
            _mods = mods;
            SetHint(_modsHint, _mods.Count == 0 ? L.F($"{dir} — no mods") : _mods.Count == 1 ? L.F($"{dir} — 1 mod") : L.F($"{dir} — {_mods.Count} mods"));
            var shown = string.Join("|", _mods.Select(m => $"{m.Name}={m.Enabled}"));
            if (shown == _modsShown) return;
            DrawMods();
        }

        private void DrawMods()
        {
            _modsShown = string.Join("|", _mods.Select(m => $"{m.Name}={m.Enabled}"));
            _modList.Children.Clear();
            for (var i = 0; i < _mods.Count; i++)
            {
                var index = i;
                var mod = _mods[i];
                var toggle = new ToggleSwitch { IsChecked = mod.Enabled, VerticalAlignment = VerticalAlignment.Center, Margin = new Thickness(8, 0, 0, 0) };
                toggle.Click += (_, _) =>
                {
                    _mods[index] = mod with { Enabled = toggle.IsChecked == true };
                    SaveMods();
                };
                var up = IconButton(SymbolRegular.ArrowUp24, L.T("Load earlier"), (_, _) => Move(index, -1));
                var down = IconButton(SymbolRegular.ArrowDown24, L.T("Load later"), (_, _) => Move(index, 1));
                up.IsEnabled = i > 0;
                down.IsEnabled = i < _mods.Count - 1;

                var card = Card(SymbolRegular.Box24, mod.Name, L.F($"Load order {i + 1}"), Row(up, down, toggle), out _);
                card.Margin = new Thickness(24, 0, 0, 4);
                _modList.Children.Add(card);
            }
        }

        private void Move(int index, int direction)
        {
            var target = index + direction;
            if (target < 0 || target >= _mods.Count) return;
            (_mods[index], _mods[target]) = (_mods[target], _mods[index]);
            SaveMods();
            DrawMods();
        }

        private void SaveMods()
        {
            try
            {
                Mods.Save(_mods);
            }
            catch (Exception e)
            {
                Ws.Log(L.T("Could not save mods.json: ") + e.Message, LogLevel.Bad);
            }
        }
    }
}
