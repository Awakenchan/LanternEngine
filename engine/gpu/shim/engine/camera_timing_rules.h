// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cmath>

#ifdef LANTERN_CAMERA_TIMING_MUTANTS
namespace BbEngine::CameraTimingRules {
inline int g_mutant = 0;
}
#define LANTERN_CAMERA_TIMING_PICK(n, wrong, right) (::BbEngine::CameraTimingRules::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_CAMERA_TIMING_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::CameraTimingRules {
inline constexpr int kMutants = 4;
inline constexpr float kGameStep = 1.0f / 30.0f;

inline float ForFrame(float rate, float frame) {
    if (!(rate > 0.0f) || rate >= 1.0f) return rate;
    if (!(frame > 0.0f) || frame >= kGameStep) return rate;
    const float frames = LANTERN_CAMERA_TIMING_PICK(2, kGameStep / frame, frame / kGameStep);
    return LANTERN_CAMERA_TIMING_PICK(1, rate, 1.0f - std::pow(1.0f - rate, frames));
}

inline float WantedChase(float target, float follow_weight, float frame) {
    const float raised = target + (1.0f - target) * follow_weight;
    return LANTERN_CAMERA_TIMING_PICK(3, ForFrame(target, frame) + (1.0f - ForFrame(target, frame)) * follow_weight,
                                      ForFrame(raised, frame));
}

inline float Applied(bool live, float rate, float frame) {
    return LANTERN_CAMERA_TIMING_PICK(4, ForFrame(rate, frame), live ? ForFrame(rate, frame) : rate);
}
}
