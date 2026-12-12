// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: dynamic resolution governor rules (gpu/shadps4/video_core/renderer_vulkan/dyn_res_rules.h).
#include <cassert>
#include <cstdio>
#include "video_core/renderer_vulkan/dyn_res_rules.h"

using namespace Vulkan::DynRes;
using Vulkan::SceneResolution::Size;

namespace {

constexpr Size kNative{1920, 1080};
constexpr Size k4k{3840, 2160};

void Votes() {
    // 60 fps budget 16.7 ms: GPU bound at 20 ms frames, 19 ms busy.
    assert(Bound({19.0, 20.0, 16.7, false}));
    // CPU bound: the GPU idles half of the frame.
    assert(!Bound({10.0, 20.0, 16.7, false}));
    // ...unless over budget counts (dynamic_resolution=2).
    assert(Bound({18.0, 25.0, 16.7, true}));
    // At the target rate nothing is bound.
    assert(!Bound({16.0, 16.7, 16.7, false}));
    // Headroom: under 70% of the budget and the next level predicted under 90%.
    assert(Headroom({10.0, 16.7, 16.7, false}, SceneCost(8.0 / 7.0)));
    assert(!Headroom({12.0, 16.7, 16.7, false}, SceneCost(8.0 / 7.0)));
    assert(!Headroom({11.5, 16.7, 16.7, false}, 1.4));
    assert(Headroom({11.5, 16.7, 16.7, false}, kFxUpCost));
}

void QualityLadder() {
    // 4K Quality: 2560x1440 scene; effects 75% reaches the console's 960x540 half targets, so
    // 50% folds into it; the scene steps keep the effects there.
    const auto l = MakeLevels({2560, 1440}, 1.5, k4k, 0.75f, false, FxConsole, kNative);
    assert(l.n == 4);
    assert(l.lv[0].size == (Size{2560, 1440}) && l.lv[0].effects == (Size{2560, 1440}));
    assert(l.lv[1].size == (Size{2560, 1440}) && l.lv[1].effects == kNative && l.lv[1].fx == 0.75);
    assert(l.lv[2].size == (Size{2240, 1260}) && l.lv[2].effects == kNative && l.lv[2].fx == 0.5);
    assert(l.lv[3].size == kNative && l.lv[3].effects == kNative);
    assert(UpCost(l.lv[0], l.lv[1]) == kFxUpCost);
    assert(UpCost(l.lv[1], l.lv[2]) == SceneCost(1.0 / 0.875));
}

void PerformanceLadder() {
    // 4K Performance: the scene is the console's size, the effects have nothing to lower.
    const auto l = MakeLevels(kNative, 2.0, k4k, 0.75f, false, FxConsole, kNative);
    assert(l.n == 3);
    for (unsigned i = 0; i < l.n; ++i) assert(l.lv[i].effects == l.lv[i].size);
    assert(l.lv[1].size == (Size{1680, 944}) && l.lv[2].size == (Size{1440, 812}));
    // BB_DYN_RES_FX=2: below the console's size too.
    const auto any = MakeLevels(kNative, 2.0, k4k, 0.75f, false, FxAny, kNative);
    assert(any.n == 5);
    assert(any.lv[1].size == kNative && any.lv[1].effects == (Size{1440, 808}));
    assert(any.lv[2].size == kNative && any.lv[2].effects == (Size{960, 540}));
    assert(any.lv[3].size == (Size{1680, 944}) && any.lv[3].effects == (Size{840, 472}));
    // Effects stage off: the scene's levels only.
    const auto off = MakeLevels(kNative, 2.0, k4k, 0.75f, false, FxOff, kNative);
    assert(off.n == 3 && off.lv[1].size == (Size{1680, 944}) && off.lv[1].effects == off.lv[1].size);
}

void Limits() {
    // Effects stay even halves (multiples of 4) and within the scene.
    for (unsigned w = 100; w <= 4000; w += 4) {
        for (const double fx : kFxSteps) {
            const auto e = EffectSize({w, w / 2 / 4 * 4 + 4}, fx, FxAny, kNative);
            assert(e.width % 4 == 0 && e.height % 4 == 0 && e.width <= w && e.width >= 4);
        }
    }
    // A scene under the console's size keeps its effects with FxConsole.
    assert(EffectSize({1600, 900}, 0.5, FxConsole, kNative) == (Size{1600, 900}));
    // Floor 1.0: only the effects levels.
    const auto fx_only = MakeLevels({2560, 1440}, 1.5, k4k, 1.0f, false, FxConsole, kNative);
    assert(fx_only.n == 2);
    // XeSS keeps its quality mode: 1.5 -> 1.714 changes the mode, so no scene steps.
    const auto xess = MakeLevels({2560, 1440}, 1.5, k4k, 0.75f, true, FxConsole, kNative);
    assert(xess.n == 2);
    // At least a third of the output: Ultra Performance (3.0) has no scene step.
    const auto ultra = MakeLevels({1280, 720}, 3.0, k4k, 0.25f, false, FxConsole, kNative);
    assert(ultra.n == 1);
}

} // namespace

int main() {
    Votes();
    QualityLadder();
    PerformanceLadder();
    Limits();
    std::printf("dyn-res-test: ok\n");
    return 0;
}
