// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

namespace BbEngine::VramReturn {
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr u64 kMiB = u64(1) << 20;
inline constexpr u32 kDefaultCleanupSeconds = 60;
inline constexpr u32 kPlayScanSeconds = 2;
inline constexpr u32 kLoadingScanSeconds = 2;
inline constexpr u64 kPlayScanBytes = 32 * kMiB;
inline constexpr u64 kLoadingScanBytes = 256 * kMiB;
inline constexpr u64 kRoomWalkPerCap = 4;
inline constexpr u32 kUiIdleSeconds = 120;
inline constexpr u32 kUiLoadingScanSeconds = 1;

#ifdef LANTERN_VRAM_RETURN_MUTANTS
enum class Mutant : std::uint8_t { None, NoScanThrottle, NoCap, LoadingCapInPlay, ReturnAtCleanupMinusOne, ReturnWhileTight,
                                   CleanupZeroStillReturns, WalkUncapped, IneligibleNeverRechecked, UiInPlay, UiNoIdle, UiKeepsInUse,
                                   UiFreesLiveArt, EvictGpuWritten, EvictDuringDma, InPlaceGpuWritten, KeepHomeless, kCount };
inline Mutant selected_mutant = Mutant::None;
inline bool Mutated(Mutant mutant) {
    return selected_mutant == mutant;
}
#define LANTERN_VRAM_RETURN_MUTATED(name) Mutated(Mutant::name)
#else
#define LANTERN_VRAM_RETURN_MUTATED(name) false
#endif

struct RoomScan {
    bool due = false;
    u32 idle_seconds = 0;
    u64 cap_blocks = 0;
    u64 walk_blocks = 0;
};

inline RoomScan PlanRoomScan(int level, u32 cleanup_seconds, u32 vram_idle_seconds, u32 now, u32 last_scan, bool loading,
                             u64 block_size) {
    RoomScan scan;
    if (level != 0 && !LANTERN_VRAM_RETURN_MUTATED(ReturnWhileTight)) return scan;
    if ((cleanup_seconds == 0 || vram_idle_seconds == 0 || block_size == 0) &&
        !LANTERN_VRAM_RETURN_MUTATED(CleanupZeroStillReturns)) {
        return scan;
    }
    const u32 every = loading ? kLoadingScanSeconds : kPlayScanSeconds;
    if (now - last_scan < every && !LANTERN_VRAM_RETURN_MUTATED(NoScanThrottle)) return scan;
    scan.due = true;
    scan.idle_seconds = cleanup_seconds > vram_idle_seconds ? cleanup_seconds : vram_idle_seconds;
    if (LANTERN_VRAM_RETURN_MUTATED(ReturnAtCleanupMinusOne)) scan.idle_seconds -= 1;
    const u64 bytes = loading || LANTERN_VRAM_RETURN_MUTATED(LoadingCapInPlay) ? kLoadingScanBytes : kPlayScanBytes;
    scan.cap_blocks = LANTERN_VRAM_RETURN_MUTATED(NoCap) ? ~u64(0) : (block_size ? bytes / block_size : 0);
    scan.walk_blocks = LANTERN_VRAM_RETURN_MUTATED(WalkUncapped) || LANTERN_VRAM_RETURN_MUTATED(NoCap)
                           ? ~u64(0)
                           : scan.cap_blocks * kRoomWalkPerCap;
    return scan;
}

enum class Fate : std::uint8_t { InPlace, CopyBack, Evict, Stay };

inline Fate RoomFate(bool has_home, bool gpu_written, bool shaders_read_directly) {
    if (has_home) {
        return gpu_written && !LANTERN_VRAM_RETURN_MUTATED(InPlaceGpuWritten) ? Fate::CopyBack : Fate::InPlace;
    }
    if (gpu_written && !LANTERN_VRAM_RETURN_MUTATED(EvictGpuWritten)) return Fate::Stay;
    if (shaders_read_directly && !LANTERN_VRAM_RETURN_MUTATED(EvictDuringDma)) return Fate::Stay;
    if (LANTERN_VRAM_RETURN_MUTATED(KeepHomeless)) return Fate::Stay;
    return Fate::Evict;
}

inline bool IdleFor(u32 now, u32 last_use, u32 idle_seconds) {
    return now - last_use >= idle_seconds;
}

inline bool KnownIneligible(bool marked, u32 marked_use, u32 use) {
    if (LANTERN_VRAM_RETURN_MUTATED(IneligibleNeverRechecked)) return marked;
    return marked && marked_use == use;
}

inline bool UiScanDue(bool loading, u32 now, u32 last_scan) {
    if (!loading && !LANTERN_VRAM_RETURN_MUTATED(UiInPlay)) return false;
    return now - last_scan >= kUiLoadingScanSeconds;
}

inline bool UiMayFree(u32 now, u32 last_use, bool in_use, bool source_cached, u32 area_start) {
    if (in_use && !LANTERN_VRAM_RETURN_MUTATED(UiKeepsInUse)) return false;
    if (LANTERN_VRAM_RETURN_MUTATED(UiNoIdle)) return true;
    if (!IdleFor(now, last_use, kUiIdleSeconds)) return false;
    if (LANTERN_VRAM_RETURN_MUTATED(UiFreesLiveArt)) return true;
    return !source_cached || last_use < area_start;
}
}

#undef LANTERN_VRAM_RETURN_MUTATED
