// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

namespace BbEngine::VramHeap {
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr u64 kMiB = u64(1) << 20;
inline constexpr u64 kOldBlockBytes = 64 * kMiB;
inline constexpr u64 kBlockBytes = 256 * kMiB;
inline constexpr u32 kOldEmptySeconds = 5;
inline constexpr u32 kEmptySeconds = 10;
inline constexpr u32 kFreeGapSeconds = 2;
inline constexpr u64 kGrowBackoffMs = 1000;
inline constexpr u64 kSpareBackoffMs = 10000;
inline constexpr u64 kSmallVramBelow = 7680 * kMiB;

#ifdef LANTERN_VRAM_HEAP_MUTANTS
enum class Mutant : std::uint8_t { None, OldBlockSize, HeapBlockAlways, EmptyAtFive, NoFreeGap, ShortStillWaits,
                                   GrowWithoutBackoff, SpareOnSmallCard, SpareWithoutBackoff, UnknownBudgetSmall,
                                   OnByDefault, kCount };
inline Mutant selected_mutant = Mutant::None;
inline bool Mutated(Mutant mutant) {
    return selected_mutant == mutant;
}
#define LANTERN_VRAM_HEAP_MUTATED(name) Mutated(Mutant::name)
#else
#define LANTERN_VRAM_HEAP_MUTATED(name) false
#endif

inline bool Enabled(const char* text) {
    if (LANTERN_VRAM_HEAP_MUTATED(OnByDefault)) return !text || text[0] != '0';
    return text && text[0] == '1';
}

inline u64 BlockBytes(bool heap) {
    if (LANTERN_VRAM_HEAP_MUTATED(HeapBlockAlways)) return kBlockBytes;
    if (LANTERN_VRAM_HEAP_MUTATED(OldBlockSize)) return kOldBlockBytes;
    return heap ? kBlockBytes : kOldBlockBytes;
}

inline bool MayFree(bool heap, u32 now, u32 empty_second, u32 last_free_second, bool short_now) {
    if (!heap) return now - empty_second >= kOldEmptySeconds;
    if (short_now && !LANTERN_VRAM_HEAP_MUTATED(ShortStillWaits)) return true;
    const u32 wait = LANTERN_VRAM_HEAP_MUTATED(EmptyAtFive) ? kOldEmptySeconds : kEmptySeconds;
    if (now - empty_second < wait) return false;
    if (LANTERN_VRAM_HEAP_MUTATED(NoFreeGap)) return true;
    return now - last_free_second >= kFreeGapSeconds;
}

inline bool MayGrow(u64 now_ms, u64 refused_ms) {
    if (LANTERN_VRAM_HEAP_MUTATED(GrowWithoutBackoff)) return true;
    return now_ms - refused_ms >= kGrowBackoffMs;
}

inline bool SmallCard(u64 budget) {
    if (budget == 0) return LANTERN_VRAM_HEAP_MUTATED(UnknownBudgetSmall);
    return budget < kSmallVramBelow;
}

inline bool MaySpare(bool heap, u64 budget, u64 now_ms, u64 refused_ms) {
    if (!heap) return true;
    if (SmallCard(budget) && !LANTERN_VRAM_HEAP_MUTATED(SpareOnSmallCard)) return false;
    if (LANTERN_VRAM_HEAP_MUTATED(SpareWithoutBackoff)) return true;
    return now_ms - refused_ms >= kSpareBackoffMs;
}
}

#undef LANTERN_VRAM_HEAP_MUTATED
