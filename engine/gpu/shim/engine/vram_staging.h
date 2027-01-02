// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace BbEngine::VramStaging {
using u64 = std::uint64_t;

inline constexpr u64 kMiB = u64(1) << 20;
inline constexpr u64 kKeep = 1024 * kMiB;
inline constexpr u64 kFloor = 256 * kMiB;
inline constexpr u64 kWindowsApuFloor = 128 * kMiB;
inline constexpr u64 kSmallVramBelow = 7680 * kMiB;
inline constexpr u64 kQuietFrames = 60;
inline constexpr std::uint32_t kSettleSeconds = 30;
inline constexpr std::uint32_t kPaceSeconds = 2;

#ifdef LANTERN_VRAM_STAGING_MUTANTS
enum class Mutant : std::uint8_t { None, OnByDefault, BusyTaken, HeldTaken, RecentTaken, NewestFirst, KeepIgnored,
                                   NvidiaReturns, LargeCardReturns, ApuEverywhere, KeepAlwaysFloor, SettleIgnored,
                                   NoPace, ApuFloorIgnored, SettledWithoutLoad, KeptTrimmedIdle, QuickTrimEverywhere, kCount };
inline Mutant selected_mutant = Mutant::None;
inline bool Mutated(Mutant mutant) {
    return selected_mutant == mutant;
}
#define LANTERN_VRAM_STAGING_MUTATED(name) Mutated(Mutant::name)
#else
#define LANTERN_VRAM_STAGING_MUTATED(name) false
#endif

inline bool Enabled(const char* text) {
    if (LANTERN_VRAM_STAGING_MUTATED(OnByDefault)) return !text || text[0] != '0';
    return text && text[0] == '1';
}

inline bool QuickTrim(const char* text, bool low_vram_amd) {
    if (text && text[0]) return text[0] != '0';
    if (LANTERN_VRAM_STAGING_MUTATED(QuickTrimEverywhere)) return true;
    return low_vram_amd;
}

inline bool IdleTrim(bool keep_on, bool device_local) {
    if (LANTERN_VRAM_STAGING_MUTATED(KeptTrimmedIdle)) return true;
    return !(keep_on && device_local);
}

inline bool SmallCard(u64 budget) {
    if (LANTERN_VRAM_STAGING_MUTATED(LargeCardReturns)) return true;
    return budget != 0 && budget < kSmallVramBelow;
}

inline bool Returns(bool integrated, bool windows, u64 budget, bool nvidia) {
    if (integrated) return windows || LANTERN_VRAM_STAGING_MUTATED(ApuEverywhere);
    return SmallCard(budget) && (!nvidia || LANTERN_VRAM_STAGING_MUTATED(NvidiaReturns));
}

inline u64 Keep(bool returns, bool windows_apu) {
    if (LANTERN_VRAM_STAGING_MUTATED(KeepAlwaysFloor)) return kFloor;
    if (!returns) return kKeep;
    return windows_apu && !LANTERN_VRAM_STAGING_MUTATED(ApuFloorIgnored) ? kWindowsApuFloor : kFloor;
}

inline bool Settled(std::uint32_t now, std::uint32_t last_loading_second, bool loading) {
    if (LANTERN_VRAM_STAGING_MUTATED(SettleIgnored)) return true;
    if (last_loading_second == 0 && !LANTERN_VRAM_STAGING_MUTATED(SettledWithoutLoad)) return false;
    return !loading && now - last_loading_second >= kSettleSeconds;
}

inline bool GiveNow(bool returns, bool settled, std::uint32_t now, std::uint32_t last_given_second) {
    if (!returns) return true;
    if (!settled) return false;
    return now - last_given_second >= kPaceSeconds || LANTERN_VRAM_STAGING_MUTATED(NoPace);
}

struct Entry {
    u64 bytes = 0;
    u64 last_used_frame = 0;
    bool held = false;
    bool gpu_done = false;
};

inline bool Free(const Entry& e, u64 frame) {
    if (e.held && !LANTERN_VRAM_STAGING_MUTATED(HeldTaken)) return false;
    if (frame - e.last_used_frame < kQuietFrames && !LANTERN_VRAM_STAGING_MUTATED(RecentTaken)) return false;
    return e.gpu_done || LANTERN_VRAM_STAGING_MUTATED(BusyTaken);
}

inline std::vector<std::size_t> OverKeep(std::span<const Entry> entries, u64 keep, u64 frame) {
    std::vector<std::size_t> free;
    u64 free_bytes = 0;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (!Free(entries[i], frame)) continue;
        free.push_back(i);
        free_bytes += entries[i].bytes;
    }
    std::stable_sort(free.begin(), free.end(), [&](std::size_t a, std::size_t b) {
        if (LANTERN_VRAM_STAGING_MUTATED(NewestFirst)) return entries[a].last_used_frame > entries[b].last_used_frame;
        return entries[a].last_used_frame < entries[b].last_used_frame;
    });
    if (LANTERN_VRAM_STAGING_MUTATED(KeepIgnored)) keep = 0;
    std::vector<std::size_t> gone;
    for (const std::size_t i : free) {
        if (free_bytes <= keep) break;
        gone.push_back(i);
        free_bytes -= entries[i].bytes;
    }
    std::sort(gone.begin(), gone.end());
    return gone;
}
}

#undef LANTERN_VRAM_STAGING_MUTATED
