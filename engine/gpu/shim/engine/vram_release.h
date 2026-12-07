// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <unordered_map>

namespace BbEngine::VramRelease {
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr u32 kSharedPressureSeconds = 10;
inline constexpr u32 kThrashWindowSeconds = 30;
inline constexpr u32 kThrashKeepSeconds = 120;
inline constexpr std::size_t kThrashEntriesCap = std::size_t(1) << 16;
inline constexpr u32 kPromoteHoldSeconds = 5;
inline constexpr u64 kPromoteBytesPerSecond = u64(128) << 20;

#ifdef LANTERN_VRAM_RELEASE_MUTANTS
enum class Mutant : std::uint8_t { None, NoSharedPressure, PromoteUnderPressure, NoThrashKeep, KeepAtCritical,
                                   ThrashWindowForever, NoStaleDrop, NoPromoteCap, KeyWithoutShape, kCount };
inline Mutant selected_mutant = Mutant::None;
inline bool Mutated(Mutant mutant) {
    return selected_mutant == mutant;
}
#define LANTERN_VRAM_RELEASE_MUTATED(name) Mutated(Mutant::name)
#else
#define LANTERN_VRAM_RELEASE_MUTATED(name) false
#endif

inline int SharedLevel(int level, u32 now, u32 image_pressure_second) {
    if (image_pressure_second == 0 || LANTERN_VRAM_RELEASE_MUTATED(NoSharedPressure)) return level;
    if (now - image_pressure_second >= kSharedPressureSeconds) return level;
    return std::max(level, 1);
}

inline bool PromoteNow(int level) {
    return level == 0 || LANTERN_VRAM_RELEASE_MUTATED(PromoteUnderPressure);
}

inline bool PromoteStale(u32 since, u32 now) {
    return now - since >= kPromoteHoldSeconds && !LANTERN_VRAM_RELEASE_MUTATED(NoStaleDrop);
}

class PromoteRate {
public:
    u64 Room(u32 now) {
        if (now != second) {
            second = now;
            spent = 0;
        }
        if (LANTERN_VRAM_RELEASE_MUTATED(NoPromoteCap)) return ~u64(0);
        return spent >= kPromoteBytesPerSecond ? 0 : kPromoteBytesPerSecond - spent;
    }

    void Spend(u64 bytes) {
        spent += bytes;
    }

private:
    u32 second = 0;
    u64 spent = 0;
};

struct ImageShape {
    u64 guest_address = 0;
    u64 guest_size = 0;
    u32 format = 0;
    u32 width = 0;
    u32 height = 0;
    u32 depth = 0;
    u32 tile_mode = 0;
    u32 levels = 0;
    u32 layers = 0;
};

inline u64 ImageKey(const ImageShape& shape) {
    u64 key = shape.guest_address * 0x9E3779B97F4A7C15ull;
    const bool whole = !LANTERN_VRAM_RELEASE_MUTATED(KeyWithoutShape);
    for (const u64 part : {shape.guest_size, u64(shape.format), whole ? u64(shape.width) : 0, whole ? u64(shape.height) : 0,
                           whole ? u64(shape.depth) : 0, whole ? u64(shape.tile_mode) : 0, whole ? u64(shape.levels) : 0,
                           whole ? u64(shape.layers) : 0}) {
        key ^= part * 0xC2B2AE3D27D4EB4Full + 0x632BE59BD9B4E019ull + (key << 6) + (key >> 2);
    }
    return key;
}

class ThrashGuard {
public:
    void Evicted(u64 key, u32 now) {
        if (evicted.size() >= kThrashEntriesCap) Prune(now);
        if (evicted.size() < kThrashEntriesCap) evicted[key] = now;
    }

    bool Uploaded(u64 key, u32 now) {
        const auto it = evicted.find(key);
        if (it == evicted.end()) return false;
        const bool thrash = now - it->second < kThrashWindowSeconds || LANTERN_VRAM_RELEASE_MUTATED(ThrashWindowForever);
        evicted.erase(it);
        if (thrash) {
            ++thrashes;
            if (!LANTERN_VRAM_RELEASE_MUTATED(NoThrashKeep) && keep.size() < kThrashEntriesCap) {
                keep[key] = now + kThrashKeepSeconds;
            }
        }
        return thrash;
    }

    bool Keep(u64 key, u32 now, bool critical) const {
        if (critical && !LANTERN_VRAM_RELEASE_MUTATED(KeepAtCritical)) return false;
        const auto it = keep.find(key);
        return it != keep.end() && now < it->second;
    }

    void Prune(u32 now) {
        std::erase_if(evicted, [&](const auto& entry) { return now - entry.second >= kThrashWindowSeconds; });
        std::erase_if(keep, [&](const auto& entry) { return now >= entry.second; });
    }

    u64 Thrashes() const {
        return thrashes;
    }

    std::size_t KeptKeys() const {
        return keep.size();
    }

private:
    std::unordered_map<u64, u32> evicted;
    std::unordered_map<u64, u32> keep;
    u64 thrashes = 0;
};
}

#undef LANTERN_VRAM_RELEASE_MUTATED
