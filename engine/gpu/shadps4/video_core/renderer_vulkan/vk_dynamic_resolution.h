// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: dynamic resolution (settings dynamic_resolution / BB_DYN_RES, default off). The scene's
// render size follows the GPU load in 1/8 steps of the preset's size, down to
// dynamic_resolution_floor (0.75) of it, never under a third of the output.
//
// The scene is limited through the live path's scene targets (vk_scene_resolution): every pass of
// the game that draws or samples the scene's 1920x1080 and 960x540 targets already runs on reduced
// proxies there (viewports scaled, FragCoord converted back to 1920x1080, guest compute resolved),
// so a step is a live size change. The upscalers keep their history across steps: their
// resources are made for the preset's size and each frame passes its own render size (DLSS as a
// subrect, FSR 3.1 as the dispatch's render size, XeSS while its quality mode stays the same).
//
// Governor (as in the Resistance ports' RSX_DYN_RES): GPU busy time per frame (Lantern::Meter's
// timestamps) over ~1.5 s windows against the frame-rate target: the game's cap, at most the
// refresh rate (divided by the frames frame generation adds) and at most
// dynamic_resolution_max_fps (72; 0 = no cap). GPU bound = busy >= 85% of the frame time, above
// 90% of the budget, under 95% of the target: two such windows step down. Headroom = busy under
// 70% of the budget and the predicted time one level up under 90%: dynamic_resolution_up (3)
// windows of it step up (doubled up to 32 when a step up is undone within 15 s, back after 60 s
// without a change). Windows with a frame gap over 250 ms (loading) or under 10 frames do not
// vote. dynamic_resolution=2: the GPU over 105% of the budget counts as bound even when the CPU
// side is the longer one. "[dynres]" lines in the log.
//
// Effects first (as the Resistance 2/3 ports' RSX_DYN_RES_FX): the ladder starts with two levels
// at the full scene where the game's half-resolution targets (960x540 at a 1920x1080 scene:
// particles, smoke and transparencies, the glow / bloom pyramid; quarter-size and smaller targets
// are not proxied and stay at their console size) drop to 75% then 50% of their size; the scene
// steps follow with the effects at 50%. Up: the scene first, the effects last. The effects never
// go under the console's size (BB_DYN_RES_FX=2: they may; BB_DYN_RES_FX=0 / dynamic_resolution_fx
// = 0: no effects stage), so at a scene of 1920x1080 or under the stage has nothing to lower.
#pragma once

#include <array>
#include "common/types.h"
#include "video_core/renderer_vulkan/dyn_res_rules.h"
#include "video_core/renderer_vulkan/scene_resolution.h"

namespace Vulkan::DynRes {

struct Sizes {
    SceneResolution::Size scene, effects; ///< effects: the size the half-resolution targets are half of
};

/// Once per frame (TemporalUpscaler::OnFrameStart). preset is the preset's live scene size for
/// scale (output / render) and output; ligible: an upscaler runs on a reduced live scene.
/// Returns the frame's sizes: preset for both, or a level below it while dynamic resolution runs.
Sizes Tick(SceneResolution::Size preset, double scale, SceneResolution::Size output, int upscaler,
           bool eligible);

/// Whether the scene may be below the preset's size (the governor runs).
[[nodiscard]] bool Running();

/// The size upscaler resources are made for when the frame renders w x h: the preset's size while
/// dynamic resolution runs (so a step keeps them and their history), else w x h.
[[nodiscard]] std::array<u32, 2> Allocation(u32 w, u32 h);

} // namespace Vulkan::DynRes