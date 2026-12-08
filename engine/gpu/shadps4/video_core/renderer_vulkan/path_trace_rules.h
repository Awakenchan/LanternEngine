// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

#ifdef LANTERN_PATH_TRACE_RULES_MUTANTS
namespace Vulkan::PathTrace {
inline int g_mutant = 0;
}
#define LANTERN_PATH_TRACE_PICK(n, wrong, right) (::Vulkan::PathTrace::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_PATH_TRACE_PICK(n, wrong, right) (right)
#endif

namespace Vulkan::PathTrace {

inline constexpr std::uint32_t HistoryValid = 1u;
inline constexpr std::uint32_t HistoryMotion = 4u;
inline constexpr std::uint32_t HistoryPath = 8u;
inline constexpr std::uint32_t HistoryLights = 16u;
inline constexpr std::uint32_t HistoryMoreRays = 32u;
inline constexpr float BounceScale = 8.0f;
inline constexpr float GiStrengthMax = 12.0f;
inline constexpr float GiStrengthDefault = 6.0f;
inline constexpr float PathStrength = BounceScale * GiStrengthDefault;
inline constexpr float BounceFeedback = 0.8f;
inline constexpr float PathFeedback = 1.0f;

inline bool On(bool effect, bool blocked) {
    return LANTERN_PATH_TRACE_PICK(1, effect, effect && !blocked);
}

inline bool GameLights(bool game_lights_switch, bool path_effect, bool path_blocked) {
    return game_lights_switch || LANTERN_PATH_TRACE_PICK(10, path_effect, On(path_effect, path_blocked));
}

inline bool Enter(bool gi, bool ray_scene) {
    return LANTERN_PATH_TRACE_PICK(2, gi, gi || ray_scene);
}

struct Bounce {
    bool run = false;
    bool path = false;
    std::uint32_t history = 0;
    float strength = 0.0f;
    float feedback = 0.0f;
    bool lights = false;
};

inline float GiStrength(float setting) {
    if (!std::isfinite(setting)) {
        return LANTERN_PATH_TRACE_PICK(3, setting, 0.0f);
    }
    return setting < 0.0f ? 0.0f : LANTERN_PATH_TRACE_PICK(4, setting, setting > GiStrengthMax ? GiStrengthMax : setting);
}

inline Bounce Choose(bool gi, bool path_on, bool rays, bool history_valid, float gi_strength, bool lights = false,
                     bool more = false) {
    Bounce b;
    b.run = LANTERN_PATH_TRACE_PICK(5, gi, rays || gi);
    if (!b.run) {
        return b;
    }
    b.path = LANTERN_PATH_TRACE_PICK(6, path_on, path_on && rays);
    b.history = (history_valid ? HistoryValid : 0u) | (b.path ? LANTERN_PATH_TRACE_PICK(7, HistoryMotion, HistoryPath) : 0u);
    b.strength = b.path ? LANTERN_PATH_TRACE_PICK(8, BounceScale * GiStrength(gi_strength), PathStrength)
                        : BounceScale * GiStrength(gi_strength);
    b.feedback = b.path ? LANTERN_PATH_TRACE_PICK(9, BounceFeedback, PathFeedback) : BounceFeedback;
    b.lights = LANTERN_PATH_TRACE_PICK(11, lights, b.path && lights);
    b.history |= b.lights ? LANTERN_PATH_TRACE_PICK(12, 0u, HistoryLights) : 0u;
    b.history |= b.path && LANTERN_PATH_TRACE_PICK(17, false, more) ? HistoryMoreRays : 0u;
    return b;
}

inline constexpr float MotionReachPixels = 48.0f, MotionKeepFloor = 0.35f;

inline float MotionKeep(float motion_pixels) {
    return std::clamp(1.0f - motion_pixels / MotionReachPixels, LANTERN_PATH_TRACE_PICK(13, 0.0f, MotionKeepFloor), 1.0f);
}

inline bool RejectsMotion(std::uint32_t history) {
    return (history & HistoryMotion) != 0u || LANTERN_PATH_TRACE_PICK(14, false, (history & HistoryLights) != 0u);
}

enum class HitLight { None, Screen, Traced, Fallback };

inline HitLight BounceHit(bool on_screen, bool seen_there, bool lights, bool path) {
    if (on_screen && seen_there && LANTERN_PATH_TRACE_PICK(16, !lights, true)) {
        return HitLight::Screen;
    }
    if (LANTERN_PATH_TRACE_PICK(15, false, lights)) {
        return HitLight::Traced;
    }
    return !on_screen && path ? HitLight::Fallback : HitLight::None;
}

inline constexpr int kMutants = 17;

}
