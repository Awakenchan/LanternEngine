// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cmath>

#ifdef LANTERN_FRAME_RATE_RULES_MUTANTS
namespace BbEngine::FrameRateRules {
inline int g_mutant = 0;
}
#define LANTERN_FRAME_RATE_PICK(n, wrong, right) (::BbEngine::FrameRateRules::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_FRAME_RATE_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::FrameRateRules {
inline constexpr int kMutants = 20;
inline constexpr float kSlowest = 30.0f;
inline constexpr float kLongestStep = 1.0f / 30.0f;
inline constexpr float kListWorldStep = 1.0f / 60.0f;
inline constexpr int kLowestRate = 30, kHighestRate = 1000;
inline constexpr float kNoDisplayRate = 60.0f;
inline constexpr int kHighestRefresh = 960;
inline constexpr float kFixedFallback = 60.0f;

inline constexpr unsigned char kCharacterStepLoad[16] = {0xc5, 0xfa, 0x10, 0x83, 0xe0, 0x00, 0x00, 0x00,
                                                        0xc5, 0xfa, 0x11, 0x85, 0x7c, 0xff, 0xff, 0xff};

inline bool ListCharacterStep(const unsigned char* at) {
    constexpr unsigned char head[6] = {0xc7, 0x85, 0x7c, 0xff, 0xff, 0xff};
    for (int i = 0; i < 6; ++i)
        if (at[i] != head[i]) return false;
    for (int i = 10; i < 16; ++i)
        if (at[i] != 0x90) return LANTERN_FRAME_RATE_PICK(10, true, false);
    return true;
}

inline constexpr bool kAiStepFromSlot = false;
inline constexpr unsigned char kAiStepCode[24] = {0x48, 0x8d, 0x0d, 0x6a, 0x40, 0x4c, 0x03, 0x48, 0x83, 0xc1, 0x10, 0x48,
                                                  0x89, 0x8d, 0x40, 0xfe, 0xff, 0xff, 0xc7, 0x85, 0x48, 0xfe, 0xff, 0xff};

inline bool ListAiStep(const unsigned char* at) {
    for (int i = 0; i < 24; ++i)
        if (at[i] != kAiStepCode[i]) return false;
    float step;
    __builtin_memcpy(&step, at + 24, 4);
    const bool plausible = step >= 1.0f / float(kHighestRate) - 1e-7f && step <= kLongestStep + 1e-7f;
    return LANTERN_FRAME_RATE_PICK(12, true, plausible);
}

inline float DataFrameStep(float rate) {
    (void)rate;
    return LANTERN_FRAME_RATE_PICK(11, 1.0f / rate, kLongestStep);
}

inline constexpr float kMomentumKept = 0.95f;
inline constexpr float kFramesPerSecond = 30.0f;

inline float KeptShare(float kept, float rate) {
    return LANTERN_FRAME_RATE_PICK(13, kept, float(std::pow(double(kept), double(kSlowest) / double(rate))));
}

inline float PerSecond(float frames, float rate) {
    return LANTERN_FRAME_RATE_PICK(14, frames * 2.0f, frames * rate / kSlowest);
}

inline constexpr float kWallBlocked = 0.8f, kWallFree = 1.2f;
inline constexpr float kAiGcTick = -1.0f / 30.0f, kFade = 0.05f, kYebisFrame = 1.0f / 60.0f;

inline float Amount(float per_frame, float rate) { return per_frame * kSlowest / rate; }

inline float WallShare(float kept, float rate) {
    return LANTERN_FRAME_RATE_PICK(16, kept, float(std::pow(double(kept), double(kSlowest) / double(rate))));
}

inline float AiGcTick(float rate) { return LANTERN_FRAME_RATE_PICK(17, kAiGcTick, Amount(kAiGcTick, rate)); }

inline float Fade(float sign, float rate) { return LANTERN_FRAME_RATE_PICK(18, sign * kFade, Amount(sign * kFade, rate)); }

inline float RemoteRate(float rate) { return LANTERN_FRAME_RATE_PICK(19, kFramesPerSecond, PerSecond(kFramesPerSecond, rate)); }

inline float YebisFrame(float rate) { return LANTERN_FRAME_RATE_PICK(20, kYebisFrame, Amount(kYebisFrame, rate)); }

inline float UncappedLimit(unsigned refresh) {
    if (LANTERN_FRAME_RATE_PICK(7, true, refresh < unsigned(kLowestRate))) return LANTERN_FRAME_RATE_PICK(15, float(kHighestRefresh), kNoDisplayRate);
    return float(std::min(refresh, unsigned(LANTERN_FRAME_RATE_PICK(8, 100000, kHighestRefresh))));
}

inline float Target(bool uncapped, int fps, int limit, unsigned refresh) {
    if (uncapped)
        return limit >= kLowestRate && limit <= LANTERN_FRAME_RATE_PICK(1, 100000, kHighestRate) ? float(limit)
                                                                                              : UncappedLimit(refresh);
    return fps >= kLowestRate && fps <= kHighestRate ? float(fps) : kFixedFallback;
}

inline bool CapsToRefresh(bool uncapped_vblank, bool immediate, bool kept, unsigned limit, unsigned refresh) {
    (void)immediate;
    if (!uncapped_vblank || kept || refresh < unsigned(kLowestRate)) return false;
    if (LANTERN_FRAME_RATE_PICK(9, immediate, false)) return false;
    return limit == 0 || limit > refresh;
}

inline float StepRate(float frame, float target) {
    if (!(frame > 0.0f) || !std::isfinite(frame)) return 0.0f;
    return std::clamp(1.0f / frame, LANTERN_FRAME_RATE_PICK(2, 1.0f, kSlowest),
                      LANTERN_FRAME_RATE_PICK(3, std::max(1.0f / frame, target), target));
}

inline bool WorldFollows(bool uncapped, bool on) {
    (void)uncapped;
    return LANTERN_FRAME_RATE_PICK(4, !uncapped && on, on);
}

inline float WorldStep(bool follows, float frame, float shortest) {
    if (!follows) return std::min(frame, kListWorldStep);
    return std::min(std::max(frame, LANTERN_FRAME_RATE_PICK(5, 0.0f, shortest)), kLongestStep);
}

inline float MainStep(float frame, float shortest) {
    return std::min(std::max(frame, shortest), kLongestStep);
}

inline float GameFrame(float measured, float pacer_target) {
    return std::max(measured, pacer_target);
}

inline float PacerTarget(bool uncapped, float target, float own) {
    (void)uncapped;
    (void)own;
    if (LANTERN_FRAME_RATE_PICK(6, uncapped, false)) return own;
    return 1.0f / target;
}
}
