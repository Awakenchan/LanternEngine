using System.IO;

namespace BloodborneLauncher.Core
{
    /// <summary>
    /// The environment bb-start gets from the launcher. Most settings travel in lantern.ini
    /// (graphics, controls, online); these are the ones the engine takes from the environment.
    /// </summary>
    public static class GameEnvironment
    {
        public static string GameDir(LauncherSettings s) => Paths.Expand(s.Str("game_dir"));

        /// <summary>The saves folder the player chose (or the package's user folder): the Main profile.</summary>
        public static string SavesRoot(LauncherSettings s) =>
            SavesFolder.Absolute(s.Str("user_dir") is { Length: > 0 } dir ? Paths.Expand(dir) : Path.Combine(Paths.DataDir, "user"));

        /// <summary>Where the game keeps saves and trophies: the current player profile's folder.</summary>
        public static string UserDir(LauncherSettings s) =>
            PlayerProfiles.Folder(s, PlayerProfiles.Current(s));

        /// <summary>The dumped add-ons' folder (The Old Hunters on base-game dumps): the one chosen on
        /// the Play page, else one found next to the game folder (<see cref="FoundDlc"/>), or "".</summary>
        public static string DlcDir(LauncherSettings s) =>
            s.Bool("dlc_ignore") ? "" :
            s.Str("dlc_dir") is { Length: > 0 } dir ? Paths.Expand(dir) : FoundDlc(GameDir(s)) ?? "";

        // A class, not a value tuple: the Play page looks on a worker thread, so the pair is
        // swapped whole and never read half-written.
        private static Tuple<string, string?> _foundDlc = Tuple.Create("", (string?)null);

        /// <summary>An add-on dump near the game folder, as other launchers find it: a folder with an
        /// add-on's sce_sys\param.sfo (category "ac") inside the game folder, beside it or one level
        /// below a folder beside it (CUSA00207-DLC\SPEXPANSIONDLC03, addcont\CUSA00207\...). Returns
        /// the folder holding the add-ons (the engine reports each one in it), or null.</summary>
        public static string? FoundDlc(string game)
        {
            if (game.Length == 0 || !Directory.Exists(game)) return null;
            var cached = _foundDlc;
            if (cached.Item1 == game) return cached.Item2;
            string? found = null;
            try
            {
                var parent = Directory.GetParent(Path.GetFullPath(game).TrimEnd('\\', '/'))?.FullName;
                IEnumerable<string> Children(string dir)
                {
                    try { return Directory.EnumerateDirectories(dir); } catch (Exception) { return Array.Empty<string>(); }
                }
                var near = Children(game).ToList();
                // An addcont folder inside the game folder: game\addcont\<add-on> or game\addcont\<title id>\<add-on>.
                foreach (var inside in near.Where(d => string.Equals(Path.GetFileName(d), "addcont", StringComparison.OrdinalIgnoreCase)).ToList())
                    foreach (var child in Children(inside))
                    {
                        near.Add(child);
                        near.AddRange(Children(child).Take(50));
                    }
                if (parent != null)
                    foreach (var sibling in Children(parent).Take(200))
                    {
                        near.Add(sibling);
                        near.AddRange(Children(sibling).Take(50));
                        // shadPS4's addcont\<title id>\<add-on>
                        if (string.Equals(Path.GetFileName(sibling), "addcont", StringComparison.OrdinalIgnoreCase))
                            foreach (var title in Children(sibling)) near.AddRange(Children(title));
                    }
                var addon = near.FirstOrDefault(IsAddon);
                if (addon != null)
                {
                    var holder = Path.GetDirectoryName(addon)!;
                    found = parent != null && string.Equals(holder, parent, StringComparison.OrdinalIgnoreCase) ? addon : holder;
                }
            }
            catch (Exception) { }
            _foundDlc = Tuple.Create(game, found);
            return found;
        }

        /// <summary>Whether <paramref name="dir"/> is a dumped add-on: its param.sfo's CATEGORY is "ac".</summary>
        private static bool IsAddon(string dir)
        {
            try
            {
                var path = Path.Combine(dir, "sce_sys", "param.sfo");
                if (!File.Exists(path) || new FileInfo(path).Length > 65536) return false;
                var sfo = File.ReadAllBytes(path);
                if (sfo.Length < 20 || sfo[0] != 0 || sfo[1] != (byte)'P' || sfo[2] != (byte)'S' || sfo[3] != (byte)'F') return false;
                int U32(int at) => BitConverter.ToInt32(sfo, at);
                int keys = U32(8), data = U32(12), count = U32(16);
                for (var i = 0; i < count && 20 + 16 * (i + 1) <= sfo.Length; i++)
                {
                    var e = 20 + 16 * i;
                    var k = keys + (sfo[e] | sfo[e + 1] << 8);
                    var v = data + U32(e + 12);
                    if (k + 9 > sfo.Length || v + 2 > sfo.Length) continue;
                    if (System.Text.Encoding.ASCII.GetString(sfo, k, 9) == "CATEGORY\0")
                        return sfo[v] == (byte)'a' && sfo[v + 1] == (byte)'c';
                }
            }
            catch (Exception) { }
            return false;
        }

        public static string ModsDir(LauncherSettings s) =>
            s.Str("mods_dir") is { Length: > 0 } dir ? Paths.Expand(dir) : Path.Combine(Paths.DataDir, "mods");

        public static string PatchesDir(LauncherSettings s) =>
            s.Str("patches_dir") is { Length: > 0 } dir ? Paths.Expand(dir) : Path.Combine(Paths.DataDir, "patches");

        /// <summary>30, 60 and 90 are the engine's fixed presets; 120 and uncapped use the uncapped
        /// patch (bb-start turns them into BB_FPS=uncap with a limit).</summary>
        public static string Fps(LauncherSettings s)
        {
            var mode = s.Str("fps_mode");
            if (mode == Choices.Custom)
            {
                var custom = CustomFps(s).ToString(System.Globalization.CultureInfo.InvariantCulture);
                return FpsPresets.Contains(custom) ? custom : Choices.Custom;
            }
            return FpsPresets.Contains(mode) || mode == "uncap" ? mode : "60";
        }

        public const int CustomFpsMin = 30;
        public const int CustomFpsMax = 1000;
        public const int CustomFpsDefault = 45;
        private static readonly string[] FpsPresets = { "30", "60", "90", "120", "144" };

        public static bool ValidCustomFps(int fps) => fps >= CustomFpsMin && fps <= CustomFpsMax;

        public static int? ParseCustomFps(string? text) =>
            int.TryParse((text ?? "").Trim(), System.Globalization.NumberStyles.None, System.Globalization.CultureInfo.InvariantCulture, out var fps) &&
            ValidCustomFps(fps) ? fps : null;

        public static int CustomFps(LauncherSettings s) => s.Int("fps_custom") is var fps && ValidCustomFps(fps) ? fps : CustomFpsDefault;

        public static string FpsLabel(LauncherSettings s) =>
            Fps(s) == Choices.Custom ? $"{CustomFps(s)} FPS" : Choices.FpsModes.FirstOrDefault(c => c.Value == Fps(s))?.Label.Split(" (")[0] ?? Fps(s);

        /// <summary>This launch's answer about a region-changing patch while online ("keep" or
        /// "skip"; scripts/patches.py leaves it out unless "keep"), or null when none is on.</summary>
        public static string? RegionPatchOnline { get; set; }

        /// <summary>This launch's answer about a third-party resolution patch while the output
        /// resolution isn't 1920 x 1080 ("keep" or "skip"; scripts/patches.py leaves it out unless
        /// "keep"), or null when none is on.</summary>
        public static string? ResolutionPatchChoice { get; set; }

        public static Dictionary<string, string> Build(LauncherSettings s)
        {
            var fps = Fps(s);
            var customFps = fps == Choices.Custom;
            var env = new Dictionary<string, string>(StringComparer.Ordinal)
            {
                // The package's engine is already built: the start must not try to build it.
                ["BB_PREBUILT"] = "1",
                ["BB_DATA_DIR"] = Paths.DataDir,
                ["BB_CONFIG"] = Paths.IniPath,
                ["BB_GAME_DIR"] = GameDir(s),
                ["BB_USER_DIR"] = UserDir(s),
                ["BB_MODS_DIR"] = ModsDir(s),
                ["BB_MODS_CONFIG"] = Path.Combine(Paths.DataDir, "mods.json"),
                ["BB_MODS_ENABLED"] = s.Bool("mods_enabled") ? "1" : "0",
                ["BB_PATCHES_DIR"] = PatchesDir(s),
                ["BB_PATCHES_CONFIG"] = Path.Combine(Paths.DataDir, "patches.json"),
                ["BB_LANGUAGE"] = s.Str("language") == "system" ? Choices.SystemGameLanguage() : s.Str("language"),
                ["BB_FPS"] = customFps ? "uncap" : fps,
                ["BB_FPS_LIMIT"] = customFps ? CustomFps(s).ToString(System.Globalization.CultureInfo.InvariantCulture) : fps == "uncap" ? "0" : fps,
                ["BB_VBLANK_HZ"] = fps switch { "90" => "90", "30" or "60" => "60", _ => "0" },
                ["PYTHONUNBUFFERED"] = "1",
            };
            // Add-on files and the Play page's switch work on their own: the files in the DLC folder are
            // always reported installed, and the switch only adds The Old Hunters (even without its files).
            // Playing without any DLC: clear the DLC folder (✕), which also stops it being found on its own.
            if (s.Bool("dlc_enabled")) env["BB_DLC"] = "1";
            if (DlcDir(s) is { Length: > 0 } dlc) env["BB_DLC_DIR"] = dlc;
            if (RegionPatchOnline is { } region) env["BB_REGION_PATCH_ONLINE"] = region;
            if (ResolutionPatchChoice is { } resolution) env["BB_RESOLUTION_PATCH"] = resolution;
            // Settings › Performance: empty is the engine's own choice (left unset).
            if (s.Str("draw_pipe") is "0" or "1") env["BB_DRAW_PIPE"] = s.Str("draw_pipe");
            if (s.Str("readbacks") is "0" or "2") env["BB_READBACKS"] = s.Str("readbacks");
            if (s.Bool("frame_stats")) env["BB_FRAME_STATS"] = "1";
            if (s.Bool("fsr_profile")) env["BB_FSR4_PROFILE"] = "1";
            if (s.Bool("audio_stats")) env["BB_AUDIO_STATS"] = "1";
            if (s.Bool("load_profile")) env["BB_SAMPLE_THREADS"] = "load";
            if (s.Bool("fsr4_balanced")) env["BB_FSR4_MODEL"] = "balanced";
            // Experimental engine features: on by default, each can be turned off.
            env["BB_PRECISE_PACING"] = s.Bool("exp_frame_pacing") ? "1" : "0";
            env["BB_IMAGE_WRITEBACK_GC"] = s.Bool("exp_vram_cleanup") ? "1" : "0";
            // Gamepads (SDL3 reads its hints from the environment): DualShock 3 through SDL's own
            // driver (with DsHidMini or Sony's sixaxis driver installed), and the community
            // mapping database for third-party pads when the package ships it.
            foreach (var (key, value) in SdlHints())
                env[key] = value;

            // Off: the engine's earlier behaviour; on: its default (left unset).
            if (!s.Bool("exp_thread_priority")) env["BB_GPU_THREAD_PRIORITY"] = "0";
            if (!s.Bool("exp_sleep_spin")) env["BB_SLEEP_SPIN_US"] = "600";
            if (!s.Bool("exp_async_pipelines")) env["BB_ASYNC_PIPELINES"] = "0";
            if (!s.Bool("exp_occlusion")) env["BB_OCCLUSION"] = "0";
            if (s.Bool("exp_sharp_ui")) env["BB_SHARP_UI"] = "1";
            if (!s.Bool("exp_fast_draws"))
            {
                env["BB_SUBMIT_END_TASKS"] = "0";
                env["BB_MEMO_REVALIDATE"] = "0";
                env["BB_SAMPLER_MEMO"] = "0";
                env["BB_DRAIN_SLEEP"] = "0";
                env["BB_FAULT_SKIP_TEXTURES"] = "0";
            }
            // Sound threads first (CPUs with many slower cores): off unless chosen.
            if (!s.Bool("audio_priority") || s.Bool("safe_mode_next")) env["BB_AUDIO_THREAD_PRIORITY"] = "0";
            // Sound output: DirectSound writes further ahead than WASAPI, so a late sound thread
            // doesn't leave a gap (SDL reads its driver and buffer size from the environment).
            var output = s.Bool("safe_mode_next") ? "" : s.Str("sound_output");
            if (output.StartsWith("directsound")) env["SDL_AUDIO_DRIVER"] = "directsound";
            if (output == "directsound_large") env["SDL_AUDIO_DEVICE_SAMPLE_FRAMES"] = "2048";
            if (s.Bool("mute_unfocused")) env["LANTERN_MUTE_UNFOCUSED"] = "1";
            if (s.Bool("exp_fast_loading")) env["BB_FAST_LOADING"] = "1";
            if (s.Bool("exp_hot_pages")) env["BB_HOT_PAGES"] = "2";
            // The PC memory model (the GPU reads the game's memory in place; the engine checks the
            // GPU first and keeps copying where it cannot) and the game's draw calls handed over
            // directly: on since 0.9.37 beta 4.
            if (s.Bool("exp_guest_in_place")) env["BB_GUEST_IN_PLACE"] = "1";
            if (s.Bool("exp_native_calls")) env["BB_NATIVE_CALLS"] = "1";
            if (s.Bool("exp_sfx_workaround")) env["BB_SFX_WORKAROUND"] = "1";
            if (s.Bool("exp_camera_easing")) env["BB_CAMERA_FIX"] = "1";
            if (s.Bool("borderless_fullscreen")) env["BB_EXCLUSIVE_FULLSCREEN"] = "0";
            if (!s.Bool("exp_compile_skip"))
            {
                env["BB_SKIP_UNCOMPILED"] = "0";
                env["BB_LATE_PIPELINE_BIND"] = "0";
                env["BB_PIPELINE_TAKE"] = "0";
            }
            if (s.Bool("section_stats")) env["BB_SECTIONS"] = "1";
            if (s.Str("overlay_keys") is "insert" or "off") env["BB_OVERLAY_KEYS"] = s.Str("overlay_keys");
            if (s.Bool("legacy_shaders")) env["BB_NATIVE_SHADERS"] = "0";
            if (s.Bool("shader_capture"))
            {
                env["BB_SHADER_CAPTURE"] = "1";
                env["BB_SHADER_CAPTURE_DIR"] = Path.Combine(Path.GetDirectoryName(GameRunner.SessionLog)!, "shaders");
            }
            if (s.Bool("safe_mode_next"))
            {
                // Safe mode (after a crash, one run): every experimental engine option and the mods off.
                env.Remove("BB_FAST_LOADING");
                env.Remove("BB_HOT_PAGES");
                env.Remove("BB_GUEST_IN_PLACE");
                env.Remove("BB_NATIVE_CALLS");
                env.Remove("BB_CAMERA_FIX");
                env["BB_PRECISE_PACING"] = "0";
                env["BB_IMAGE_WRITEBACK_GC"] = "0";
                env["BB_GPU_THREAD_PRIORITY"] = "0";
                env["BB_NATIVE_SHADERS"] = "0";
                foreach (var native in EngineSwitches.NativeSwitches)
                    env[native] = "0";
                env["BB_SLEEP_SPIN_US"] = "600";
                env["BB_ASYNC_PIPELINES"] = "0";
                env["BB_OCCLUSION"] = "0";
                env["BB_SUBMIT_END_TASKS"] = "0";
                env["BB_MEMO_REVALIDATE"] = "0";
                env["BB_SAMPLER_MEMO"] = "0";
                env["BB_DRAIN_SLEEP"] = "0";
                env["BB_FAULT_SKIP_TEXTURES"] = "0";
                env["BB_SKIP_UNCOMPILED"] = "0";
                env["BB_LATE_PIPELINE_BIND"] = "0";
                env["BB_PIPELINE_TAKE"] = "0";
                env["BB_MODS_ENABLED"] = "0";
            }
            var (vram, integrated) = GpuMemory();
            ApplyGcMarks(env, s.Bool("exp_vram_budget") && !s.Bool("safe_mode_next"), vram, integrated);
            // The Hunter's Dream account (scripts/online.py uses it in that pool only).
            foreach (var (variable, value) in ThdStart.Account(s.HuntersDreamToken, s.Str("hd_name"), s.HuntersDreamRefused))
                env[variable] = value;
            env["BB_ROOM_PASSWORD"] = s.SeamlessPassword;
            env["BB_ROOM_HOST_PASSWORD"] = s.SeamlessHostPassword;
            // The client version the online backend reports to the server.
            env["BB_CLIENT_VERSION"] = "shadPS4 Awakenchan/v0.20.0";

            // The Engine page's switches, only those changed from the engine's default; safe mode
            // starts without them, as without the other experimental options.
            if (!s.Bool("safe_mode_next"))
                foreach (var (variable, value) in EngineSwitches.ToPass(s))
                    env[variable] = value;
            else
            {
                ApplySafeMode(env);
                foreach (var (variable, value) in EngineSwitches.IniDefaults())
                    env[variable] = value;
            }

            // Extra variables last: they win over everything above.
            foreach (var (variable, value) in ExtraVariables(s))
                env[variable] = value;
            env["LANTERN_EXTRA_VARIABLES"] = string.Join(",", ExtraVariables(s).Select(e => e.Name).Distinct(StringComparer.Ordinal));
            WindowsMonitors.ApplyEnvironment(s.Str("display_device"), WindowsMonitors.All(), env);
            return env;
        }

        public static readonly string[] SafeModeOff =
            { "LANTERN_RING_CONSTANTS", "LANTERN_JOB_LOCK", "LANTERN_JOB_NODE_CACHE", "LANTERN_MAIN_JOBS_BARRIER",
              "LANTERN_RT_CAMERA_MAP", "LANTERN_RT_KEEP_PREVIOUS", "LANTERN_RT_NEW_BUDGET", "LANTERN_RT_POOL",
              "LANTERN_RT_EVICT_HOLD", "LANTERN_RT_RIGID", "LANTERN_RT_CUTOUT", "LANTERN_RT_CUTOUT_LAMPS",
              "LANTERN_RT_BOUNCE_MOTION", "LANTERN_RT_SETUP_WORKER", "LANTERN_RT_PERSISTENT_SCENE", "LANTERN_RT_GAME_LIGHTS" };

        public static readonly string[] SafeModeEffectsOff = { "BB_PATH_TRACING" };

        public static void ApplySafeMode(IDictionary<string, string> env)
        {
            foreach (var name in SafeModeOff.Concat(SafeModeEffectsOff))
                env[name] = "0";
        }

        public static bool ArmSafeMode(LauncherSettings s)
        {
            var before = s.Bool("safe_mode_next");
            s.Set("safe_mode_next", true);
            return before;
        }

        public static void DisarmSafeMode(LauncherSettings s, bool armedBefore)
        {
            if (!armedBefore) s.Set("safe_mode_next", false);
        }

        public static string? StartInSafeMode(LauncherSettings s, Func<string?> start, Action disarmed)
        {
            var armedBefore = ArmSafeMode(s);
            var started = false;
            try
            {
                var error = start();
                started = error == null;
                return error;
            }
            finally
            {
                if (!started)
                {
                    DisarmSafeMode(s, armedBefore);
                    disarmed();
                }
            }
        }

        /// <summary>Settings › Diagnostics › Extra variables: NAME=value pairs separated by spaces.</summary>
        public static IEnumerable<(string Name, string Value)> ExtraVariables(LauncherSettings s)
        {
            foreach (var item in s.Str("extra_env").Split(' ', StringSplitOptions.RemoveEmptyEntries))
            {
                var at = item.IndexOf('=');
                if (at > 0 && !IsTestSandbox(item[..at]))
                    yield return (item[..at], item[(at + 1)..]);
            }
        }

        public static bool SmallDiscreteGpu(long vramBytes, bool integrated) =>
            !integrated && vramBytes > 0 && vramBytes <= 8L << 30;

        public static void ApplyGcMarks(Dictionary<string, string> env, bool budgetOn, long vramBytes, bool integrated)
        {
            if (budgetOn) return;
            if (SmallDiscreteGpu(vramBytes, integrated)) env.Remove("BB_GC_PRESSURE_PERCENT");
            else env["BB_GC_PRESSURE_PERCENT"] = "0";
            env["BB_GC_PRESSURE_SECONDS"] = "0";
        }

        private static (long Vram, bool Integrated) GpuMemory()
        {
            try
            {
                var hw = Hardware.Detect();
                return (hw.VramBytes, hw.Integrated);
            }
            catch (Exception)
            {
                return (0, false);
            }
        }

        public static bool IsTestSandbox(string name) =>
            name.StartsWith("LANTERN_TEST_SANDBOX", StringComparison.OrdinalIgnoreCase);

        /// <summary>SDL3 hints for controllers, given to the game and used by the launcher's own SDL (SdlPad).</summary>
        public static IEnumerable<(string Key, string Value)> SdlHints()
        {
            yield return ("SDL_JOYSTICK_HIDAPI_PS3", "1");
            yield return ("SDL_JOYSTICK_HIDAPI_PS3_SIXAXIS_DRIVER", "1");
            var mappings = Path.Combine(Paths.EngineDir, "gamecontrollerdb.txt");
            if (File.Exists(mappings)) yield return ("SDL_GAMECONTROLLERCONFIG_FILE", mappings);
        }
    }
}
