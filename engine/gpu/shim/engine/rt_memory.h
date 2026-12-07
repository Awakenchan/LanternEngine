// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstdint>

namespace BbEngine::RtMemory {
using u64 = std::uint64_t;

inline constexpr u64 kMiB = u64(1) << 20;
inline constexpr u64 kScratchMax = 192 * kMiB;
inline constexpr u64 kScratchStart = 32 * kMiB;
inline constexpr u64 kScratchStep = 16 * kMiB;
inline constexpr u64 kWindowFrames = 600;
inline constexpr u64 kPositions = 128 * kMiB;
inline constexpr u64 kSmallPositions = 64 * kMiB;
inline constexpr u64 kSmallVramBelow = 7680 * kMiB;

#ifdef LANTERN_RT_MEMORY_MUTANTS
enum class Mutant : std::uint8_t { None, OnByDefault, GrowPastMax, GrowNotRounded, ShrinkEarly, ShrinkBelowStart,
                                   ShrinkWithoutMargin, ShrinkWhenBusy, SmallAlways, FitIgnored, StartAtMax, kCount };
inline Mutant selected_mutant = Mutant::None;
inline bool Mutated(Mutant mutant) {
    return selected_mutant == mutant;
}
#define LANTERN_RT_MEMORY_MUTATED(name) Mutated(Mutant::name)
#else
#define LANTERN_RT_MEMORY_MUTATED(name) false
#endif

inline bool Enabled(const char* text) {
    if (LANTERN_RT_MEMORY_MUTATED(OnByDefault)) return !text || text[0] != '0';
    return text && text[0] == '1';
}

inline u64 RoundUp(u64 bytes) {
    if (LANTERN_RT_MEMORY_MUTATED(GrowNotRounded)) return bytes;
    return (bytes + kScratchStep - 1) / kScratchStep * kScratchStep;
}

inline u64 ScratchStart(bool fit) {
    if (LANTERN_RT_MEMORY_MUTATED(StartAtMax)) return kScratchMax;
    return fit ? kScratchStart : kScratchMax;
}

inline u64 PositionsBytes(bool fit, u64 budget) {
    if (LANTERN_RT_MEMORY_MUTATED(FitIgnored)) fit = true;
    if (!fit) return kPositions;
    if (LANTERN_RT_MEMORY_MUTATED(SmallAlways)) return kSmallPositions;
    return budget != 0 && budget < kSmallVramBelow ? kSmallPositions : kPositions;
}

inline u64 NextScratch(u64 capacity, u64 wanted, u64 peak, u64 window_frames) {
    if (wanted > capacity) {
        const u64 grown = RoundUp(wanted);
        if (LANTERN_RT_MEMORY_MUTATED(GrowPastMax)) return grown;
        return std::max(capacity, std::min(kScratchMax, grown));
    }
    if (window_frames < kWindowFrames && !LANTERN_RT_MEMORY_MUTATED(ShrinkEarly)) return capacity;
    const bool quiet = LANTERN_RT_MEMORY_MUTATED(ShrinkWhenBusy) ? peak * 2 <= capacity : peak * 4 <= capacity;
    if (!quiet || capacity <= kScratchStart) return capacity;
    const u64 keep = RoundUp(LANTERN_RT_MEMORY_MUTATED(ShrinkWithoutMargin) ? peak : peak * 2);
    if (LANTERN_RT_MEMORY_MUTATED(ShrinkBelowStart)) return std::min(capacity, keep);
    return std::min(capacity, std::max(kScratchStart, keep));
}
}

#undef LANTERN_RT_MEMORY_MUTATED
