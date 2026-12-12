// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: what the engine gives up after a GPU submission ran out of video memory. The submission
// itself is retried by vk_submit_result (LANTERN_SUBMIT_OOM_RETRY, on by default: wait for the GPU,
// submit once more; the buffer cache counts VRAM as full for 30 s and sends unused copies of the
// game's data back). Each out-of-memory event after that also sheds effects for the rest of the
// run, so the next one is less likely: first path tracing and ray-traced lighting (their scene,
// BLAS and images are freed when they turn off), then GI and the other added lighting passes.
// The player's saved settings keep their choice. LANTERN_OOM_FALLBACK=0: no effects shed.
#pragma once

namespace Vulkan::OomFallback {

/// Once per frame on the GPU thread (Rasterizer::EffectsOnFrameEnd).
void OnFrameEnd();

} // namespace Vulkan::OomFallback
