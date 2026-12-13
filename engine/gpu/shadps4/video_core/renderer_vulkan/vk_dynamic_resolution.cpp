// SPDX-License-Identifier: GPL-2.0-or-later
#include "video_core/renderer_vulkan/vk_dynamic_resolution.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>

#include "bbport_settings.h"
#include "lantern_meter.h"
#include "sdl_window.h"

namespace Vulkan::DynRes {
namespace {
using Clock = std::chrono::steady_clock;

constexpr double kWindowMs = 1500.0;
constexpr double kLoadingGapMs = 250.0;
constexpr u32 kMinFrames = 10;

const char* Unsupported(int upscaler) {
    switch (upscaler) {
    case BbSettings::UpscalerDlss:
    case BbSettings::UpscalerFsr3:
    case BbSettings::UpscalerXess:
        return nullptr;
    case BbSettings::UpscalerOff:
        return "no upscaler";
    case BbSettings::UpscalerTaa:
        return "TAA renders at the output size";
    default:
        // The FSR 4 / AMD FSR SDK providers take exact-size inputs (vk_fsr4vk, vk_fsr_sdk).
        return "this FSR 4 provider needs fixed input sizes; DLSS, FSR 3.1 or XeSS can";
    }
}

struct State {
    // The configuration the levels were made for.
    SceneResolution::Size preset{0, 0}, output{0, 0}, native{0, 0};
    double scale = 0.0;
    float floor = 0.0f;
    int upscaler = -1, fx_mode = -1;
    Levels levels{};
    u32 idx = 0;
    // Governor.
    bool skip = true;
    u32 down = 0, up = 0, up_need = 3, frames = 0;
    Clock::time_point t0{}, prev{}, last_change{}, last_up{};
    u64 busy0 = 0;
    bool told_timing = false;
    const char* paused = nullptr;
};
State s;
std::atomic<bool> running{false};
std::atomic<u32> alloc_w{0}, alloc_h{0};

double Ms(Clock::duration d) {
    return std::chrono::duration<double, std::milli>(d).count();
}

double TargetFps(const BbSettings::Values& settings) {
    const u32 cap = Lantern::Meter::g_state.game_cap.load(std::memory_order_relaxed);
    double target = cap ? double(cap) : 60.0;
    if (const u32 hz = Frontend::DisplayRefreshHz(); hz > 20) {
        const int fg = settings.frame_gen.load(std::memory_order_relaxed);
        const double mult = fg != BbSettings::FrameGenOff
            ? 1.0 + std::clamp(settings.frame_gen_frames.load(std::memory_order_relaxed), 1, BbSettings::FrameGenFramesMax)
            : 1.0;
        target = std::min(target, double(hz) / mult);
    }
    if (const int max = settings.dynamic_resolution_max_fps.load(std::memory_order_relaxed); max > 1) {
        target = std::min(target, double(max));
    }
    return target > 1.0 ? target : 30.0;
}

Sizes Current() {
    const auto& l = s.levels.lv[s.idx];
    return {l.size, l.effects};
}

void Rebuild(SceneResolution::Size preset, double scale, SceneResolution::Size output, int upscaler,
             float floor, int fx_mode) {
    s = State{};
    s.preset = preset;
    s.output = output;
    s.native = SceneResolution::Native();
    s.scale = scale;
    s.floor = floor;
    s.upscaler = upscaler;
    s.fx_mode = fx_mode;
    s.levels = MakeLevels(preset, scale, output, floor, upscaler == BbSettings::UpscalerXess, fx_mode, s.native);
    const int up = BbSettings::Get().dynamic_resolution_up.load(std::memory_order_relaxed);
    s.up_need = u32(std::clamp(up, 1, 32));
    s.t0 = s.prev = s.last_change = Clock::now();
    s.last_up = s.t0 - std::chrono::hours(1);
    s.busy0 = Lantern::Meter::g_state.gpu_busy_ns.load(std::memory_order_relaxed);
    if (s.levels.n < 2) {
        std::printf("[dynres] off: no level under %ux%u (%.0f%% of the output, floor %.2f, at least a third%s)\n",
                    preset.width, preset.height, 100.0 / scale, floor,
                    upscaler == BbSettings::UpscalerXess ? ", XeSS's quality mode" : "");
        return;
    }
    char text[384];
    int k = 0;
    for (u32 i = 0; i < s.levels.n && k < int(sizeof(text)) - 32; ++i) {
        const auto& l = s.levels.lv[i];
        k += std::snprintf(text + k, sizeof(text) - k, "%s%ux%u", i ? " / " : "", l.size.width, l.size.height);
        if (!(l.effects == l.size)) {
            k += std::snprintf(text + k, sizeof(text) - k, " fx%.0f%%", l.fx * 100.0);
        }
    }
    const bool fx_stage = s.levels.n > 1 && s.levels.lv[1].size == preset;
    std::printf("[dynres] on: %s, levels %s (floor %.2f of %ux%u)\n",
                fx_stage ? "effects are lowered first, then the scene size"
                         : fx_mode == FxOff ? "the scene size follows the GPU load (effects stage off)"
                                            : "the scene size follows the GPU load (effects already at the console's size)",
                text, floor, preset.width, preset.height);
}
} // namespace

bool Running() {
    return running.load(std::memory_order_relaxed);
}

std::array<u32, 2> Allocation(u32 w, u32 h) {
    const u32 aw = alloc_w.load(std::memory_order_relaxed), ah = alloc_h.load(std::memory_order_relaxed);
    if (Running() && w <= aw && h <= ah) return {aw, ah};
    return {w, h};
}

Sizes Tick(SceneResolution::Size preset, double scale, SceneResolution::Size output, int upscaler,
           bool eligible) {
    const auto& settings = BbSettings::Get();
    const int mode = settings.dynamic_resolution.load(std::memory_order_relaxed);
    const Sizes full{preset, preset};
    const auto stop = [&](const char* why) {
        if (running.exchange(false, std::memory_order_relaxed) && why) {
            std::printf("[dynres] paused: %s; %ux%u\n", why, preset.width, preset.height);
        }
        s.preset = {0, 0}; // levels made again when it resumes
        return full;
    };
    if (mode == 0) return stop("off in the settings");
    if (const char* why = Unsupported(upscaler)) {
        if (s.paused != why) std::printf("[dynres] waits: %s\n", why);
        s.paused = why;
        return stop(nullptr);
    }
    if (!eligible || scale <= 1.0 + 1e-6) {
        // Native AA, a game resolution patch, the startup-patched session or the upscaler failed.
        static const char* const why = "the scene is not a reduced live scene";
        if (s.paused != why) std::printf("[dynres] waits: %s (preset below native, live resolution)\n", why);
        s.paused = why;
        return stop(nullptr);
    }
    s.paused = nullptr;
    const float floor = settings.dynamic_resolution_floor.load(std::memory_order_relaxed);
    const int fx_mode = std::clamp(settings.dynamic_resolution_fx.load(std::memory_order_relaxed), 0, 2);
    if (!(s.preset == preset) || !(s.output == output) || s.scale != scale || s.upscaler != upscaler ||
        s.floor != floor || s.fx_mode != fx_mode || !(s.native == SceneResolution::Native())) {
        Rebuild(preset, scale, output, upscaler, floor, fx_mode);
        alloc_w.store(preset.width, std::memory_order_relaxed);
        alloc_h.store(preset.height, std::memory_order_relaxed);
    }
    if (s.levels.n < 2) {
        running.store(false, std::memory_order_relaxed);
        return full;
    }
    running.store(true, std::memory_order_relaxed);

    const auto now = Clock::now();
    if (Ms(now - s.prev) > kLoadingGapMs) s.skip = true;
    s.prev = now;
    ++s.frames;
    const double el = Ms(now - s.t0);
    if (el < kWindowMs) return Current();

    auto& meter = Lantern::Meter::g_state;
    const u64 busy_now = meter.gpu_busy_ns.load(std::memory_order_relaxed);
    const bool timed = meter.gpu_seen.load(std::memory_order_acquire) && busy_now > s.busy0;
    const double busy = timed ? double(busy_now - s.busy0) / 1e6 / s.frames : 0.0;
    const u32 frames = s.frames;
    s.busy0 = busy_now;
    s.frames = 0;
    s.t0 = now;
    if (!timed && !s.told_timing) {
        s.told_timing = true;
        std::printf("[dynres] no GPU timing yet (LANTERN_METER=0 turns it off); the size holds\n");
    }
    if (s.skip || frames < kMinFrames || !timed) {
        s.skip = false;
        s.down = s.up = 0;
        return Current();
    }
    const int up_setting = std::clamp(settings.dynamic_resolution_up.load(std::memory_order_relaxed), 1, 32);
    if (s.up_need > u32(up_setting) && Ms(now - s.last_change) > 60000.0) s.up_need = u32(up_setting);
    if (s.up_need < u32(up_setting)) s.up_need = u32(up_setting);
    const double target = TargetFps(settings);
    const Window w{busy, el / frames, 1000.0 / target, mode == 2};
    const auto& lv = s.levels.lv;
    const bool bound = Bound(w);
    const bool headroom = s.idx > 0 && Headroom(w, UpCost(lv[s.idx - 1], lv[s.idx]));
    s.down = bound ? s.down + 1 : 0;
    s.up = headroom ? s.up + 1 : 0;
    u32 next = s.idx;
    if (s.down >= 2 && s.idx + 1 < s.levels.n) {
        next = s.idx + 1;
        if (Ms(now - s.last_up) < 15000.0) s.up_need = std::min(s.up_need * 2, 32u); // the last step up did not hold
    } else if (s.up >= s.up_need && s.idx > 0) {
        next = s.idx - 1;
        s.last_up = now;
    }
    if (next != s.idx) {
        const auto& a = lv[s.idx];
        const auto& b = lv[next];
        if (a.size == b.size) {
            std::printf("[dynres] effects %.0f%% -> %.0f%% (%ux%u -> %ux%u half-resolution targets at %ux%u; "
                        "gpu %.1f ms/f, budget %.1f ms, %.1f fps, step up after %u)\n",
                        a.fx * 100.0, b.fx * 100.0, a.effects.width / 2, a.effects.height / 2,
                        b.effects.width / 2, b.effects.height / 2, b.size.width, b.size.height, busy,
                        w.budget_ms, 1000.0 / w.wall_ms, s.up_need);
        } else {
            std::printf("[dynres] scene %.1f%% -> %.1f%% of %ux%u (%ux%u -> %ux%u, effects %.0f%%; gpu %.1f ms/f, "
                        "budget %.1f ms, %.1f fps, step up after %u)\n",
                        a.scene * 100.0, b.scene * 100.0, preset.width, preset.height, a.size.width,
                        a.size.height, b.size.width, b.size.height, b.fx * 100.0, busy, w.budget_ms,
                        1000.0 / w.wall_ms, s.up_need);
        }
        s.idx = next;
        s.down = s.up = 0;
        s.last_change = now;
        s.skip = true; // the window with the step in it does not vote
    }
    return Current();
}

} // namespace Vulkan::DynRes