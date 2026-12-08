// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

#ifdef LANTERN_RT_LIVE_MUTANTS
namespace Vulkan::RtLive {
inline int g_mutant = 0;
}
#define LANTERN_RT_LIVE_PICK(n, wrong, right) (::Vulkan::RtLive::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_RT_LIVE_PICK(n, wrong, right) (right)
#endif

namespace Vulkan::RtLive {

inline constexpr std::uint32_t OffHoldFrames = 8;
inline constexpr std::uint32_t DrainFrames = 2;
inline constexpr std::uint32_t RetryFrames = 300;
inline constexpr std::uint32_t MaxEnableFailures = 4;
inline constexpr std::uint32_t NoRetry = UINT32_MAX;

enum class Action : std::uint8_t { None, Enable, StopCapture, ResumeCapture, Disable };

struct State {
    bool enabled = false;
    bool capturing = false;
    std::uint32_t off_frames = 0;
    std::uint32_t drain_frames = 0;
    std::uint32_t retry_wait = 0;
    std::uint32_t failures = 0;
};

inline bool SceneWanted(bool ray_tracing, bool path_tracing, bool path_tracing_blocked) {
    return ray_tracing || LANTERN_RT_LIVE_PICK(1, path_tracing, path_tracing && !path_tracing_blocked);
}

inline std::uint32_t RetryWait(std::uint32_t failures) {
    if (failures >= LANTERN_RT_LIVE_PICK(10, MaxEnableFailures + 1, MaxEnableFailures)) {
        return NoRetry;
    }
    return RetryFrames << LANTERN_RT_LIVE_PICK(11, 0u, failures - 1);
}

inline Action Next(State& state, bool wanted, bool available, bool capture_released) {
    if (state.retry_wait > 0 && state.retry_wait != NoRetry) {
        --state.retry_wait;
    }
    const bool want = LANTERN_RT_LIVE_PICK(2, wanted, wanted && available);
    if (want) {
        state.off_frames = 0;
        if (state.enabled) {
            return state.capturing ? Action::None : Action::ResumeCapture;
        }
        return state.retry_wait > LANTERN_RT_LIVE_PICK(3, 1u, 0u) ? Action::None : Action::Enable;
    }
    if (!state.enabled) {
        state.off_frames = 0;
        state.retry_wait = 0;
        state.failures = LANTERN_RT_LIVE_PICK(12, state.failures, 0u);
        return Action::None;
    }
    if (state.capturing) {
        return ++state.off_frames < LANTERN_RT_LIVE_PICK(4, 1u, OffHoldFrames) ? Action::None : Action::StopCapture;
    }
    if (!LANTERN_RT_LIVE_PICK(13, true, capture_released)) {
        state.drain_frames = 0;
        return Action::None;
    }
    return ++state.drain_frames < LANTERN_RT_LIVE_PICK(14, 1u, DrainFrames) ? Action::None : Action::Disable;
}

inline void Enabled(State& state, bool ok) {
    state.enabled = LANTERN_RT_LIVE_PICK(5, true, ok);
    state.capturing = ok;
    state.off_frames = 0;
    state.drain_frames = 0;
    state.failures = ok ? 0u : state.failures + 1;
    state.retry_wait = ok ? 0u : RetryWait(state.failures);
}

inline void CaptureStopped(State& state) {
    state.capturing = false;
    state.off_frames = 0;
    state.drain_frames = 0;
}

inline void CaptureResumed(State& state) {
    state.capturing = true;
    state.drain_frames = 0;
}

inline void Disabled(State& state) {
    state.enabled = LANTERN_RT_LIVE_PICK(6, true, false);
    state.capturing = false;
    state.off_frames = 0;
    state.drain_frames = 0;
}

inline bool PlainWhileCompiling(bool capture_ready, bool plain_ready) {
    return !LANTERN_RT_LIVE_PICK(8, false, capture_ready) && LANTERN_RT_LIVE_PICK(7, true, plain_ready);
}

inline bool CaptureBindable(bool capture_pipeline, bool capture_set) {
    return !capture_pipeline || LANTERN_RT_LIVE_PICK(9, true, capture_set);
}

inline constexpr int kMutants = 14;

}
