// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>

namespace BbSettings {

enum Upscaler : int { UpscalerOff = 0, UpscalerFsr3 = 1, UpscalerFsr4 = 2, UpscalerFsr411 = 3,
                      UpscalerTaa = 4, UpscalerDlss = 5, UpscalerFsr = 6, UpscalerXess = 7,
                      UpscalerCount };
inline bool IsFsr4(int upscaler) {
    return upscaler == UpscalerFsr4 || upscaler == UpscalerFsr411 || upscaler == UpscalerFsr;
}
inline bool IsFrameUpscaler(int upscaler) {
    return IsFsr4(upscaler) || upscaler == UpscalerDlss || upscaler == UpscalerXess;
}
enum FrameGen : int { FrameGenOff = 0, FrameGenFsr3 = 1, FrameGenDlss = 2, FrameGenFsr = 3, FrameGenCount };
inline constexpr const char* FrameGenNames[] = {"off", "fsr3", "dlss", "fsr"};
static_assert(sizeof(FrameGenNames) / sizeof(FrameGenNames[0]) == FrameGenCount);
inline constexpr int FrameGenFramesMax = 5;
inline bool FrameGenNeedsRestart(int chosen, int startup, bool fsr_running) {
    if (fsr_running) {
        return chosen != FrameGenFsr;
    }
    return (chosen == FrameGenFsr || chosen == FrameGenDlss) && chosen != startup;
}
enum Reflex : int { ReflexOff = 0, ReflexOn = 1, ReflexBoost = 2, ReflexCount };
inline constexpr const char* ReflexNames[] = {"off", "on", "boost"};
static_assert(sizeof(ReflexNames) / sizeof(ReflexNames[0]) == ReflexCount);
enum Preset : int { NativeAA = 0, Quality, Balanced, Performance, UltraPerformance, PresetCustom, PresetCount };
inline constexpr float RenderScaleMin = 1.0f, RenderScaleMax = 3.0f;
inline constexpr float MipBiasMin = -2.0f, MipBiasMax = 1.0f;
enum FpsPosition : int { FpsTopRight = 0, FpsTopLeft, FpsBottomRight, FpsBottomLeft, FpsTopCentre, FpsPositionCount };
enum DebugView : int { DebugNone = 0, DebugReactive = 1, DebugMotion = 2, DebugViewCount };
enum class MenuLanguage {
    English, Russian, Spanish, PortugueseBrazil, French, German, Italian, Polish, Turkish, ChineseSimplified
};
inline constexpr const char* MenuLanguageCodes[] = {"en", "ru", "es", "pt_BR", "fr", "de", "it", "pl", "tr", "zh_CN"};
inline constexpr int MenuLanguageCount = int(sizeof(MenuLanguageCodes) / sizeof(MenuLanguageCodes[0]));
static_assert(MenuLanguageCount == int(MenuLanguage::ChineseSimplified) + 1);

inline constexpr unsigned PathPartDirect = 1u, PathPartSun = 2u, PathPartBounce = 4u, PathPartBounceLights = 8u;

inline void MarkPathPart(std::atomic<unsigned>& parts, unsigned part, bool on) {
    if (on) {
        parts.fetch_or(part, std::memory_order_relaxed);
    } else {
        parts.fetch_and(~part, std::memory_order_relaxed);
    }
}

struct Effect {
    const char* key;
    const char* label;
    const char* label_ru;
    bool default_on;
};
inline constexpr Effect Effects[] = {
    {"effect_chromatic_aberration", "Chromatic aberration", "Хроматическая аберрация", false},
    {"effect_dof", "Depth of field (DoF)", "Глубина резкости (DoF)", false},
    {"effect_motion_blur", "Motion blur", "Размытие в движении", false},
    {"effect_ssao", "Ambient occlusion (SSAO)", "Затенение SSAO", true},
    {"effect_game_aa", "Game's own anti-aliasing", "Собственное сглаживание игры", false},
    {"effect_dynamic_shadows", "Shadows from dynamic lights", "Тени от динамических источников", true},
    {"effect_ssr", "Screen-space reflections (not in original game)", "Отражения SSR (не было в игре)", false},
    {"skip_intro", "Skip startup intros", "Пропуск заставок при запуске", false},
    {"debug_camera", "Free camera (Cross + L3)", "Свободная камера (Cross + L3)", false},
    {"debug_menu", "Debug menu (requires font files)", "Debug menu (нужны файлы шрифтов)", false},
    {"effect_gtao", "Ground-truth ambient occlusion (GTAO, experimental)", "Затенение GTAO (эксперимент)", false},
    {"effect_modern_ssr", "Improved reflections", "Улучшенные отражения", false},
    {"effect_pom_cavity", "Deeper parallax surfaces", "Глубокие параллакс-поверхности", false},
    {"effect_contact_shadows", "Contact shadows", "Контактные тени", false},
    {"effect_pcss", "Soft sun shadows (PCSS)", "Мягкие тени солнца (PCSS)", false},
    {"effect_gi", "Indirect lighting (GI)", "Непрямое освещение (GI)", false},
    {"effect_volumetric_light", "Volumetric sunlight", "Объёмный солнечный свет", false},
    {"effect_point_fog", "Fog around lamps", "Туман вокруг ламп", false},
    {"effect_point_shadows", "Point light shadows (experimental)", "Тени от точечных источников (эксперимент)", false},
    {"effect_ray_tracing", "Ray traced lighting (experimental)", "Трассированное освещение (эксперимент)", false},
    {"effect_path_tracing", "Path tracing (experimental)", "Трассировка путей (эксперимент)", false},
};
inline constexpr int EffectCount = int(sizeof(Effects) / sizeof(Effects[0]));
inline constexpr int EffectFirstLighting = 10;
inline constexpr int EffectSsr = 6;
inline constexpr int EffectGtao = 10;
inline constexpr int EffectModernSsr = 11;
inline constexpr int EffectPomCavity = 12;
inline constexpr int EffectContactShadows = 13;
inline constexpr int EffectPcss = 14;
inline constexpr int EffectGi = 15;
inline constexpr int EffectVolumetricLight = 16;
inline constexpr int EffectPointFog = 17;
inline constexpr int EffectPointShadows = 18;
inline constexpr int EffectRayTracing = 19;
inline constexpr int EffectPathTracing = 20;
inline constexpr bool EffectIsLive(int effect) { return effect >= EffectContactShadows; }
inline constexpr bool IsRayEffect(int effect) { return effect == EffectRayTracing || effect == EffectPathTracing; }
enum RayUnavailable : int {
    RayAvailable = 0, RayNoQuery, RayNoVertexStores, RayNoCamera, RayStartOnly, RayUnavailableCount
};
struct RayReasonText {
    const char* text;
    const char* text_ru;
};
inline constexpr RayReasonText RayReasonTexts[] = {
    {nullptr, nullptr},
    {"Not available: this GPU or driver has no ray query.", "Недоступно: у видеокарты или драйвера нет ray query."},
    {"Not available: this GPU has no vertex shader stores.",
     "Недоступно: видеокарта не поддерживает запись из вершинных шейдеров."},
    {"Not available: needs an upscaler (the camera is not tracked with BB_UPSCALER=none).",
     "Недоступно: нужен апскейлер (камера не отслеживается при BB_UPSCALER=none)."},
    {"Turning it on applies when the game restarts (LANTERN_RT_EXTENSIONS=0).",
     "Включение применяется после перезапуска игры (LANTERN_RT_EXTENSIONS=0)."},
};
static_assert(sizeof(RayReasonTexts) / sizeof(RayReasonTexts[0]) == RayUnavailableCount);
inline constexpr bool EffectChangeNeedsRestart(int effect, bool now, bool at_start, int ray_unavailable) {
    return now != at_start &&
           (!EffectIsLive(effect) || (IsRayEffect(effect) && now && ray_unavailable == RayStartOnly));
}
inline constexpr bool RayScene(const bool* effects) {
    return effects[EffectRayTracing] || effects[EffectPathTracing];
}
inline constexpr bool RtReflectionsNeedRestart(bool on, bool ray_scene, bool pass_at_start, bool wanted_at_start) {
    return on && ray_scene && !pass_at_start && !wanted_at_start;
}
inline constexpr int PointFogFalloffClassic = 0;
inline constexpr int PointFogFalloffInverseSquare = 1;
inline constexpr float PointFogGlowSizeMin = 0.03f, PointFogGlowSizeMax = 0.20f, PointFogGlowSizeDefault = 0.08f;
inline constexpr float PointFogGlowSize(float value) {
    return value >= PointFogGlowSizeMin && value <= PointFogGlowSizeMax ? value
           : value > PointFogGlowSizeMax                                ? PointFogGlowSizeMax
           : value < PointFogGlowSizeMin                                ? PointFogGlowSizeMin
                                                                        : PointFogGlowSizeDefault;
}
inline constexpr int OutputWidths[] = {1280,1600,1920,2560,3840,2560,3440,3840,3840,5120,5120,7680,0,0};
inline constexpr int OutputHeights[] = {720,900,1080,1440,2160,1080,1440,1600,1080,1440,2160,2160,0,0};
inline constexpr int OutputCount = 14;
inline constexpr int OutputAuto = 12;
inline constexpr int OutputCustom = 13;
bool ValidOutputSize(int w, int h);
inline constexpr int OutputDefault = 2;
static_assert(sizeof(OutputWidths) / sizeof(OutputWidths[0]) == OutputCount &&
              sizeof(OutputHeights) / sizeof(OutputHeights[0]) == OutputCount);
int OutputWidth(int index);
int OutputHeight(int index);
inline constexpr int CheatOff = 0, CheatInfinite = -1, CheatMaxAmount = 99;
inline constexpr int CheatGunRanges[] = {0, 150, 200, 300};
inline constexpr int CheatEchoMultipliers[] = {1, 2, 5, 10};
inline constexpr float HdrPaperWhiteDefault = 200.0f, HdrPaperWhiteMin = 10.0f, HdrPaperWhiteMax = 500.0f;
inline constexpr float HdrPeakDefault = 1000.0f, HdrPeakMin = 10.0f, HdrPeakMax = 4000.0f;
inline constexpr float HdrBoostDefault = 0.25f;
inline constexpr float HdrUiBrightnessMin = 0.5f, HdrUiBrightnessMax = 2.0f, HdrUiColorDefault = 1.0f;
enum HdrOutput : int { HdrOutputOff = 0, HdrOutputHdr10 = 1, HdrOutputScRgb = 2 };
enum HdrMode : int { HdrModeNative = 0, HdrModeExpand = 1, HdrModeCount };
inline constexpr const char* HdrModeNames[] = {"native", "expand"};
static_assert(sizeof(HdrModeNames) / sizeof(HdrModeNames[0]) == HdrModeCount);

inline constexpr int DlssPresetDefault = 0, DlssPresetK = 11, DlssPresetMax = 26;
inline constexpr int DlssPresetAuto = -1, DlssPresetL = 12, DlssPresetM = 13;
int DlssPresetFromText(const char* text);
const char* DlssPresetText(int preset);

enum OptiSubmit : int { OptiSubmitAuto = -1, OptiSubmitOff = 0, OptiSubmitOn = 1 };

enum ButtonPrompts : int { PromptsAuto = 0, PromptsKeyboard = 1, PromptsController = 2, PromptsCount };
inline constexpr const char* ButtonPromptsNames[] = {"auto", "keyboard", "controller"};
static_assert(sizeof(ButtonPromptsNames) / sizeof(ButtonPromptsNames[0]) == PromptsCount);

enum PadIcons : int { PadIconsAuto = 0, PadIconsPlayStation = 1, PadIconsXbox = 2, PadIconsCount };
inline constexpr const char* PadIconsNames[] = {"auto", "playstation", "xbox"};
static_assert(sizeof(PadIconsNames) / sizeof(PadIconsNames[0]) == PadIconsCount);
enum Trackpad : int { TrackpadAuto = 0, TrackpadCamera, TrackpadMove, TrackpadTouch, TrackpadOff, TrackpadCount };
inline constexpr const char* TrackpadNames[] = {"auto", "camera", "move", "touch", "off"};
static_assert(sizeof(TrackpadNames) / sizeof(TrackpadNames[0]) == TrackpadCount);
inline constexpr int PadDeadzoneMax = 50, PadSpeedMin = 10, PadSpeedMax = 400;

inline constexpr int AnisoDefault = 16;
inline constexpr int AnisoChoices[] = {16, 8, 4, 2, 0};
inline constexpr int BackgroundFpsDefault = 30, BackgroundFpsMax = 240;
inline constexpr int BackgroundFpsChoices[] = {10, 15, 30, 60, 90, 120, 144, 240, 0};
inline constexpr int RtSceneMbDefault = 320, RtSceneMbMin = 64, RtSceneMbMax = 4096;
inline constexpr int RtShadowRaysMax = 16;
inline constexpr int PathQualityFast = 0, PathQualityHigh = 1, PathQualityEveryLamp = 2, PathQualityMax = 2;
inline constexpr int PathQualityChoices[] = {PathQualityFast, PathQualityHigh};
inline constexpr int RtNewBudgetUsDefault = 1000, RtNewBudgetUsMax = 100000;

enum PresentChoice : int { PresentLauncher = -1, PresentMailbox = 0, PresentFifo, PresentFifoRelaxed, PresentImmediate,
                           PresentChoiceCount };
inline constexpr const char* PresentModeNames[] = {"Mailbox", "Fifo", "FifoRelaxed", "Immediate"};
static_assert(sizeof(PresentModeNames) / sizeof(PresentModeNames[0]) == PresentChoiceCount);
inline const char* PresentModeName(int choice, const char* launcher) {
    return choice >= 0 && choice < PresentChoiceCount ? PresentModeNames[choice] : launcher;
}

inline bool HdrLive(bool frame_gen_swapchain) { return !frame_gen_swapchain; }
inline bool HdrNeedsRestart(bool now, bool at_start, bool frame_gen_swapchain) {
    return now != at_start && !HdrLive(frame_gen_swapchain);
}

inline int NoBlurAfterToggle(int now, bool on, int last_on) {
    if (!on) return 0;
    if (now > 0) return now;
    return last_on > 0 ? last_on : 1;
}

inline bool AnisoForced(int aniso) { return aniso > 1; }
inline bool MotionBlurHeld(int no_blur, bool upscaling, bool scaled) {
    return no_blur != 0 && upscaling && (scaled || no_blur == 2);
}
inline unsigned BackgroundFrameLimit(int fps, bool online) {
    return online ? 0u : unsigned(fps < 0 ? 0 : fps > BackgroundFpsMax ? BackgroundFpsMax : fps);
}
inline unsigned SubmitsAhead(bool low_latency) { return low_latency ? 0u : 2u; }
inline std::uint64_t RtSceneBytes(int mb) {
    return std::uint64_t(mb < RtSceneMbMin ? RtSceneMbMin : mb > RtSceneMbMax ? RtSceneMbMax : mb) << 20;
}
inline int PathQuality(int level) { return level < PathQualityFast ? PathQualityFast : level > PathQualityMax ? PathQualityMax : level; }
inline unsigned RtShadowRays(int rays) { return unsigned(rays < 1 ? 1 : rays > RtShadowRaysMax ? RtShadowRaysMax : rays); }
inline std::uint64_t RtNewBudgetNs(int us) {
    return std::uint64_t(us < 0 ? 0 : us > RtNewBudgetUsMax ? RtNewBudgetUsMax : us) * 1000;
}

struct Values {
    std::atomic<MenuLanguage> menu_language{MenuLanguage::English};
    std::atomic<int> upscaler{UpscalerFsr3};
    std::atomic<int> preset{NativeAA};
    std::atomic<int> frame_gen{FrameGenOff};
    std::atomic<bool> frame_gen_cap{false};
    std::atomic<bool> frame_gen_active{false};
    std::atomic<float> frame_gen_shown_fps{0.0f}, frame_gen_game_fps{0.0f};
    std::atomic<float> frame_gen_reached_pct{-1.0f};
    std::atomic<unsigned> frame_gen_notes{0};
    std::atomic<int> frame_gen_multiplier{2};
    std::atomic<int> frame_gen_frames{1};
    std::atomic<bool> frame_gen_dynamic{false};
    std::atomic<int> frame_gen_target_fps{0};
    std::atomic<bool> dlss_fg_dynamic_supported{false};
    std::atomic<int> reflex{ReflexOn};
    std::atomic<bool> anti_lag{true}, anti_lag_supported{false};
    std::atomic<bool> streamline_loaded{false}, dlss_fg_supported{false};
    std::atomic<int> dlss_fg_max_frames{0};
    std::atomic<const char*> dlss_fg_problem{nullptr};
    std::atomic<bool> fsr_fg_running{false};
    std::atomic<bool> hdr_live_blocked{false};
    std::atomic<const char*> fsr_fg_problem{nullptr};
    std::atomic<const char*> fsr_fg_version{nullptr};
    std::atomic<bool> sharpen{true};
    std::atomic<float> sharpness{0.3f};
    std::atomic<bool> jitter{true};
    std::atomic<bool> reactive{false};
    std::atomic<bool> object_motion{true};
    std::atomic<float> reactive_scale{1.0f};
    std::atomic<float> reactive_threshold{0.2f};
    std::atomic<float> reactive_max{0.9f};
    std::atomic<float> fsr3_velocity_factor{1.0f}, fsr3_reactiveness_scale{1.0f},
        fsr3_shading_change_scale{1.0f}, fsr3_accumulation{0.333f}, fsr3_min_disocclusion{-0.333f};
    std::atomic<int> debug_view{DebugNone};
    std::atomic<bool> show_fps{false};
    std::atomic<bool> voice_enabled{true}, voice_push_to_talk{true}, voice_mic_muted{false};
    std::atomic<int> voice_talk_key{25};
    std::atomic<float> voice_volume{1.0f};
    std::atomic<bool> coop_status{true}, coop_notices{true}, coop_warp_requests{true}, coop_hud_ping{true}, coop_open_room{false};
    std::atomic<bool> show_fps_rate{true};
    std::atomic<bool> show_fps_frame_time{true};
    std::atomic<bool> show_fps_upscaler{true};
    std::atomic<bool> show_fps_cpu{false};
    std::atomic<bool> show_fps_gpu{false};
    std::atomic<bool> show_fps_vram{false};
    std::atomic<bool> show_fps_clock{false};
    std::atomic<bool> show_compile_note{true};
    std::atomic<int> fps_position{0};
    std::atomic<float> fps_scale{1.0f};
    std::atomic<unsigned> fps_text_color{0xFFFFFFu};
    std::atomic<unsigned> fps_bg_color{0x0F0F0Fu};
    std::atomic<float> fps_bg_opacity{0.5f};
    std::atomic<float> fps_text_opacity{1.0f};
    std::atomic<bool> fps_border{true};
    std::atomic<bool> hide_cursor{true};
    std::atomic<float> menu_x{-1.0f}, menu_y{-1.0f};
    std::atomic<bool> fsr4_auto_exposure{true};
    std::atomic<bool> fsr4_invert_jitter{false};
    std::atomic<int> active_render_width{1920}, active_render_height{1080};
    std::atomic<bool> motion_blur_held{false};
    std::atomic<bool> effects[EffectCount]{};
    std::atomic<bool> camera_controls{false};
    std::atomic<bool> vram_budget{true};
    std::atomic<bool> widescreen{true},pc_controls{true},mouse_camera{true},mouse_menu{true};
    std::atomic<bool> menu_move{false};
    std::atomic<bool> mouse_invert_x{false},mouse_invert_y{false},mouse_auto_rotation{false};
    std::atomic<bool> pc_menus{true};
    std::atomic<bool> ui_4k{true}, ui_2k{false}, follow_camera_fps_plus{false};
    std::atomic<int> mouse_sensitivity{5};
    std::atomic<int> button_prompts{PromptsAuto};
    std::atomic<int> pad_icons{PadIconsAuto};
    std::atomic<bool> jump_key{false}, pad_swap_sticks{false}, pad_invert_look_x{false}, pad_invert_look_y{false},
        pad_gyro_camera{false};
    std::atomic<int> pad_deadzone{0}, pad_trackpad_left{TrackpadAuto}, pad_trackpad_right{TrackpadAuto},
        pad_trackpad_sensitivity{100}, pad_gyro_sensitivity{100};
    std::atomic<bool> change_appearance{false}, rebirth{false};
    std::atomic<bool> graphics_controls{false}, graphics_vignette{true};
    std::atomic<float> graphics_ao_strength{1},graphics_shadow_scale{1},graphics_bloom{1},graphics_saturation{1};
    std::atomic<float> graphics_gi_strength{6},graphics_volumetric_intensity{1},graphics_point_fog_intensity{1},graphics_ssr_intensity{1};
    std::atomic<float> graphics_point_fog_glow_size{PointFogGlowSizeDefault};
    std::atomic<int> graphics_point_fog_falloff{PointFogFalloffClassic};
    std::atomic<int> graphics_shadow_resolution{0},graphics_local_shadow_resolution{0},graphics_motion_blur_quality{0};
    std::atomic<int> graphics_ao_quality{0}; // 0 regular GTAO, 1 high (full-res bitmask GTAO)
    std::atomic<int> look_choice{0};
    std::atomic<float> graphics_fog{1},graphics_brightness{1},graphics_contrast{1},graphics_hue{0};
    std::atomic<float> camera_fov_scale{1.0f}, camera_distance_scale{1.0f}, camera_height_scale{1.0f};
    std::atomic<int> model_lod{0};
    std::atomic<int> output_res{OutputDefault};
    int custom_output_w = 1920, custom_output_h = 1080;
    std::atomic<int> cheat_vials{CheatOff}, cheat_bullets{CheatOff};
    std::atomic<bool> cheat_stamina{false}, cheat_stealth{false}, cheat_keep_echoes{false},
        cheat_no_durability{false}, cheat_consumables{false};
    std::atomic<int> cheat_gun_range{0}, cheat_echo_multiplier{1};
    std::atomic<bool> fullscreen{false};
    std::atomic<bool> hdr{false};
    std::atomic<float> hdr_paper_white{HdrPaperWhiteDefault}, hdr_peak{HdrPeakDefault},
        hdr_boost{HdrBoostDefault};
    std::atomic<bool> hdr_peak_auto{true};
    std::atomic<float> hdr_display_peak{0.0f};
    std::atomic<bool> hdr_compare{false};
    std::atomic<float> hdr_ui_brightness{1.0f}, hdr_ui_color{HdrUiColorDefault};
    std::atomic<int> hdr_mode{HdrModeNative};
    std::atomic<int> hdr_output{HdrOutputOff};
    std::atomic<int> live_resolution{0};
    std::atomic<const char*> fsr4_problem{nullptr};
    std::atomic<bool> fsr4_supported{false}, fsr411_supported{false}, dlss_supported{false},
        fsr_sdk_supported{false}, xess_supported{false};
    std::atomic<int> dlss_preset{DlssPresetK}, dlss_applied_preset{-1};
    std::atomic<unsigned> history_cuts{0};
    std::atomic<bool> dlss_mip_bias{true};
    std::atomic<bool> dlss_auto_exposure{false};
    std::atomic<bool> dlss_jitter_fade{false};
    std::atomic<bool> upscale_before_post{false};
    std::atomic<float> render_scale{1.3f};
    std::atomic<float> mip_bias{0.0f};
    std::atomic<bool> optiscaler_compat{true}, optiscaler_ngx_lock{true}, optiscaler_clean_thread{true};
    std::atomic<int> optiscaler_sync_submit{OptiSubmitAuto};
    std::atomic<int> aniso{AnisoDefault};
    std::atomic<bool> volumetric_steady{true}, point_fog_steady{true};
    std::atomic<int> upscaler_no_blur{0};
    std::atomic<int> background_fps{BackgroundFpsDefault};
    std::atomic<bool> low_latency{false};
    std::atomic<int> present_mode{PresentMailbox};
    std::atomic<int> rt_scene_mb{RtSceneMbDefault}, rt_shadow_rays{1}, rt_new_budget_us{RtNewBudgetUsDefault};
    std::atomic<int> rt_path_quality{PathQualityFast};
    std::atomic<bool> rt_camera_map{true}, rt_keep_previous{true}, rt_evict_hold{true}, rt_rigid{true},
        rt_bounce_motion{true}, rt_game_lights{true}, rt_reflections{true}, rt_reflections_sun{false},
        reflection_pass_at_start{false};
    struct OptiScalerSwitches {
        bool compat = true, ngx_lock = true, clean_thread = true;
        int sync_submit = OptiSubmitAuto;
    } startup_optiscaler;

    int startup_preset = NativeAA;
    float startup_render_scale = 1.3f;
    int startup_frame_gen = FrameGenOff;
    int startup_upscaler = UpscalerFsr3;
    bool startup_object_motion = true;
    bool startup_rt_reflections = true;
    int startup_motion_blur_quality = 0;
    int startup_ao_quality = 0;
    int startup_shadow_resolution = 0;
    int startup_local_shadow_resolution = 0;
    bool startup_vram_budget = true;
    bool startup_camera_controls = false;
    bool startup_effects[EffectCount]{};
    bool path_tracing_blocked = false;
    std::atomic<unsigned> path_parts{0};
    std::atomic<int> ray_unavailable{RayAvailable};
    int startup_model_lod = 0;
    bool startup_ui_4k = true, startup_ui_2k = false, startup_follow_camera_fps_plus = false;
    bool startup_fullscreen = false, startup_widescreen = true, startup_pc_controls = true, startup_pc_menus = true,
         startup_rebirth = false, startup_change_appearance = false, startup_jump_key = false;
    bool startup_pad_swap_sticks = false, startup_pad_invert_look_x = false, startup_pad_invert_look_y = false,
         startup_pad_gyro_camera = false;
    int startup_pad_deadzone = 0, startup_pad_trackpad_left = TrackpadAuto, startup_pad_trackpad_right = TrackpadAuto,
        startup_pad_trackpad_sensitivity = 100, startup_pad_gyro_sensitivity = 100;
    int startup_output_res = OutputDefault;
    int startup_live_resolution = 0;
    bool startup_hdr = false;
    bool startup_upscale_before_post = false;
};

Values& Get();

enum class EngineRowKind { Feature, Toggle, Choice, Text };
struct EngineRowOption {
    const char* label;
    const char* value;
};
struct EngineRow {
    const char* key;
    const char* title;
    const char* hint;
    EngineRowKind kind;
    const char* fallback;
    const char* on = "1";
    const char* off = "0";
    std::span<const EngineRowOption> options{};
    const char* run_env = nullptr;
    const char* run_on = nullptr;
};
inline constexpr EngineRowOption GpuIdOptions[] = {{"Auto", ""}, {"First", "0"}, {"Second", "1"}};
inline constexpr EngineRowOption PipelineThreadOptions[] = {{"Auto", ""}, {"1", "1"}, {"2", "2"}, {"3", "3"},
                                                            {"4", "4"}, {"6", "6"}, {"8", "8"}};
inline constexpr EngineRowOption AutoOnOffOptions[] = {{"Auto", ""}, {"On", "1"}, {"Off", "0"}};
inline constexpr std::size_t EngineRowTextMax = 260;
inline constexpr EngineRow EngineRows[] = {
    {"legacy_shaders", "Legacy shader compiler",
     "Off by default: the native compiler reads constant data through the GPU's constant cache. On compiles the game's "
     "shaders the way 0.9.33 did: try it if something draws wrong. Switching recompiles every shader once",
     EngineRowKind::Feature, "0"},
    {"exp_vram_cleanup", "VRAM cleanup",
     "Frees video memory held by textures the GPU drew, so long sessions don't fill up VRAM and slow down. Recommended: on",
     EngineRowKind::Feature, "1"},
    {"exp_frame_pacing", "Precise frame pacing",
     "A high-resolution timer and even spacing between frames: steadier frame times and less VRR flicker. Uses a little "
     "CPU. On by default",
     EngineRowKind::Feature, "1"},
    {"exp_thread_priority", "Graphics threads first",
     "Runs the engine's graphics threads at a higher CPU priority than the game's other threads, so a frame isn't held "
     "up behind them. On by default",
     EngineRowKind::Feature, "1"},
    {"exp_sleep_spin", "Shorter sleep spin",
     "The game's many short sleeps busy-wait only as long as the timer needs (about 0.2-0.4 ms instead of 0.6 ms), "
     "leaving that CPU time to the graphics threads. On by default",
     EngineRowKind::Feature, "1"},
    {"exp_async_pipelines", "Background shader compiling",
     "New shaders compile on helper threads instead of freezing the frame: much shorter hitches when you reach a new "
     "area. On by default",
     EngineRowKind::Feature, "1"},
    {"exp_occlusion", "Occlusion culling",
     "Off by default. The game skips objects hidden behind walls: higher FPS in dense areas, but objects and floors can "
     "appear late or flicker",
     EngineRowKind::Feature, "0"},
    {"exp_fast_draws", "Faster draw thread",
     "Remembers texture and sampler lookups and hands the end of each frame to the draw thread: higher FPS in busy "
     "areas. New: turn it off if the game hangs or crashes",
     EngineRowKind::Feature, "1"},
    {"exp_compile_skip", "No shader freezes",
     "While a new shader compiles, the objects that need it appear a moment later instead of the game freezing. New: "
     "turn it off if something stays missing",
     EngineRowKind::Feature, "1"},
    {"exp_fast_loading", "Fast loading",
     "Loading screens run at 30 FPS: fewer frames leave the CPU to the loading work itself. Not before cutscenes. On by "
     "default",
     EngineRowKind::Feature, "1"},
    {"exp_hot_pages", "Fewer memory write checks",
     "Memory the game rewrites before almost every use is no longer watched for changes, saving up to about 2 ms a "
     "frame in busy areas. On by default",
     EngineRowKind::Feature, "1"},
    {"exp_guest_in_place", "PC memory model",
     "The GPU reads the game's memory where it is instead of copies, so far less memory is watched and copied: more of "
     "the CPU and GPU used. On by default; turn it off if textures look wrong or the game stutters",
     EngineRowKind::Feature, "1"},
    {"exp_native_calls", "Native draw calls",
     "The game's draw calls reach the engine directly instead of as console GPU commands it decodes again. On by "
     "default; turn it off if something stops drawing",
     EngineRowKind::Feature, "1"},
    {"exp_sfx_workaround", "Effect trail crash fix",
     "For crashes while drawing effect trails on newer Intel CPUs (Witch of Hemwick, for example): stops the crash, and "
     "that kind of trail is not drawn. Off by default",
     EngineRowKind::Feature, "0"},
    {"exp_camera_easing", "Camera easing for high FPS",
     "With the FPS++ follow camera only: its eases converted for 60 FPS and above. Off by default",
     EngineRowKind::Feature, "0"},
    {"fsr4_balanced", "Sharper motion (FSR 4)",
     "Uses FSR 4's balanced model at Performance and Ultra Performance: fewer trails behind moving characters, a little "
     "more GPU time",
     EngineRowKind::Feature, "0"},
    {"env:LANTERN_GX_DRAWS", "Native renderer: binds",
     "Lantern's own resource binds. Off by default while the native renderer is rebuilt: today it adds work to every "
     "draw",
     EngineRowKind::Toggle, "0"},
    {"env:LANTERN_GX_TEXTURES", "Native renderer: textures",
     "Images and depth targets taken from the game's own texture objects. Off by default while the native renderer is "
     "rebuilt: today it adds work to every draw",
     EngineRowKind::Toggle, "0"},
    {"env:LANTERN_GX_BUFFERS", "Native renderer: buffers",
     "The game's upload memory stays in place. Off by default while the native renderer is rebuilt: today it adds work "
     "to every draw",
     EngineRowKind::Toggle, "0"},
    {"env:LANTERN_GX_RECORDS", "Native renderer: pipelines",
     "Each draw's pipeline chosen from the game's own state. Off by default while the native renderer is rebuilt: today "
     "it adds work to every draw",
     EngineRowKind::Toggle, "0"},
    {"env:LANTERN_GX_NATIVE", "Native renderer: draws",
     "Bindings, render state, vertex and index buffers taken from the game's own objects instead of its command "
     "buffers. Needs Native renderer: pipelines. Off by default while the native renderer is rebuilt: today it adds "
     "work to every draw",
     EngineRowKind::Toggle, "0"},
    {"env:LANTERN_READ_FILTER", "Native renderer: read tracking",
     "Watches fewer memory reads. Turn off if something draws wrong or crashes", EngineRowKind::Toggle, "1"},
    {"env:LANTERN_LIFTER", "Native shader compiler",
     "Lantern's own shader compiler. Switching recompiles every shader once. Turn off if something draws wrong or "
     "crashes",
     EngineRowKind::Toggle, "1"},
    {"env:BB_GPU_ID", "Graphics card",
     "For laptops and PCs with two graphics cards where the game picks the wrong one. Auto takes the faster one",
     EngineRowKind::Choice, "", "1", "0", GpuIdOptions},
    {"env:BB_PIPELINE_THREADS", "Shader compile threads",
     "How many threads compile new shaders in the background. More finish a new area's shaders sooner but take CPU "
     "time from the game while they work. Auto: a third of the CPU threads, at most 4",
     EngineRowKind::Choice, "", "1", "0", PipelineThreadOptions},
    {"env:BB_FILE_PREFETCH", "Area prefetch (hard disks)",
     "When the game starts loading a map area, a background thread reads that area's model files into the Windows file "
     "cache in big sequential reads, so models and textures stop appearing late in front of you. Auto: on when the "
     "game is installed on a hard disk (an SSD does not need it)",
     EngineRowKind::Choice, "", "1", "0", AutoOnOffOptions},
    {"env:LANTERN_FRAMERATE", "Native frame rate",
     "Lantern Engine sets the game's frame rate itself: every per-frame step follows the time a frame really takes, so "
     "physics, stamina and animations keep their real speed when a scene runs slower. Off: the older frame-rate "
     "patches with fixed steps",
     EngineRowKind::Toggle, "1"},
    {"env:LANTERN_FRAMERATE_FOLLOW", "Steps follow the frame rate",
     "With the native frame rate: the game's steps take the frame rate it actually holds. Off: they stay at the chosen "
     "frame rate, and the game slows down when it runs below it",
     EngineRowKind::Toggle, "1"},
    {"env:LANTERN_FRAME_START_PACING", "Frame start pacing",
     "With a fixed frame rate: each game frame starts on the same clock as the flips, so the game's steps match the "
     "time each frame is shown, in whole refreshes when the flips follow the display. Off: the game's own limiter",
     EngineRowKind::Toggle, "1"},
    {"env:LANTERN_MEMORY_RETRY_LIMIT", "Memory retry limit",
     "With the PC memory model: game data the processor keeps rewriting stays in system memory after three tries "
     "instead of moving back and forth for ever, which slowed the game down the longer you played. Off: no limit",
     EngineRowKind::Toggle, "1"},
    {"env:BB_SEAMLESS_DEATHS", "Seamless co-op: spectate and party wipe",
     "Experimental, never run with two hunters. In a boss fight a hunter who dies watches the others through a "
     "spectator camera, and a party wipe brings everyone back at the lamp without a loading screen. Off: a fallen "
     "hunter stays down until the boss dies, and a party wipe sends everyone back to the lamp through a loading screen",
     EngineRowKind::Toggle, "0"},
    {"env:LANTERN_CAMERA_TIMING", "Camera keeps 30 FPS feel at high frame rates",
     "Above 30 FPS the game's camera turns, follows and eases once per frame, so with a controller it moves faster and "
     "less evenly the higher the frame rate. On: those steps follow the frame time. Off: the game's own camera",
     EngineRowKind::Toggle, "0"},
    {"env:BB_GAMEPAD", "Preferred gamepad",
     "Part of a controller's name (DualSense, Xbox, 8BitDo...) or its SDL GUID: that one is used when several are "
     "connected. Empty: the pad you use takes over",
     EngineRowKind::Text, ""},
    {"env:BB_AUDIO", "Run without sound",
     "Starts without any sound device (silent). Only for finding out whether a sound driver is what keeps the game "
     "from starting or hangs it",
     EngineRowKind::Toggle, "", "none", ""},
    {"env:BB_RESPAWN_DELAY_FIX", "No minimum loading time after death",
     "Skips the game's 12-second minimum loading screen after dying. Off: the original delay", EngineRowKind::Toggle,
     "1"},
    {"env:LANTERN_JOB_SLOTS", "Cutscene freeze fix",
     "A physics job that boss cutscenes start (Rom, Ludwig, the Queen) gives its memory slot back when it has to try "
     "again, so the game no longer waits for ever on a black screen. Off: the game's own behaviour",
     EngineRowKind::Toggle, "1"},
    {"env:LANTERN_GAME_STATUS", "Live Discord status",
     "The game tells the launcher the area, the boss, your level, Blood Echoes and Insight, so the Discord status can "
     "show them. Off: the status shows only its own lines",
     EngineRowKind::Toggle, "1"},
    {"env:BB_SOUND_HACK", "Weapon sound save fix",
     "Sets the flag in the game's save that some weapon and player sounds need (without it they never play), before "
     "the game reads the save. Off leaves saves untouched",
     EngineRowKind::Toggle, "1"},
    {"env:BB_OPTISCALER_COMPAT", "OptiScaler compatibility",
     "Only when OptiScaler is installed: DLSS calls wait for the GPU queue, and one thread sends the GPU work while its "
     "frame generation is on, so OptiScaler's hooks don't crash. Off: the engine runs as without OptiScaler",
     EngineRowKind::Toggle, "1"},
    {"env:BB_EFFECT_FIXES", "Ebrietas effect fix",
     "Replaces Ebrietas' trail effect with the one Nexus mod 41 uses, made from your own game files: her rock attacks "
     "no longer pile up thousands of rocks. Off: the game's own effect. A mod that changes these effect files wins",
     EngineRowKind::Toggle, "1"},
    {"env:BB_RED_ZONE_FUNCTIONS", "Intel effect crash fix (test)",
     "For crashes in effects on Intel 12th-14th gen CPUs: the two effect ribbon writers keep their data where Windows "
     "can't overwrite it. Every effect stays drawn. Turn off the Effect trail crash fix with it",
     EngineRowKind::Toggle, "", "1", ""},
    {"env:BB_INTEL_TONEMAP_FIX", "Intel black tonemap fix",
     "Adds the Intel Black Tonemap Fix patch: for Intel CPUs where the picture turns black or far too dark (the DLC "
     "areas most)",
     EngineRowKind::Toggle, "", "1", ""},
    {"env:BB_SKIP_GAME_CHECK", "Skip the game files check",
     "Starts with game files that are not the supported version (base game plus the 1.09 update). Other editions may "
     "crash, and the engine's patches and PC menus may not apply",
     EngineRowKind::Toggle, "", "1", ""},
    {"env:LANTERN_STEPS_OFF", "Engine steps to leave out",
     "For finding which engine step causes a problem: a comma list of step names (vertex-memo), groups (group:gx), "
     "all-new, or a half of the steps that are on (@1/2, then @2/2). Empty: every step as the engine sets it",
     EngineRowKind::Text, ""},
    {"exp_sharp_ui", "Sharp UI",
     "Menus, HUD and text drawn at the output resolution instead of 1080p stretched up: much sharper at 1440p and 4K",
     EngineRowKind::Feature, "0", "1", "0", {}, "BB_SHARP_UI", "1"},
    {"borderless_fullscreen", "Borderless fullscreen",
     "Keeps fullscreen a borderless window, so trophy notifications and other windows show on top. Off: the driver may "
     "switch to exclusive fullscreen (lowest latency, G-SYNC fullscreen-only mode), which hides them",
     EngineRowKind::Feature, "0", "1", "0", {}, "BB_EXCLUSIVE_FULLSCREEN", "0"},
};
inline constexpr int EngineRowCount = int(sizeof(EngineRows) / sizeof(EngineRows[0]));
inline constexpr int EngineRowIndex(std::string_view key) {
    for (int r = 0; r < EngineRowCount; ++r) {
        if (key == EngineRows[r].key) return r;
    }
    return -1;
}
inline constexpr int EngineRowFastDraws = EngineRowIndex("exp_fast_draws");
inline constexpr int EngineRowCompileSkip = EngineRowIndex("exp_compile_skip");
static_assert(EngineRowFastDraws >= 0 && EngineRowCompileSkip >= 0);
inline constexpr int EngineRowSharpUi = EngineRowIndex("exp_sharp_ui");
inline constexpr int EngineRowBorderless = EngineRowIndex("borderless_fullscreen");
inline constexpr int EngineRowPageCount = EngineRowSharpUi;
static_assert(EngineRowSharpUi > 0 && EngineRowBorderless == EngineRowSharpUi + 1 && EngineRowBorderless + 1 == EngineRowCount);
enum EnginePresetChoice : int { EnginePresetNew = 0, EnginePresetLegacy, EnginePresetCustom, EnginePresetCount };
[[nodiscard]] bool EngineRowText(const EngineRow& row, std::string_view value);
[[nodiscard]] std::string EngineRowRead(const EngineRow& row, std::string_view json_value, bool present);
[[nodiscard]] std::string EngineRowFallback(const EngineRow& row);
[[nodiscard]] bool LauncherSettingsKnown();
[[nodiscard]] bool LauncherSaveFailed();
[[nodiscard]] std::string EngineRowValue(int row);
[[nodiscard]] std::string EngineRowStartValue(int row);
void SetEngineRowValue(int row, std::string value);
[[nodiscard]] bool EngineRowsChanged();
[[nodiscard]] bool EngineRowChanged(int row);
[[nodiscard]] int EnginePresetNow();
void SetEnginePreset(int preset);
enum class LauncherSave { Done, Retry };
[[nodiscard]] LauncherSave SaveLauncherValues();

inline bool LowLatency() {
    return Get().low_latency.load(std::memory_order_relaxed);
}
inline float HdrPeakNits(const Values& v) {
    const float display = v.hdr_display_peak.load(std::memory_order_relaxed);
    const float peak = v.hdr_peak_auto.load(std::memory_order_relaxed) && display >= HdrPeakMin
                           ? display
                           : v.hdr_peak.load(std::memory_order_relaxed);
    return peak < HdrPeakMin ? HdrPeakMin : peak > HdrPeakMax ? HdrPeakMax : peak;
}
void SetValue(const std::string& key, const std::string& value);
[[nodiscard]] std::string MenuKeyName();
void SetMenuKeyName(std::string_view name);
[[nodiscard]] std::uint32_t MenuKeySerial();
std::string SavedValue(const char* key, const char* fallback);
std::vector<std::pair<std::string, std::string>> SavedValues();
const char* MenuText(const char* english, const char* russian);
inline const char* MenuText(const char* english) { return MenuText(english, english); }

void Load();
void ConfigureUpscalerSupport(bool fsr4, bool fsr411, bool dlss = false, bool fsr_sdk = false,
                              bool fsr4_to_sdk = false, bool xess = false);
bool FixedRenderSession();
int RenderPreset();
bool ResolutionNeedsRestart();
enum RestartRow : int {
    RestartModelDetail, RestartCharacterMotion, RestartLiveResolution, RestartHdr, RestartMotionBlurQuality,
    RestartAoQuality, RestartSunShadowResolution, RestartLampShadowResolution, RestartFrameGen, RestartResolution,
    RestartOptiScaler, RestartRtReflections, RestartVramBudget, RestartCameraTuning, RestartUi4k, RestartUi2k,
    RestartFollowCamera, RestartFullscreen, RestartWidescreen, RestartPcControls, RestartPcMenus, RestartRebirth, RestartMirror,
    RestartJumpKey, RestartController, RestartSharpUi, RestartBorderless, RestartEngineSwitches, RestartRowCount
};
struct RestartRowName {
    const char* label;
    const char* label_ru;
};
inline constexpr RestartRowName RestartRowNames[] = {
    {"Model detail", "Детализация моделей"},
    {"Character motion vectors", "Векторы движения персонажей"},
    {"Live resolution changes", "Смена разрешения на лету"},
    {"HDR output", "Вывод HDR"},
    {"Motion blur quality", "Качество размытия в движении"},
    {"Ambient occlusion quality", "Качество затенения (AO)"},
    {"Sun shadow resolution", "Разрешение теней солнца"},
    {"Lamp shadow resolution", "Разрешение теней ламп"},
    {"Frame generation", "Генерация кадров"},
    {"Resolution and upscaler", "Разрешение и апскейлер"},
    {"OptiScaler compatibility", "Совместимость с OptiScaler"},
    {"Ray traced reflections", "Трассированные отражения"},
    {"Use more VRAM for textures", "Больше VRAM для текстур"},
    {"Camera tuning", "Настройка камеры"},
    {"4K menus", "4K-меню"},
    {"2K menu detail", "Детализация меню 2K"},
    {"Follow camera", "Камера следования"},
    {"Fullscreen", "Полный экран"},
    {"Widescreen", "Широкий экран"},
    {"PC controls", "Управление для ПК"},
    {"Lantern menus in the game", "Меню Lantern в игре"},
    {"Rebirth at the Altar", "Перерождение у Алтаря"},
    {"Hunter's Dream Mirror", "Зеркало Сна Охотника"},
    {"Jump on its own key", "Прыжок отдельной клавишей"},
    {"Controller", "Геймпад"},
    {"Sharp UI", "Чёткий интерфейс"},
    {"Borderless fullscreen", "Полный экран без рамки"},
    {"Engine switches", "Переключатели движка"},
};
static_assert(sizeof(RestartRowNames) / sizeof(RestartRowNames[0]) == RestartRowCount);
inline constexpr int RestartEffectBit = RestartRowCount;
static_assert(RestartEffectBit + EffectCount <= 64);
inline constexpr std::uint64_t RestartBit(int row) { return std::uint64_t{1} << row; }
[[nodiscard]] std::uint64_t RestartRows(bool optiscaler_loaded);
[[nodiscard]] std::string RestartRowList(std::uint64_t rows);
enum class SaveResult { Written, Unchanged, LoadUnreadable, Unreadable, NotLocked, NotReplaced };

void Save();
[[nodiscard]] SaveResult SaveNow();
[[nodiscard]] bool FlushSaves(std::chrono::milliseconds bound);
bool FlushForExit();
bool LastSaveFailed();

struct SaveFailures {
    std::uint32_t unreadable = 0;
    std::uint32_t not_replaced = 0;
    std::uint32_t not_locked = 0;
    std::uint32_t load_unreadable = 0;
    std::uint32_t overdue = 0;
    std::uint32_t given_up = 0;
};
SaveFailures SaveFailureCounts();

float PresetScale(int preset);
const char* PresetName(int preset);
int ModelPreset(int preset);
bool DlssPresetValid(int preset);
const char* UpscalerName(int upscaler);

}
