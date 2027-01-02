// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <filesystem>
#include <chrono>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include "gpu/shim/bbport_settings.h"
#include "gpu/shim/input/menu_key.h"

static void SaveAndWait() {
    BbSettings::Save();
    if (!BbSettings::FlushSaves(std::chrono::seconds(10))) {
        std::fprintf(stderr, "settings-test: the save worker did not finish\n");
        std::abort();
    }
}

static std::string Read(const char* path) {
    std::ifstream file(path);
    std::stringstream text;
    text << file.rdbuf();
    return text.str();
}

static void SetEnv(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

static int TableMax(std::string_view wanted) {
    int found = -1;
#define X(name, env, kind, def, lo, hi, live, step, flags) \
    if (std::string_view(env) == wanted) found = hi;
#include "lantern_switches.inc"
#undef X
    return found;
}

static std::string TableDefault(std::string_view wanted) {
    std::string found;
#define X(name, env, kind, def, lo, hi, live, step, flags)     if (std::string_view(env) == wanted) found = def;
#include "lantern_switches.inc"
#undef X
    return found;
}

static void RtLiveSwitchDefaults() {
    const auto& s = BbSettings::Get();
    const std::pair<const char*, bool> rows[] = {
        {"LANTERN_RT_CAMERA_MAP", s.rt_camera_map},     {"LANTERN_RT_KEEP_PREVIOUS", s.rt_keep_previous},
        {"LANTERN_RT_EVICT_HOLD", s.rt_evict_hold},     {"LANTERN_RT_RIGID", s.rt_rigid},
        {"LANTERN_RT_BOUNCE_MOTION", s.rt_bounce_motion}, {"LANTERN_RT_GAME_LIGHTS", s.rt_game_lights},
        {"LANTERN_RT_REFLECTIONS", s.rt_reflections},   {"LANTERN_RT_REFLECTIONS_SUN", s.rt_reflections_sun},
    };
    for (const auto& [env, value] : rows) {
        assert(TableDefault(env) == (value ? "1" : "0"));
    }
    assert(TableDefault("LANTERN_RT_NEW_BUDGET") == std::to_string(BbSettings::RtNewBudgetUsDefault));
}

static void BackgroundFpsRange() {
    assert(TableMax("BB_BACKGROUND_FPS") == BbSettings::BackgroundFpsMax);
    for (const int choice : BbSettings::BackgroundFpsChoices) {
        assert(choice >= 0 && choice <= BbSettings::BackgroundFpsMax);
    }
    assert(BbSettings::BackgroundFrameLimit(500, false) == unsigned(BbSettings::BackgroundFpsMax));
    assert(BbSettings::BackgroundFrameLimit(-5, false) == 0);
    assert(BbSettings::BackgroundFpsMax == 240);
    SetEnv("BB_BACKGROUND_FPS", "120");
    BbSettings::Load();
    assert(BbSettings::Get().background_fps == 120);
    SetEnv("BB_BACKGROUND_FPS", "500");
    BbSettings::Load();
    assert(BbSettings::Get().background_fps == BbSettings::BackgroundFpsMax);
    SetEnv("BB_BACKGROUND_FPS", nullptr);
    BbSettings::Load();
}

static bool Has(const std::string& text, const char* line) {
    return text.find(std::string("\n") + line + "\n") != std::string::npos;
}

static void LiveEngineSwitches(const char* path) {
    auto& s = BbSettings::Get();
    const char* names[] = {"BB_ANISO", "BB_VOLUMETRIC_STEADY", "BB_POINT_FOG_STEADY", "BB_UPSCALER_NO_BLUR",
                           "BB_BACKGROUND_FPS", "BB_LOW_LATENCY", "BB_PRESENT_MODE", "LANTERN_RT_SCENE_MB",
                           "LANTERN_RT_SHADOW_RAYS", "LANTERN_RT_NEW_BUDGET"};
    for (const char* name : names) SetEnv(name, nullptr);
    { std::ofstream file(path); file << "# launcher\n"; }
    BbSettings::Load();
    assert(s.aniso == BbSettings::AnisoDefault && s.volumetric_steady && s.point_fog_steady);
    assert(s.upscaler_no_blur == 0 && s.background_fps == BbSettings::BackgroundFpsDefault && !s.low_latency);
    assert(s.present_mode == BbSettings::PresentMailbox);
    assert(s.rt_scene_mb == BbSettings::RtSceneMbDefault && s.rt_shadow_rays == 1 &&
           s.rt_new_budget_us == BbSettings::RtNewBudgetUsDefault);
    assert(!BbSettings::LowLatency() && BbSettings::SubmitsAhead(BbSettings::LowLatency()) == 2);

    s.aniso = 4;
    s.volumetric_steady = false;
    s.point_fog_steady = false;
    s.upscaler_no_blur = 1;
    s.background_fps = 15;
    s.low_latency = true;
    s.present_mode = BbSettings::PresentFifo;
    s.rt_scene_mb = 1024;
    s.rt_shadow_rays = 4;
    s.rt_new_budget_us = 0;
    assert(!BbSettings::AnisoForced(0) && BbSettings::AnisoForced(s.aniso));
    assert(!BbSettings::MotionBlurHeld(s.upscaler_no_blur, true, false));
    assert(BbSettings::MotionBlurHeld(s.upscaler_no_blur, true, true));
    assert(!BbSettings::MotionBlurHeld(s.upscaler_no_blur, false, true));
    assert(BbSettings::MotionBlurHeld(2, true, false));
    assert(BbSettings::BackgroundFrameLimit(s.background_fps, false) == 15);
    assert(BbSettings::BackgroundFrameLimit(s.background_fps, true) == 0);
    assert(BbSettings::LowLatency() && BbSettings::SubmitsAhead(BbSettings::LowLatency()) == 0);
    assert(std::string(BbSettings::PresentModeName(s.present_mode, "Mailbox")) == "Fifo");
    assert(std::string(BbSettings::PresentModeName(BbSettings::PresentLauncher, "Mailbox")) == "Mailbox");
    assert(BbSettings::RtSceneBytes(s.rt_scene_mb) == 1024ull << 20);
    assert(BbSettings::RtShadowRays(s.rt_shadow_rays) == 4 && BbSettings::RtShadowRays(0) == 1);
    assert(BbSettings::RtNewBudgetNs(s.rt_new_budget_us) == 0 && BbSettings::RtNewBudgetNs(250) == 250000);
    SaveAndWait();
    std::string saved = Read(path);
    for (const char* line : {"aniso=4", "volumetric_steady=0", "point_fog_steady=0", "upscaler_no_blur=1",
                             "background_fps=15", "low_latency=1", "present_mode=Fifo"}) {
        assert(Has(saved, line));
    }
    for (const char* key : {"\nrt_scene_mb=", "\nrt_shadow_rays=", "\nrt_new_budget_us="}) {
        assert(saved.find(key) == std::string::npos);
    }
    BbSettings::Load();
    assert(s.aniso == 4 && !s.volumetric_steady && !s.point_fog_steady && s.upscaler_no_blur == 1);
    assert(s.background_fps == 15 && s.low_latency && s.present_mode == BbSettings::PresentFifo);
    assert(s.rt_scene_mb == BbSettings::RtSceneMbDefault && s.rt_new_budget_us == BbSettings::RtNewBudgetUsDefault);

    SetEnv("BB_ANISO", "8");
    SetEnv("BB_BACKGROUND_FPS", "500");
    SetEnv("BB_PRESENT_MODE", "Immediate");
    BbSettings::Load();
    assert(s.aniso == 8 && s.background_fps == BbSettings::BackgroundFpsMax && s.present_mode == BbSettings::PresentImmediate);
    assert(s.low_latency && s.upscaler_no_blur == 1);
    s.low_latency = false;
    SaveAndWait();
    saved = Read(path);
    assert(Has(saved, "aniso=4") && Has(saved, "background_fps=15") && Has(saved, "present_mode=Fifo"));
    assert(Has(saved, "low_latency=0"));
    s.aniso = 2;
    SaveAndWait();
    assert(Has(Read(path), "aniso=2") && Has(Read(path), "background_fps=15"));
    s.aniso = 8;
    SaveAndWait();
    assert(Has(Read(path), "aniso=8"));

    { std::ofstream file(path); file << "# launcher\naniso=16\nbackground_fps=10\npresent_mode=FifoRelaxed\n"; }
    for (const char* name : names) SetEnv(name, nullptr);
    BbSettings::Load();
    assert(s.aniso == 16 && s.background_fps == 10 && s.present_mode == BbSettings::PresentFifoRelaxed);
    { std::ofstream file(path); file << "background_fps=500\naniso=99\npresent_mode=Sometimes\n"; }
    BbSettings::Load();
    assert(s.background_fps == BbSettings::BackgroundFpsMax && s.aniso == BbSettings::AnisoDefault &&
           s.present_mode == BbSettings::PresentMailbox);
    assert(TableMax("BB_ANISO") == BbSettings::AnisoDefault);
}

static void UpscaleBeforePostRestart(const char* path) {
    auto& s = BbSettings::Get();
    { std::ofstream file(path); file << "upscale_before_post=0\n"; }
    SetEnv("BB_RENDER_RES", nullptr);
    BbSettings::Load();
    s.upscale_before_post = true;
    assert(!BbSettings::ResolutionNeedsRestart());
    SetEnv("BB_RENDER_RES", "2560x1440");
    BbSettings::Load();
    assert(!s.upscale_before_post && !s.startup_upscale_before_post && !BbSettings::ResolutionNeedsRestart());
    s.upscale_before_post = true;
    assert(BbSettings::ResolutionNeedsRestart());
    s.upscale_before_post = false;
    assert(!BbSettings::ResolutionNeedsRestart());
    SetEnv("BB_RENDER_RES", nullptr);
}

static void RestartRowsNamed(const char* path) {
    auto& s = BbSettings::Get();
    { std::ofstream file(path); file << "upscaler=fsr3\nmenu_language=en\n"; }
    SetEnv("BB_RENDER_RES", nullptr);
    BbSettings::Load();
    assert(BbSettings::RestartRows(true) == 0 && BbSettings::RestartRowList(0).empty());
    s.model_lod = s.startup_model_lod + 1;
    const int ssao = 3;
    s.effects[ssao] = !s.startup_effects[ssao];
    const std::uint64_t rows = BbSettings::RestartRows(false);
    assert(rows == (BbSettings::RestartBit(BbSettings::RestartModelDetail) |
                    BbSettings::RestartBit(BbSettings::RestartEffectBit + ssao)));
    assert(BbSettings::RestartRowList(rows) == "Model detail, Ambient occlusion (SSAO)");
    s.optiscaler_compat = !s.startup_optiscaler.compat;
    assert(BbSettings::RestartRows(false) == rows);
    assert(BbSettings::RestartRows(true) == (rows | BbSettings::RestartBit(BbSettings::RestartOptiScaler)));
    s.optiscaler_compat = s.startup_optiscaler.compat;
    s.model_lod = s.startup_model_lod;
    s.effects[ssao] = s.startup_effects[ssao];
    assert(BbSettings::RestartRows(true) == 0);
}

static void VramBudgetAndCameraRows(const char* path) {
    auto& s = BbSettings::Get();
    { std::ofstream file(path); file << "upscaler=fsr3\nmenu_language=en\n"; }
    BbSettings::Load();
    assert(s.vram_budget && s.startup_vram_budget);
    assert(BbSettings::RestartRows(true) == 0);
    SaveAndWait();
    assert(Read(path).find("vram_budget=1\n") != std::string::npos);

    { std::ofstream file(path); file << "vram_budget=0\ncamera_controls=0\nmenu_language=en\n"; }
    BbSettings::Load();
    assert(!s.vram_budget && !s.startup_vram_budget && !s.camera_controls && !s.startup_camera_controls);
    s.vram_budget = true;
    assert(BbSettings::RestartRows(true) == BbSettings::RestartBit(BbSettings::RestartVramBudget));
    assert(BbSettings::RestartRowList(BbSettings::RestartRows(true)) == "Use more VRAM for textures");
    s.camera_controls = true;
    const std::uint64_t both = BbSettings::RestartRows(true);
    assert(both == (BbSettings::RestartBit(BbSettings::RestartVramBudget) | BbSettings::RestartBit(BbSettings::RestartCameraTuning)));
    assert(BbSettings::RestartRowList(both) == "Use more VRAM for textures, Camera tuning");
    SaveAndWait();
    const std::string saved = Read(path);
    assert(saved.find("vram_budget=1\n") != std::string::npos && saved.find("vram_budget=0") == std::string::npos);
    assert(saved.find("camera_controls=1\n") != std::string::npos);
    BbSettings::Load();
    assert(s.vram_budget && s.startup_vram_budget && s.camera_controls && s.startup_camera_controls);
    assert(BbSettings::RestartRows(true) == 0);

    { std::ofstream file(path); file << "graphics_shadow_resolution=0\ngraphics_local_shadow_resolution=0\ngraphics_motion_blur_quality=0\n"; }
    BbSettings::Load();
    s.graphics_shadow_resolution = 2;
    s.graphics_local_shadow_resolution = 1;
    s.graphics_motion_blur_quality = 1;
    assert(BbSettings::RestartRows(true) == (BbSettings::RestartBit(BbSettings::RestartSunShadowResolution) |
                                             BbSettings::RestartBit(BbSettings::RestartLampShadowResolution) |
                                             BbSettings::RestartBit(BbSettings::RestartMotionBlurQuality)));
    SaveAndWait();
    const std::string levels = Read(path);
    assert(levels.find("graphics_shadow_resolution=2\n") != std::string::npos &&
           levels.find("graphics_local_shadow_resolution=1\n") != std::string::npos &&
           levels.find("graphics_motion_blur_quality=1\n") != std::string::npos);
    s.graphics_shadow_resolution = 0;
    s.graphics_local_shadow_resolution = 0;
    s.graphics_motion_blur_quality = 0;
    s.camera_controls = false;
    s.startup_camera_controls = false;
}

static void PathQualitySettings(const char* path) {
    auto& s = BbSettings::Get();
    SetEnv("LANTERN_RT_PATH_QUALITY", nullptr);
    assert(TableDefault("LANTERN_RT_PATH_QUALITY") == std::to_string(BbSettings::PathQualityFast));
    assert(TableMax("LANTERN_RT_PATH_QUALITY") == BbSettings::PathQualityMax);
    { std::ofstream file(path); file << "# launcher\nrt_path_quality=1\n"; }
    BbSettings::Load();
    assert(s.rt_path_quality == BbSettings::PathQualityHigh);
    s.rt_path_quality = BbSettings::PathQualityFast;
    SaveAndWait();
    assert(Has(Read(path), "rt_path_quality=0"));
    { std::ofstream file(path); file << "# launcher\nrt_path_quality=7\n"; }
    BbSettings::Load();
    assert(s.rt_path_quality == BbSettings::PathQualityMax);
    SetEnv("LANTERN_RT_PATH_QUALITY", "1");
    BbSettings::Load();
    assert(s.rt_path_quality == BbSettings::PathQualityHigh);
    SetEnv("LANTERN_RT_PATH_QUALITY", nullptr);
    BbSettings::Load();
    assert(BbSettings::PathQuality(-3) == BbSettings::PathQualityFast && BbSettings::PathQuality(9) == BbSettings::PathQualityMax);
    s.rt_path_quality = BbSettings::PathQualityFast;
}

static void RtReflectionsSettings(const char* path) {
    auto& s = BbSettings::Get();
    SetEnv("LANTERN_RT_REFLECTIONS", nullptr);
    SetEnv("LANTERN_RT_REFLECTIONS_SUN", nullptr);
    { std::ofstream file(path); file << "# launcher\nrt_reflections=0\nrt_reflections_sun=1\n"; }
    BbSettings::Load();
    assert(!s.rt_reflections && s.rt_reflections_sun && !s.startup_rt_reflections);
    s.rt_reflections = true;
    SaveAndWait();
    assert(Has(Read(path), "rt_reflections=1") && Has(Read(path), "rt_reflections_sun=1"));
    SetEnv("LANTERN_RT_REFLECTIONS", "0");
    BbSettings::Load();
    assert(!s.rt_reflections && !s.startup_rt_reflections);
    s.rt_reflections_sun = false;
    SaveAndWait();
    assert(Has(Read(path), "rt_reflections=1") && Has(Read(path), "rt_reflections_sun=0"));
    SetEnv("LANTERN_RT_REFLECTIONS", nullptr);

    s.reflection_pass_at_start = false;
    s.startup_rt_reflections = false;
    s.rt_reflections = true;
    s.effects[BbSettings::EffectRayTracing] = true;
    const auto bit = BbSettings::RestartBit(BbSettings::RestartRtReflections);
    assert(BbSettings::RestartRows(false) & bit);
    assert(BbSettings::RestartRowList(bit) == "Ray traced reflections");
    s.reflection_pass_at_start = true;
    assert(!(BbSettings::RestartRows(false) & bit));
    s.reflection_pass_at_start = false;
    s.rt_reflections = false;
    assert(!(BbSettings::RestartRows(false) & bit));
    s.rt_reflections = true;
    s.startup_rt_reflections = true;
    s.startup_effects[BbSettings::EffectRayTracing] = true;
    assert(!(BbSettings::RestartRows(false) & bit));
    s.startup_effects[BbSettings::EffectRayTracing] = false;
    s.effects[BbSettings::EffectRayTracing] = false;
    assert(!(BbSettings::RestartRows(false) & bit));
    assert(BbSettings::RtReflectionsNeedRestart(true, true, false, false));
    assert(!BbSettings::RtReflectionsNeedRestart(true, true, true, false));
    assert(!BbSettings::RtReflectionsNeedRestart(true, true, false, true));
    assert(!BbSettings::RtReflectionsNeedRestart(false, true, false, false));
    assert(!BbSettings::RtReflectionsNeedRestart(true, false, false, false));
}

static void RayEffectsLive() {
    using namespace BbSettings;
    for (const int e : {EffectRayTracing, EffectPathTracing}) {
        assert(!EffectChangeNeedsRestart(e, true, false, RayAvailable));
        assert(!EffectChangeNeedsRestart(e, false, true, RayAvailable));
        assert(EffectChangeNeedsRestart(e, true, false, RayStartOnly));
        assert(!EffectChangeNeedsRestart(e, false, true, RayStartOnly));
        assert(!EffectChangeNeedsRestart(e, true, true, RayStartOnly));
        assert(!EffectChangeNeedsRestart(e, true, false, RayNoQuery));
        assert(!EffectChangeNeedsRestart(e, true, false, RayNoCamera));
    }
    assert(EffectChangeNeedsRestart(EffectGtao, true, false, RayAvailable));
    assert(!EffectChangeNeedsRestart(EffectContactShadows, true, false, RayStartOnly));
    auto& s = Get();
    const bool was = s.effects[EffectRayTracing];
    s.effects[EffectRayTracing] = !s.startup_effects[EffectRayTracing];
    s.ray_unavailable = RayAvailable;
    assert(!(RestartRows(false) & RestartBit(RestartEffectBit + EffectRayTracing)));
    if (s.effects[EffectRayTracing]) {
        s.ray_unavailable = RayStartOnly;
        assert(RestartRows(false) & RestartBit(RestartEffectBit + EffectRayTracing));
        assert(RestartRowList(RestartRows(false)).find("Ray traced lighting") != std::string::npos);
    }
    s.ray_unavailable = RayAvailable;
    s.effects[EffectRayTracing] = was;
}

static void MenuKeySettings(const char* path) {
    auto& s = BbSettings::Get();
    SetEnv("LANTERN_RT_REFLECTIONS", nullptr);
    { std::ofstream file(path); file << "# launcher\nmenu_key=F8\nrt_reflections=0\n"; }
    BbSettings::Load();
    assert(BbSettings::MenuKeyName() == "F8" && !s.rt_reflections);
    const std::uint32_t before = BbSettings::MenuKeySerial();
    BbSettings::SetMenuKeyName("  Keypad 5 \t");
    assert(BbSettings::MenuKeyName() == "Keypad 5" && BbSettings::MenuKeySerial() != before);
    const std::uint32_t same = BbSettings::MenuKeySerial();
    BbSettings::SetMenuKeyName("Keypad 5");
    assert(BbSettings::MenuKeySerial() == same);
    s.rt_reflections = true;
    SaveAndWait();
    assert(Has(Read(path), "menu_key=Keypad 5") && Has(Read(path), "rt_reflections=1"));
    BbSettings::Load();
    assert(BbSettings::MenuKeyName() == "Keypad 5" && s.rt_reflections);
    { std::ofstream file(path); file << "# launcher\nmenu_key = Home \n"; }
    BbSettings::Load();
    assert(BbSettings::MenuKeyName() == "Home");
    { std::ofstream file(path); file << "# launcher\nmenu_key=   \n"; }
    BbSettings::Load();
    assert(BbSettings::MenuKeyName() == "Insert");
    { std::ofstream file(path); file << "# launcher\nmenu_key=NotAKey\n"; }
    BbSettings::Load();
    assert(BbSettings::MenuKeyName() == "NotAKey");
    SaveAndWait();
    assert(Has(Read(path), "menu_key=NotAKey"));
    { std::ofstream file(path); file << "# launcher\nmenu_key=F8\n"; }
    BbSettings::Load();
    { std::ofstream file(path); file << "# launcher\nupscaler=fsr3\n"; }
    BbSettings::Load();
    assert(BbSettings::MenuKeyName() == "Insert");
    SaveAndWait();
    assert(Has(Read(path), "menu_key=Insert"));
    BbSettings::SetMenuKeyName(std::string(BbMenuKey::kNameMax + 1, 'x'));
    assert(BbSettings::MenuKeyName() == "Insert");
    { std::ofstream file(path); file << "# launcher\nmenu_key=F8\n"; }
    BbSettings::Load();
    BbSettings::SetMenuKeyName("Home");
    { std::ofstream file(path); file << "# launcher\nmenu_key=F8\nupscaler=fsr3\n"; }
    SaveAndWait();
    assert(Has(Read(path), "menu_key=Home"));

    const char* rows[] = {"Ray traced reflections (experimental)", "Needs Ray traced lighting or Path tracing on",
                          "In-game menu", "Menu key", "Press a key...", "Back to Insert",
                          "%s cannot be the menu key: %s.", "The saved key %s cannot open the menu (%s): Insert opens it.",
                          "not a key name", "a modifier key alone", "Esc closes menus", "this menu or the engine uses it",
                          "a game action is bound to it", "it is the push-to-talk key",
                          "Opens and closes this menu. Press the button, then the new key; Esc keeps the old one. The "
                          "launcher has the same setting. A key the game, this menu or the engine already uses is refused, "
                          "and Insert always works when the saved key cannot."};
    const auto language = s.menu_language.load();
    for (int l = int(BbSettings::MenuLanguage::Russian) + 1; l < BbSettings::MenuLanguageCount; ++l) {
        s.menu_language = BbSettings::MenuLanguage(l);
        for (const char* row : rows) {
            const char* shown = BbSettings::MenuText(row, row);
            assert(std::strcmp(shown, row) != 0);
            if (std::strstr(row, "Insert") && std::strcmp(row, "Back to Insert") != 0) {
                assert(std::strstr(shown, "Insert"));
            }
        }
        assert(std::strstr(BbSettings::MenuText("Bloodborne - Graphics  (Insert / L3+R3)###bbport_settings"), "Insert"));
    }
    s.menu_language = language;
}

static void ControllerRows(const char* path) {
    auto& s = BbSettings::Get();
    {
        std::ofstream file(path);
        file << "# launcher\npad_swap_sticks=1\npad_deadzone=80\npad_trackpad_left=camera\npad_trackpad_right=bogus\n"
                "pad_gyro_sensitivity=5\njump_key=1\n";
    }
    BbSettings::Load();
    assert(s.pad_swap_sticks && !s.pad_invert_look_x && !s.pad_invert_look_y && !s.pad_gyro_camera);
    assert(s.pad_deadzone == BbSettings::PadDeadzoneMax && s.pad_trackpad_sensitivity == 100);
    assert(s.pad_trackpad_left == BbSettings::TrackpadCamera && s.pad_trackpad_right == BbSettings::TrackpadAuto);
    assert(s.pad_gyro_sensitivity == BbSettings::PadSpeedMin && s.jump_key);
    assert(BbSettings::RestartRows(true) == 0);
    s.pad_trackpad_right = BbSettings::TrackpadOff;
    assert(BbSettings::RestartRows(true) == BbSettings::RestartBit(BbSettings::RestartController));
    s.jump_key = false;
    assert(BbSettings::RestartRows(true) == (BbSettings::RestartBit(BbSettings::RestartJumpKey) |
                                            BbSettings::RestartBit(BbSettings::RestartController)));
    assert(BbSettings::RestartRowList(BbSettings::RestartRows(true)) == "Jump on its own key, Controller");
    SaveAndWait();
    const std::string ini = Read(path);
    for (const char* line : {"pad_swap_sticks=1", "pad_invert_look_x=0", "pad_deadzone=50", "pad_trackpad_left=camera",
                             "pad_trackpad_right=off", "pad_trackpad_sensitivity=100", "pad_gyro_camera=0",
                             "pad_gyro_sensitivity=10", "jump_key=0"}) {
        assert(Has(ini, line));
    }
    BbSettings::Load();
    assert(s.pad_trackpad_right == BbSettings::TrackpadOff && !s.jump_key && BbSettings::RestartRows(true) == 0);
    s.pad_gyro_camera = true;
    assert(BbSettings::RestartRows(true) == BbSettings::RestartBit(BbSettings::RestartController));
    s.pad_gyro_camera = false;
    { std::ofstream file(path); file << "# launcher\n"; }
    BbSettings::Load();
    assert(!s.pad_swap_sticks && s.pad_deadzone == 0 && s.pad_trackpad_left == BbSettings::TrackpadAuto);
    assert(s.pad_gyro_sensitivity == 100 && !s.jump_key);
}

static void LauncherRows(const char* path) {
    auto& s = BbSettings::Get();
    const std::string json = std::string(path) + ".json";
    const std::string before =
        "{\n  \"ui_theme\": \"default\",\n  \"exp_occlusion\": false,\n  \"env:BB_GPU_ID\": \"1\",\n"
        "  \"nested\": {\"a\": [1, 2.5e3, \"x\\\"y\", null, true]},\n  \"env:BB_GAMEPAD\": \"Dual\\u0053ense\",\n"
        "  \"env:BB_PIPELINE_THREADS\": \"5\"\n}";
    { std::ofstream file(json, std::ios::binary); file << before; }
    { std::ofstream file(path); file << "ui_2k=1\ncamera_tuning=FPS++\nmenu_language=en\n"; }
    SetEnv("LANTERN_LAUNCHER_SETTINGS", json.c_str());
    SetEnv("BB_SHARP_UI", "1");
    SetEnv("BB_EXCLUSIVE_FULLSCREEN", nullptr);
    BbSettings::Load();
    assert(s.ui_4k && s.ui_2k && s.follow_camera_fps_plus);
    assert(BbSettings::EngineRowValue(BbSettings::EngineRowSharpUi) == "1");
    assert(BbSettings::EngineRowValue(BbSettings::EngineRowBorderless) == "0");
    assert(BbSettings::EngineRowFallback(BbSettings::EngineRows[BbSettings::EngineRowSharpUi]) == "1");
    assert(BbSettings::EngineRowFallback(BbSettings::EngineRows[BbSettings::EngineRowPageCount - 1]) ==
           BbSettings::EngineRows[BbSettings::EngineRowPageCount - 1].fallback);
    assert(BbSettings::LauncherSettingsKnown());
    const int occlusion = BbSettings::EngineRowIndex("exp_occlusion");
    const int gpu = BbSettings::EngineRowIndex("env:BB_GPU_ID");
    const int pad = BbSettings::EngineRowIndex("env:BB_GAMEPAD");
    const int threads = BbSettings::EngineRowIndex("env:BB_PIPELINE_THREADS");
    const int audio = BbSettings::EngineRowIndex("env:BB_AUDIO");
    assert(occlusion >= 0 && gpu >= 0 && pad >= 0 && threads >= 0 && audio >= 0);
    assert(BbSettings::EngineRowValue(occlusion) == "0");
    assert(BbSettings::EngineRowValue(BbSettings::EngineRowFastDraws) == "1");
    assert(BbSettings::EngineRowValue(gpu) == "1");
    assert(BbSettings::EngineRowValue(pad) == "DualSense");
    assert(BbSettings::EngineRowValue(threads).empty());
    assert(BbSettings::EngineRowValue(audio).empty());
    assert(BbSettings::RestartRows(true) == 0);
    assert(BbSettings::EnginePresetNow() == BbSettings::EnginePresetNew);

    s.ui_4k = false;
    BbSettings::SetEngineRowValue(occlusion, "1");
    BbSettings::SetEngineRowValue(gpu, "");
    BbSettings::SetEngineRowValue(audio, "none");
    BbSettings::SetEngineRowValue(threads, "7");
    BbSettings::SetEngineRowValue(occlusion, "");
    assert(BbSettings::EngineRowValue(occlusion) == "1" && BbSettings::EngineRowValue(threads).empty());
    assert(BbSettings::RestartRows(true) == (BbSettings::RestartBit(BbSettings::RestartUi4k) |
                                            BbSettings::RestartBit(BbSettings::RestartEngineSwitches)));
    assert(BbSettings::RestartRowList(BbSettings::RestartRows(true)) == "4K menus, Engine switches");
    SaveAndWait();
    const std::string after = Read(json.c_str());
    assert(after.find("\"exp_occlusion\": true") != std::string::npos);
    assert(after.find("\"env:BB_GPU_ID\": \"\"") != std::string::npos);
    assert(after.find(",\n  \"env:BB_AUDIO\": \"none\"\n}") != std::string::npos);
    assert(after.find("\"nested\": {\"a\": [1, 2.5e3, \"x\\\"y\", null, true]}") != std::string::npos);
    assert(after.find("\"ui_theme\": \"default\"") != std::string::npos);
    assert(Read((json + ".bak").c_str()) == before);
    const std::string ini = Read(path);
    assert(ini.find("ui_4k=0\n") != std::string::npos && ini.find("ui_2k=1\n") != std::string::npos);
    assert(ini.find("camera_tuning=") != std::string::npos);

    BbSettings::Load();
    assert(!s.ui_4k && BbSettings::EngineRowValue(occlusion) == "1" && BbSettings::EngineRowValue(audio) == "none");
    assert(BbSettings::EngineRowValue(gpu).empty() && BbSettings::RestartRows(true) == 0);
    BbSettings::SetEnginePreset(BbSettings::EnginePresetLegacy);
    assert(BbSettings::EnginePresetNow() == BbSettings::EnginePresetLegacy && !s.vram_budget);
    assert(BbSettings::RestartRows(true) == (BbSettings::RestartBit(BbSettings::RestartVramBudget) |
                                            BbSettings::RestartBit(BbSettings::RestartEngineSwitches)));
    BbSettings::SetEnginePreset(BbSettings::EnginePresetNew);
    assert(BbSettings::RestartRows(true) == 0);
    BbSettings::SetEngineRowValue(BbSettings::EngineRowBorderless, "1");
    assert(BbSettings::RestartRows(true) == BbSettings::RestartBit(BbSettings::RestartBorderless));
    BbSettings::SetEngineRowValue(BbSettings::EngineRowSharpUi, "0");
    assert(BbSettings::RestartRows(true) == (BbSettings::RestartBit(BbSettings::RestartSharpUi) |
                                            BbSettings::RestartBit(BbSettings::RestartBorderless)));
    assert(BbSettings::RestartRowList(BbSettings::RestartRows(true)) == "Sharp UI, Borderless fullscreen");
    SaveAndWait();
    const std::string window = Read(json.c_str());
    assert(window.find("\"borderless_fullscreen\": true") != std::string::npos);
    assert(window.find("\"exp_sharp_ui\": false") != std::string::npos);
    SetEnv("BB_SHARP_UI", nullptr);
    BbSettings::Load();
    assert(BbSettings::EngineRowValue(BbSettings::EngineRowBorderless) == "1");
    assert(BbSettings::EngineRowValue(BbSettings::EngineRowSharpUi) == "0" && BbSettings::RestartRows(true) == 0);

    std::filesystem::remove(json);
    BbSettings::SetEngineRowValue(occlusion, "0");
    assert(BbSettings::SaveLauncherValues() == BbSettings::LauncherSave::Done);
    assert(!std::filesystem::exists(json) && BbSettings::LauncherSaveFailed());
    s.widescreen = false;
    assert(BbSettings::RestartRows(true) == BbSettings::RestartBit(BbSettings::RestartEngineSwitches));
    s.widescreen = s.startup_widescreen;

    { std::ofstream file(json, std::ios::binary); file << "{\"exp_occlusion\": tru"; }
    BbSettings::Load();
    assert(!BbSettings::LauncherSettingsKnown());
    BbSettings::SetEngineRowValue(occlusion, "0");
    assert(BbSettings::EngineRowValue(occlusion) == "0");
    assert(BbSettings::SaveLauncherValues() == BbSettings::LauncherSave::Done);
    assert(Read(json.c_str()) == "{\"exp_occlusion\": tru");
    assert(BbSettings::RestartRows(true) == 0);

    const BbSettings::EngineRow& audio_row = BbSettings::EngineRows[audio];
    assert(BbSettings::EngineRowRead(audio_row, "\"bogus\"", true).empty());
    assert(BbSettings::EngineRowRead(audio_row, "\"none\"", true) == "none");
    assert(BbSettings::EngineRowRead(BbSettings::EngineRows[occlusion], "true", true) == "1");
    assert(BbSettings::EngineRowRead(BbSettings::EngineRows[occlusion], "\"true\"", true) == "0");

    SetEnv("LANTERN_LAUNCHER_SETTINGS", nullptr);
    BbSettings::Load();
    assert(!BbSettings::LauncherSettingsKnown());
    std::filesystem::remove(json);
    std::filesystem::remove(json + ".bak");
    std::filesystem::remove(json + ".lock");
}

int main() {
    const auto temporary = std::filesystem::temp_directory_path() /
        ("bbport-settings-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const std::string filename = temporary.string();
    const char* path = filename.c_str();
    const char ini[] = "# launcher\nupscaler=fsr3\nkey.cross=X, Space\npad.circle=a\nshow_fps=0\n"
                       "fullscreen_hint=1\n";
    { std::ofstream file(path); file << ini; assert(file.good()); }
#ifdef _WIN32
    _putenv_s("BB_CONFIG", path);
#else
    setenv("BB_CONFIG", path, 1);
#endif

    BbSettings::Load();
    auto& s = BbSettings::Get();
    assert(s.upscaler == BbSettings::UpscalerFsr3 && !s.show_fps && s.menu_x < 0.0f);
    assert(s.graphics_ao_quality == 0 && s.startup_ao_quality == 0);
    assert(!s.show_fps_clock);
    s.show_fps_clock = true;
    s.graphics_ao_quality = 1;
    assert(s.startup_ao_quality == 0);
    s.show_fps = true;
    s.upscaler = BbSettings::UpscalerFsr411;
    s.menu_x = 0.625f;
    s.menu_y = 0.125f;
    s.fullscreen = true;
    SaveAndWait();

    const std::string saved = Read(path);
    assert(saved.find("# launcher\nupscaler=fsr411\nkey.cross=X, Space\npad.circle=a\nshow_fps=1\n"
                      "fullscreen_hint=1\n") == 0);
    assert(saved.find("menu_pos=0.6250,0.1250\n") != std::string::npos);
    assert(saved.find("upscaler=fsr3") == std::string::npos);
    assert(saved.find("fullscreen=1\n") != std::string::npos);
    assert(saved.find("graphics_ao_quality=1\n") != std::string::npos);
    assert(saved.find("show_fps_clock=1\n") != std::string::npos);

    s.show_fps_clock = false;
    s.menu_x = -1.0f;
    s.menu_y = -1.0f;
    BbSettings::Load();
    assert(s.menu_x == 0.625f && s.menu_y == 0.125f && s.upscaler == BbSettings::UpscalerFsr411);
    assert(s.show_fps_clock);
    assert(s.graphics_ao_quality == 1 && s.startup_ao_quality == 1);
    s.graphics_ao_quality = 0;
    assert(s.startup_ao_quality == 1);
    s.graphics_ao_quality = 1;
    s.upscaler = BbSettings::UpscalerDlss;
    SaveAndWait();
    assert(Read(path).find("upscaler=dlss\n") != std::string::npos);
    assert(Read(path).find("key.cross=X, Space\n") != std::string::npos);
    BbSettings::ConfigureUpscalerSupport(false, false, false);
    assert(s.upscaler == BbSettings::UpscalerFsr3 && !s.dlss_supported);
    s.upscaler = BbSettings::UpscalerDlss;
    BbSettings::ConfigureUpscalerSupport(false, false, true);
    assert(s.upscaler == BbSettings::UpscalerDlss && s.dlss_supported);
    s.upscaler = BbSettings::UpscalerXess;
    SaveAndWait();
    assert(Read(path).find("upscaler=xess\n") != std::string::npos);
    s.upscaler = BbSettings::UpscalerOff;
    BbSettings::Load();
    assert(s.upscaler == BbSettings::UpscalerXess);
    BbSettings::ConfigureUpscalerSupport(false, false, false);
    assert(s.upscaler == BbSettings::UpscalerFsr3 && !s.xess_supported);
    s.upscaler = BbSettings::UpscalerXess;
    BbSettings::ConfigureUpscalerSupport(false, false, false, false, false, true);
    assert(s.upscaler == BbSettings::UpscalerXess && s.xess_supported);
    s.upscaler = BbSettings::UpscalerFsr411;
    BbSettings::ConfigureUpscalerSupport(true, false, false);
    assert(s.upscaler == BbSettings::UpscalerFsr4);
    s.upscaler = BbSettings::UpscalerFsr411;
    BbSettings::ConfigureUpscalerSupport(false, false, false);
    assert(s.upscaler == BbSettings::UpscalerFsr3);
    s.camera_controls = true;
    s.camera_fov_scale = 1.25f;
    s.camera_distance_scale = 0.80f;
    s.camera_height_scale = 1.10f;
    SaveAndWait();
    s.camera_controls = false;
    s.camera_fov_scale = s.camera_distance_scale = s.camera_height_scale = 1.0f;
    BbSettings::Load();
    assert(s.camera_controls && s.camera_fov_scale == 1.25f);
    assert(s.camera_distance_scale == 0.80f && s.camera_height_scale == 1.10f);
    s.change_appearance=true;s.rebirth=true;s.graphics_controls=true;
    s.graphics_bloom=0.7f;s.graphics_shadow_scale=1.4f;
    assert(s.graphics_point_fog_glow_size == 0.08f);
    s.graphics_point_fog_glow_size = 0.15f;
    SaveAndWait();
    assert(Read(path).find("graphics_point_fog_glow_size=0.150\n") != std::string::npos);
    s.rebirth=false;s.graphics_bloom=1.0f;s.graphics_point_fog_glow_size=0.08f;
    BbSettings::Load();
    assert(s.change_appearance && s.rebirth && s.graphics_controls && s.graphics_bloom==0.7f && s.graphics_shadow_scale==1.4f);
    assert(s.graphics_point_fog_glow_size == 0.15f);
    for (const auto& [input, expected] :
         {std::pair{"0", 0}, {"1", 1}, {"-1", 0}, {"2", 0}, {"nan", 0}, {"1bad", 0}}) {
        { std::ofstream file(path); file << "graphics_ao_quality=" << input << "\n"; }
        BbSettings::Load();
        assert(s.graphics_ao_quality == expected && s.startup_ao_quality == expected);
        SaveAndWait();
        assert(Read(path).find("graphics_ao_quality=" + std::to_string(expected) + "\n") !=
               std::string::npos);
    }
    for (int e = BbSettings::EffectFirstLighting; e < BbSettings::EffectCount; ++e) {
        assert(!BbSettings::Effects[e].default_on);
    }
    { std::ofstream file(path); file << "effect_gi=1\ngraphics_gi_strength=99\ngraphics_ssr_intensity=-1\ngraphics_volumetric_intensity=nan\ngraphics_point_fog_glow_size=9\ngraphics_shadow_resolution=9\ngraphics_motion_blur_quality=1\n"; }
    BbSettings::Load();
    assert(s.effects[BbSettings::EffectGi] && s.graphics_gi_strength == 12.0f && s.graphics_ssr_intensity == 0.0f);
    assert(s.graphics_volumetric_intensity == 1.0f && s.graphics_shadow_resolution == 2);
    assert(s.graphics_point_fog_glow_size == 0.20f);
    assert(s.startup_motion_blur_quality == 1 && s.startup_effects[BbSettings::EffectGi]);
    SaveAndWait();
    BbSettings::Load();
    assert(s.effects[BbSettings::EffectGi] && s.graphics_gi_strength == 12.0f && s.graphics_shadow_resolution == 2);
    s.graphics_point_fog_falloff = BbSettings::PointFogFalloffClassic;
    s.graphics_point_fog_glow_size = BbSettings::PointFogGlowSizeDefault;
    { std::ofstream file(path); file << "graphics_bloom=1.00\n"; }
    BbSettings::Load();
    assert(s.graphics_point_fog_falloff == BbSettings::PointFogFalloffClassic);
    SaveAndWait();
    assert(Read(path).find("graphics_point_fog_falloff=0\n") != std::string::npos);
    assert(Read(path).find("graphics_point_fog_glow_size=0.080\n") != std::string::npos);
    s.graphics_point_fog_falloff = BbSettings::PointFogFalloffInverseSquare;
    s.graphics_point_fog_glow_size = 0.12f;
    SaveAndWait();
    assert(Read(path).find("graphics_point_fog_falloff=1\n") != std::string::npos);
    assert(Read(path).find("graphics_point_fog_glow_size=0.120\n") != std::string::npos);
    s.graphics_point_fog_falloff = BbSettings::PointFogFalloffClassic;
    s.graphics_point_fog_glow_size = BbSettings::PointFogGlowSizeDefault;
    BbSettings::Load();
    assert(s.graphics_point_fog_falloff == BbSettings::PointFogFalloffInverseSquare);
    assert(s.graphics_point_fog_glow_size == 0.12f);
    s.graphics_point_fog_falloff = BbSettings::PointFogFalloffClassic;
    SaveAndWait();
    s.graphics_point_fog_falloff = BbSettings::PointFogFalloffInverseSquare;
    BbSettings::Load();
    assert(s.graphics_point_fog_falloff == BbSettings::PointFogFalloffClassic);
    for (const char* input : {"2", "-1", "nan", "1bad", ""}) {
        s.graphics_point_fog_falloff = BbSettings::PointFogFalloffInverseSquare;
        { std::ofstream file(path); file << "graphics_point_fog_falloff=" << input << "\n"; }
        BbSettings::Load();
        assert(s.graphics_point_fog_falloff == BbSettings::PointFogFalloffClassic);
    }
    for (const auto& [input, expected] :
         {std::pair{"nan", 0.08f}, {"inf", 0.20f}, {"-inf", 0.03f}, {"-5", 0.03f}, {"0.1", 0.1f}}) {
        { std::ofstream file(path); file << "graphics_point_fog_glow_size=" << input << "\n"; }
        BbSettings::Load();
        assert(s.graphics_point_fog_glow_size == expected);
    }
    static_assert(BbSettings::PointFogGlowSize(1e30f) == BbSettings::PointFogGlowSizeMax);
    static_assert(BbSettings::PointFogGlowSize(-1e30f) == BbSettings::PointFogGlowSizeMin);
    static_assert(BbSettings::PointFogGlowSize(0.05f) == 0.05f);
    { std::ofstream file(path); file << "camera_fov_scale=nan\ncamera_distance_scale=-10\ncamera_height_scale=inf\n"; }
    BbSettings::Load();
    assert(s.camera_fov_scale == 1.0f && s.camera_distance_scale == 0.5f && s.camera_height_scale == 1.0f);
    { std::ofstream file(path); file << "menu_language=pt_BR\n"; }
    BbSettings::Load();
    assert(s.menu_language == BbSettings::MenuLanguage::PortugueseBrazil);
    assert(std::string(BbSettings::MenuText("Close", "Закрыть")) == "Fechar");
    assert(std::string(BbSettings::MenuText("Not in the tables", "x")) == "Not in the tables");
    SaveAndWait();
    assert(Read(path).find("menu_language=pt_BR\n") != std::string::npos);
    s.menu_language = BbSettings::MenuLanguage::Turkish;
    assert(std::string(BbSettings::MenuText("Close", "Закрыть")) == "Kapat");
    s.menu_language = BbSettings::MenuLanguage::Russian;
    assert(std::string(BbSettings::MenuText("Close", "Закрыть")) == "Закрыть");
    { std::ofstream file(path); file << "cheat_vials=infinite\ncheat_bullets=50\n"; }
    BbSettings::Load();
    assert(s.cheat_vials == BbSettings::CheatInfinite && s.cheat_bullets == 50);
    SaveAndWait();
    assert(Read(path).find("cheat_vials=infinite\n") != std::string::npos);
    assert(Read(path).find("cheat_bullets=50\n") != std::string::npos);
    { std::ofstream file(path); file << "cheat_vials=100\ncheat_bullets=lots\n"; }
    BbSettings::Load();
    assert(s.cheat_vials == BbSettings::CheatOff && s.cheat_bullets == BbSettings::CheatOff);
    SaveAndWait();
    assert(Read(path).find("cheat_vials=off\n") != std::string::npos);
    assert(Read(path).find("cheat_gun_range=off\n") != std::string::npos);
    assert(Read(path).find("cheat_echo_multiplier=1\n") != std::string::npos);
    assert(Read(path).find("cheat_stamina=0\n") != std::string::npos);
    {
        std::ofstream file(path);
        file << "cheat_stamina=1\ncheat_stealth=1\ncheat_gun_range=200\ncheat_keep_echoes=1\n"
                "cheat_echo_multiplier=5\ncheat_no_durability=1\ncheat_consumables=1\n";
    }
    BbSettings::Load();
    assert(s.cheat_stamina && s.cheat_stealth && s.cheat_keep_echoes && s.cheat_no_durability && s.cheat_consumables);
    assert(s.cheat_gun_range == 200 && s.cheat_echo_multiplier == 5);
    SaveAndWait();
    for (const char* line : {"cheat_stamina=1\n", "cheat_stealth=1\n", "cheat_gun_range=200\n", "cheat_keep_echoes=1\n",
                             "cheat_echo_multiplier=5\n", "cheat_no_durability=1\n", "cheat_consumables=1\n"}) {
        assert(Read(path).find(line) != std::string::npos);
    }
    {
        std::ofstream file(path);
        file << "cheat_stamina=0\ncheat_stealth=0\ncheat_gun_range=250\ncheat_keep_echoes=0\n"
                "cheat_echo_multiplier=3\ncheat_no_durability=0\ncheat_consumables=0\n";
    }
    BbSettings::Load();
    assert(!s.cheat_stamina && !s.cheat_stealth && !s.cheat_keep_echoes && !s.cheat_no_durability && !s.cheat_consumables);
    assert(s.cheat_gun_range == 0 && s.cheat_echo_multiplier == 1);
    { std::ofstream file(path); file << "cheat_gun_range=300\ncheat_echo_multiplier=10\n"; }
    BbSettings::Load();
    assert(s.cheat_gun_range == 300 && s.cheat_echo_multiplier == 10);
    { std::ofstream file(path); file << "cheat_gun_range=off\ncheat_echo_multiplier=x2\n"; }
    BbSettings::Load();
    assert(s.cheat_gun_range == 0 && s.cheat_echo_multiplier == 1);
    SaveAndWait();
    assert(Read(path).find("cheat_gun_range=off\n") != std::string::npos);
    assert(Read(path).find("cheat_echo_multiplier=1\n") != std::string::npos);
    assert(Read(path).find("hdr=0\n") != std::string::npos);
    assert(Read(path).find("hdr_paper_white=200\n") != std::string::npos);
    assert(Read(path).find("hdr_peak=1000\n") != std::string::npos);
    assert(Read(path).find("hdr_boost=0.25\n") != std::string::npos);
    assert(s.hdr_mode == BbSettings::HdrModeNative);
    assert(Read(path).find("hdr_mode=native\n") != std::string::npos);
    { std::ofstream file(path); file << "hdr=1\nhdr_paper_white=250\nhdr_peak=20000\nhdr_boost=0.75\n"
                                        "hdr_mode=expand\n"; }
    BbSettings::Load();
    assert(s.hdr && s.startup_hdr && s.hdr_paper_white == 250.0f && s.hdr_peak == 4000.0f &&
           s.hdr_boost == 0.75f && s.hdr_mode == BbSettings::HdrModeExpand);
    SaveAndWait();
    for (const char* line : {"hdr=1\n", "hdr_paper_white=250\n", "hdr_peak=4000\n", "hdr_boost=0.75\n",
                             "hdr_mode=expand\n"}) {
        assert(Read(path).find(line) != std::string::npos);
    }
    assert(Read(path).find("hdr_mode=native\n") == std::string::npos);
    { std::ofstream file(path); file << "hdr=0\nhdr_paper_white=10\nhdr_peak=nan\nhdr_boost=-1\n"
                                        "hdr_mode=bright\n"; }
    BbSettings::Load();
    assert(!s.hdr && !s.startup_hdr && s.hdr_paper_white == 10.0f && s.hdr_peak == 1000.0f &&
           s.hdr_boost == 0.0f && s.hdr_mode == BbSettings::HdrModeNative);
    { std::ofstream file(path); file << "hdr_mode=expand\n"; }
    BbSettings::Load();
    assert(s.hdr_mode == BbSettings::HdrModeExpand);
    { std::ofstream file(path); file << "hdr_mode=native\n"; }
    BbSettings::Load();
    assert(s.hdr_mode == BbSettings::HdrModeNative);
#ifdef _WIN32
    _putenv_s("BB_HDR", "1");
    _putenv_s("BB_HDR_PEAK", "600");
    _putenv_s("BB_HDR_MODE", "expand");
#else
    setenv("BB_HDR", "1", 1);
    setenv("BB_HDR_PEAK", "600", 1);
    setenv("BB_HDR_MODE", "expand", 1);
#endif
    BbSettings::Load();
    assert(s.hdr && s.startup_hdr && s.hdr_peak == 600.0f && s.hdr_paper_white == 10.0f &&
           s.hdr_mode == BbSettings::HdrModeExpand);
#ifdef _WIN32
    _putenv_s("BB_HDR", "");
    _putenv_s("BB_HDR_PEAK", "");
    _putenv_s("BB_HDR_MODE", "");
#else
    unsetenv("BB_HDR");
    unsetenv("BB_HDR_PEAK");
    unsetenv("BB_HDR_MODE");
#endif
    BbSettings::Load();
    assert(s.hdr_mode == BbSettings::HdrModeNative);
    assert(!s.hdr_peak_auto);
    { std::ofstream file(path); file << "hdr_peak=800\nhdr_peak_auto=1\n"; }
    BbSettings::Load();
    assert(s.hdr_peak_auto && s.hdr_peak == 800.0f);
    s.hdr_display_peak = 450.0f;
    assert(BbSettings::HdrPeakNits(s) == 450.0f);
    s.hdr_display_peak = 5.0f;
    assert(BbSettings::HdrPeakNits(s) == 800.0f);
    s.hdr_display_peak = 9000.0f;
    assert(BbSettings::HdrPeakNits(s) == BbSettings::HdrPeakMax);
    s.hdr_peak_auto = false;
    s.hdr_display_peak = 450.0f;
    assert(BbSettings::HdrPeakNits(s) == 800.0f);
    SaveAndWait();
    assert(Read(path).find("hdr_peak_auto=0\n") != std::string::npos);
    { std::ofstream file(path); file << "hdr_peak_auto=1\n"; }
    BbSettings::Load();
    assert(s.hdr_peak_auto);
    SaveAndWait();
    assert(Read(path).find("hdr_peak_auto=1\n") != std::string::npos);
    s.hdr_compare = true;
    SaveAndWait();
    assert(Read(path).find("hdr_compare") == std::string::npos);
    s.hdr_compare = false;
    s.hdr_display_peak = 0.0f;
    {
        std::ofstream file(path);
        file << "dlss_preset=e\ndlss_mip_bias=0\noptiscaler_compat=0\noptiscaler_sync_submit=1\n";
    }
    BbSettings::Load();
    assert(s.dlss_preset == BbSettings::DlssPresetAuto && !s.dlss_mip_bias && !s.optiscaler_compat &&
           s.optiscaler_sync_submit == BbSettings::OptiSubmitOn);
    assert(!s.startup_optiscaler.compat && s.startup_optiscaler.sync_submit == BbSettings::OptiSubmitOn);
    s.dlss_preset = BbSettings::DlssPresetDefault;
    s.optiscaler_compat = true;
    s.optiscaler_sync_submit = BbSettings::OptiSubmitAuto;
    SaveAndWait();
    {
        const std::string text = Read(path);
        assert(text.find("dlss_preset=default\n") != std::string::npos);
        assert(text.find("dlss_mip_bias=0\n") != std::string::npos);
        assert(text.find("optiscaler_compat=1\n") != std::string::npos);
        assert(text.find("optiscaler_sync_submit=auto\n") != std::string::npos);
    }
    assert(!s.startup_optiscaler.compat);
#ifdef _WIN32
    _putenv_s("BB_DLSS_PRESET", "K");
#else
    setenv("BB_DLSS_PRESET", "K", 1);
#endif
    BbSettings::Load();
    assert(s.dlss_preset == BbSettings::DlssPresetK && s.optiscaler_compat && s.startup_optiscaler.compat);
#ifdef _WIN32
    _putenv_s("BB_DLSS_PRESET", "");
#else
    unsetenv("BB_DLSS_PRESET");
#endif
    assert(BbSettings::DlssPresetFromText("m") == 13 && std::string(BbSettings::DlssPresetText(13)) == "m");
    assert(std::string(BbSettings::DlssPresetText(BbSettings::DlssPresetDefault)) == "default");
    assert(BbSettings::DlssPresetFromText("a") == BbSettings::DlssPresetK);
    assert(BbSettings::DlssPresetFromText("h") == BbSettings::DlssPresetK);
    assert(BbSettings::DlssPresetFromText("j") == 10 && BbSettings::DlssPresetFromText("f") == BbSettings::DlssPresetAuto);
    assert(BbSettings::DlssPresetFromText("E") == BbSettings::DlssPresetAuto);
    assert(BbSettings::DlssPresetFromText("l") == BbSettings::DlssPresetL);
    {
        std::ofstream file(path);
        file << "frame_gen=dlss\nframe_gen_frames=9\nreflex=boost\npreset=5\nrender_scale=1.3\n"
                "mip_bias=-5\ndlss_auto_exposure=1\n";
    }
    BbSettings::Load();
    assert(s.frame_gen == BbSettings::FrameGenDlss && s.startup_frame_gen == BbSettings::FrameGenDlss);
    assert(s.frame_gen_frames == BbSettings::FrameGenFramesMax && s.reflex == BbSettings::ReflexBoost);
    assert(s.preset == BbSettings::PresetCustom && s.render_scale == 1.3f && s.dlss_auto_exposure);
    assert(s.mip_bias == BbSettings::MipBiasMin);
    assert(BbSettings::PresetScale(BbSettings::PresetCustom) == 1.3f);
    assert(BbSettings::ModelPreset(BbSettings::PresetCustom) == BbSettings::Quality);
    assert(BbSettings::ModelPreset(BbSettings::Performance) == BbSettings::Performance);
    s.render_scale = 1.1f;
    assert(BbSettings::ModelPreset(BbSettings::PresetCustom) == BbSettings::NativeAA);
    SaveAndWait();
    {
        const std::string text = Read(path);
        assert(text.find("frame_gen=dlss\n") != std::string::npos);
        assert(text.find("frame_gen_frames=5\n") != std::string::npos);
        assert(text.find("reflex=boost\n") != std::string::npos);
        assert(text.find("render_scale=1.10\n") != std::string::npos);
        assert(text.find("mip_bias=-2.00\n") != std::string::npos);
        assert(text.find("dlss_auto_exposure=1\n") != std::string::npos);
    }
    { std::ofstream file(path); file << "frame_gen=fsr3\nreflex=sometimes\nrender_scale=9\n"; }
    BbSettings::Load();
    assert(s.frame_gen == BbSettings::FrameGenFsr3 && s.reflex == BbSettings::ReflexOn &&
           s.render_scale == BbSettings::RenderScaleMax);
    { std::ofstream file(path); file << "frame_gen=fsr\n"; }
    BbSettings::Load();
    assert(s.frame_gen == BbSettings::FrameGenFsr && s.startup_frame_gen == BbSettings::FrameGenFsr);
    SaveAndWait();
    assert(Read(path).find("frame_gen=fsr\n") != std::string::npos);
    s.fsr_fg_running = false;
    s.fsr_fg_problem = "amd_fidelityfx_framegeneration_vk.dll or the FSR SDK loader is missing from fsr_sdk";
    s.frame_gen_active = false;
    s.sharpen = !s.sharpen.load();
    SaveAndWait();
    assert(Read(path).find("frame_gen=fsr\n") != std::string::npos);
    BbSettings::Load();
    assert(s.frame_gen == BbSettings::FrameGenFsr && s.startup_frame_gen == BbSettings::FrameGenFsr);
    s.fsr_fg_problem = nullptr;
    assert(!BbSettings::FrameGenNeedsRestart(BbSettings::FrameGenFsr, BbSettings::FrameGenFsr, false));
    assert(!BbSettings::FrameGenNeedsRestart(BbSettings::FrameGenFsr3, BbSettings::FrameGenFsr, false));
    assert(BbSettings::FrameGenNeedsRestart(BbSettings::FrameGenFsr, BbSettings::FrameGenOff, false));
    assert(BbSettings::FrameGenNeedsRestart(BbSettings::FrameGenFsr, BbSettings::FrameGenFsr3, false));
    assert(BbSettings::FrameGenNeedsRestart(BbSettings::FrameGenDlss, BbSettings::FrameGenOff, false));
    assert(!BbSettings::FrameGenNeedsRestart(BbSettings::FrameGenOff, BbSettings::FrameGenDlss, false));
    assert(!BbSettings::FrameGenNeedsRestart(BbSettings::FrameGenFsr3, BbSettings::FrameGenOff, false));
    assert(!BbSettings::FrameGenNeedsRestart(BbSettings::FrameGenFsr, BbSettings::FrameGenFsr, true));
    assert(BbSettings::FrameGenNeedsRestart(BbSettings::FrameGenOff, BbSettings::FrameGenFsr, true));
    assert(BbSettings::FrameGenNeedsRestart(BbSettings::FrameGenFsr3, BbSettings::FrameGenFsr, true));
    { std::ofstream file(path); file << "frame_gen=fsr4\n"; }
    BbSettings::Load();
    assert(s.frame_gen == BbSettings::FrameGenOff);
    LiveEngineSwitches(path);
    BackgroundFpsRange();
    RtLiveSwitchDefaults();
    assert(BbSettings::NoBlurAfterToggle(2, true, 2) == 2 && BbSettings::NoBlurAfterToggle(2, false, 2) == 0);
    assert(BbSettings::NoBlurAfterToggle(0, true, 2) == 2 && BbSettings::NoBlurAfterToggle(0, true, 0) == 1);
    assert(!BbSettings::HdrNeedsRestart(true, false, false) && !BbSettings::HdrNeedsRestart(false, true, false));
    assert(BbSettings::HdrNeedsRestart(true, false, true) && BbSettings::HdrNeedsRestart(false, true, true));
    assert(!BbSettings::HdrNeedsRestart(true, true, true) && !BbSettings::HdrNeedsRestart(false, false, true));
    UpscaleBeforePostRestart(path);
    RestartRowsNamed(path);
    VramBudgetAndCameraRows(path);
    RtReflectionsSettings(path);
    MenuKeySettings(path);
    PathQualitySettings(path);
    ControllerRows(path);
    LauncherRows(path);
    RayEffectsLive();
    std::filesystem::remove(temporary);
    std::puts("PASS: settings save keeps other keys, menu position, live engine switches, menu key");
}
