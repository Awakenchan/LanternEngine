// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the dynamic resolution governor's pure rules (vk_dynamic_resolution.cpp; tests/test_dyn_res.cpp).
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include "video_core/renderer_vulkan/scene_resolution.h"

namespace Vulkan::DynRes {

/// Scene levels in 1/8 steps of the preset's size (per axis).
inline constexpr std::array<double, 7> kSteps{1.0, 0.875, 0.75, 0.625, 0.5, 0.375, 0.25};
/// Effect levels (half-resolution targets, per axis, of the scene's half size).
inline constexpr std::array<double, 3> kFxSteps{1.0, 0.75, 0.5};
/// The frame's GPU time that scales with the scene's area (no per-pass split).
inline constexpr double kSceneShare = 0.7;
/// The frame's GPU time predicted for the next effects level up (the Resistance ports' 1.15).
inline constexpr double kFxUpCost = 1.15;
inline constexpr double kMinShare = 1.0 / 3.0;

/// One ~1.5 s window of frames.
struct Window {
    double busy_ms, wall_ms, budget_ms;
    bool over_budget_is_bound; ///< dynamic_resolution=2
};

/// GPU bound: busy >= 85% of the frame time (or over 105% of the budget with
/// over_budget_is_bound), above 90% of the budget and under 95% of the target rate.
inline bool Bound(const Window& w) {
    const double fps = 1000.0 / w.wall_ms, target = 1000.0 / w.budget_ms;
    return (w.busy_ms >= 0.85 * w.wall_ms || (w.over_budget_is_bound && w.busy_ms > 1.05 * w.budget_ms)) &&
           w.busy_ms > 0.9 * w.budget_ms && fps < 0.95 * target;
}

/// The frame's GPU time multiplier when the scene grows by `ratio` per axis.
inline double SceneCost(double ratio) {
    return (1.0 - kSceneShare) + kSceneShare * ratio * ratio;
}

/// Room for the next level up, whose frame costs `cost` times this one's.
inline bool Headroom(const Window& w, double cost) {
    return w.busy_ms < 0.7 * w.budget_ms && w.busy_ms * cost < 0.9 * w.budget_ms;
}

/// XeSS picks its quality mode from the output / render ratio (vk_xess.cpp QualityFor): a level
/// whose ratio falls in another mode would recreate it, so XeSS keeps the preset's mode's levels.
inline int XessBin(double ratio) {
    return ratio <= 1.05 ? 0 : ratio < 1.4 ? 1 : ratio < 1.6 ? 2 : ratio < 1.85 ? 3
         : ratio < 2.15 ? 4 : ratio < 2.65 ? 5 : 6;
}

/// Effects modes (BB_DYN_RES_FX / dynamic_resolution_fx).
enum FxMode : int { FxOff = 0, FxConsole = 1, FxAny = 2 };

/// The size the scene's half-resolution effect targets follow (they are half of it) for a scene
/// of `scene` at effects level `fx`: fx of the scene, never above the scene, and with FxConsole
/// never under `native` (the console's targets: 960x540 effects for a 1920x1080 scene). Multiples
/// of 4, as ForScale's (the half size stays even).
inline SceneResolution::Size EffectSize(SceneResolution::Size scene, double fx, int mode,
                                        SceneResolution::Size native) {
    if (mode == FxOff || fx >= 1.0) return scene;
    const auto axis = [&](uint32_t s, uint32_t n) {
        const uint32_t lo = mode == FxConsole ? std::min(s, n) : 4u;
        const uint32_t v = std::max(uint32_t(s * fx) / 4 * 4, lo);
        return std::clamp(v, 4u, s);
    };
    return {axis(scene.width, native.width), axis(scene.height, native.height)};
}

struct Level {
    double scene = 1.0, fx = 1.0;
    SceneResolution::Size size{}, effects{};
};
struct Levels {
    std::array<Level, kSteps.size() + kFxSteps.size()> lv{};
    uint32_t n = 0;
};

/// The ladder for a preset of `preset` size and `scale` (output / render): effects first at the
/// full scene (fx 100% -> 75% -> 50%), then the scene in 1/8 steps down to `floor` (at least a
/// third of the output, XeSS's mode), effects staying at the lowest. Levels whose sizes equal the
/// previous one's are dropped (effects held at the console's size).
inline Levels MakeLevels(SceneResolution::Size preset, double scale, SceneResolution::Size output, float floor,
                         bool xess, int fx_mode, SceneResolution::Size native) {
    Levels out;
    const int bin = XessBin(scale);
    const auto push = [&](double scene, double fx) {
        Level l{scene, fx, scene >= 1.0 ? preset : SceneResolution::ForScale(scale / scene, output), {}};
        l.effects = EffectSize(l.size, fx, fx_mode, native);
        if (out.n && out.lv[out.n - 1].size == l.size && out.lv[out.n - 1].effects == l.effects) return;
        out.lv[out.n++] = l;
    };
    if (fx_mode != FxOff) {
        for (const double fx : kFxSteps) push(1.0, fx);
    } else {
        push(1.0, 1.0);
    }
    for (const double step : kSteps) {
        if (step >= 1.0) continue;
        if (step < floor - 1e-4) break;
        if (step / scale < kMinShare - 1e-4) break;
        if (xess && XessBin(scale / step) != bin) break;
        push(step, fx_mode != FxOff ? kFxSteps.back() : 1.0);
    }
    return out;
}

/// The frame's GPU time multiplier for the step from `cur` up to `up`.
inline double UpCost(const Level& up, const Level& cur) {
    return up.size == cur.size ? kFxUpCost : SceneCost(up.scene / cur.scene);
}

} // namespace Vulkan::DynRes
