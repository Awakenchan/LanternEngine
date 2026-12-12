// SPDX-License-Identifier: GPL-2.0-or-later
#include <cstdio>
#include <cstdlib>

#include "bbport_settings.h"
#include "video_core/renderer_vulkan/vk_oom_fallback.h"
#include "video_core/renderer_vulkan/vk_submit_result.h"

namespace Vulkan::OomFallback {

namespace {
struct Stage {
    const char* what;
    int effects[6];
    int count;
};

constexpr Stage kStages[] = {
    {"path tracing and ray-traced lighting",
     {BbSettings::EffectPathTracing, BbSettings::EffectRayTracing},
     2},
    {"indirect lighting, point light shadows, volumetric light, lamp fog and soft sun shadows",
     {BbSettings::EffectGi, BbSettings::EffectPointShadows, BbSettings::EffectVolumetricLight,
      BbSettings::EffectPointFog, BbSettings::EffectPcss, BbSettings::EffectContactShadows},
     6},
};
constexpr unsigned kStageCount = sizeof(kStages) / sizeof(kStages[0]);

bool Enabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("LANTERN_OOM_FALLBACK");
        return !env || env[0] != '0';
    }();
    return enabled;
}
} // namespace

void OnFrameEnd() {
    static unsigned seen = 0;
    static unsigned stage = 0;
    const unsigned reliefs =
        SubmitResult::EngineRetries().relief_requests.load(std::memory_order_relaxed);
    if (reliefs == seen) {
        return;
    }
    seen = reliefs;
    if (!Enabled()) {
        std::printf("GPU out of video memory: effects kept (LANTERN_OOM_FALLBACK=0)\n");
        return;
    }
    auto& settings = BbSettings::Get();
    // Each event sheds the next stage that still has something on.
    while (stage < kStageCount) {
        const Stage& next = kStages[stage++];
        unsigned shed = 0;
        for (int i = 0; i < next.count; ++i) {
            const int effect = next.effects[i];
            if (settings.effects[effect].exchange(false, std::memory_order_relaxed)) {
                settings.session_off_effects.fetch_or(1u << effect, std::memory_order_relaxed);
                ++shed;
            }
        }
        if (shed != 0) {
            std::printf("GPU out of video memory: %s off for this run (saved settings unchanged; "
                        "LANTERN_OOM_FALLBACK=0 keeps them)\n",
                        next.what);
            return;
        }
    }
    std::printf("GPU out of video memory: no more effects to turn off\n");
}

} // namespace Vulkan::OomFallback
