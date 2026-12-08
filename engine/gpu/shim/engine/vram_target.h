// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>

namespace BbEngine::VramTarget {
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr u64 kMiB = u64(1) << 20;
inline constexpr u32 kWindowSeconds = 60;
inline constexpr u64 kMinMargin = 384 * kMiB;
inline constexpr u64 kMarginDivisor = 8;
inline constexpr u64 kFloor = 1536 * kMiB;
inline constexpr u64 kCapPercent = 50;
inline constexpr u32 kWritebacksPerSecond = 2;

#ifdef LANTERN_VRAM_TARGET_MUTANTS
enum class Mutant : std::uint8_t { None, NoFloor, NoCap, NoMargin, NoWindowMax, OverrideIgnored, ZeroNotOff,
                                   PromoteOverTarget, ReleaseBelowTarget, ReleaseRecent, NoWritebackCap,
                                   UnusedChunksCounted, ImageIdleKept, DataUnlimited, kCount };
inline Mutant selected_mutant = Mutant::None;
inline bool Mutated(Mutant mutant) {
    return selected_mutant == mutant;
}
#define LANTERN_VRAM_TARGET_MUTATED(name) Mutated(Mutant::name)
#else
#define LANTERN_VRAM_TARGET_MUTATED(name) false
#endif

enum class Mode : std::uint8_t { Auto, Off, Fixed };

struct Setting {
    Mode mode = Mode::Auto;
    u64 bytes = 0;
};

inline Setting ParseSetting(const char* text) {
    if (!text || !text[0] || (text[0] < '0' || text[0] > '9')) return {};
    const u64 mib = std::strtoull(text, nullptr, 10);
    if (mib == 0 && !LANTERN_VRAM_TARGET_MUTATED(ZeroNotOff)) return {Mode::Off, 0};
    if (LANTERN_VRAM_TARGET_MUTATED(OverrideIgnored)) return {};
    return {mib == 0 ? Mode::Auto : Mode::Fixed, mib * kMiB};
}

struct Limits {
    u64 floor = 0;
    u64 cap = 0;
};

inline Limits AutoLimits(u64 budget) {
    Limits limits;
    limits.cap = LANTERN_VRAM_TARGET_MUTATED(NoCap) ? ~u64(0) : budget / 100 * kCapPercent;
    limits.floor = LANTERN_VRAM_TARGET_MUTATED(NoFloor) ? 0 : std::min(kFloor, budget / 100 * kCapPercent);
    return limits;
}

inline u64 Margin(u64 working_set) {
    if (LANTERN_VRAM_TARGET_MUTATED(NoMargin)) return 0;
    return std::max(kMinMargin, working_set / kMarginDivisor);
}

inline u64 AutoTarget(u64 working_set, u64 budget) {
    if (budget == 0) return 0;
    const Limits limits = AutoLimits(budget);
    return std::min(std::max(working_set + Margin(working_set), limits.floor), limits.cap);
}

inline u64 Resolve(const Setting& setting, u64 working_set, u64 budget) {
    switch (setting.mode) {
    case Mode::Off:
        return 0;
    case Mode::Fixed:
        return setting.bytes;
    case Mode::Auto:
        break;
    }
    return AutoTarget(working_set, budget);
}

inline u64 WorkingSet(u64 used, u64 idle_bytes) {
    return used > idle_bytes ? used - idle_bytes : 0;
}

struct GameData {
    u64 allocated = 0;
    u64 active = 0;
    u64 limit = ~u64(0);
};

inline u64 WorkingSetInPlace(u64 used, u64 image_idle, const GameData& data) {
    const u64 allocated = LANTERN_VRAM_TARGET_MUTATED(UnusedChunksCounted) ? 0 : data.allocated;
    u64 rest = used > allocated ? used - allocated : 0;
    if (!LANTERN_VRAM_TARGET_MUTATED(ImageIdleKept)) rest = rest > image_idle ? rest - image_idle : 0;
    if (LANTERN_VRAM_TARGET_MUTATED(UnusedChunksCounted)) return rest;
    const u64 limit = LANTERN_VRAM_TARGET_MUTATED(DataUnlimited) ? ~u64(0) : data.limit;
    return rest + std::min(std::min(data.active, data.allocated), limit);
}

class Window {
public:
    void Note(u32 now, u64 bytes) {
        Slot& slot = slots[now % slots.size()];
        if (slot.second != now) slot = {now, 0};
        slot.bytes = std::max(slot.bytes, bytes);
        latest = bytes;
    }

    u64 Max(u32 now) const {
        if (LANTERN_VRAM_TARGET_MUTATED(NoWindowMax)) return latest;
        u64 most = 0;
        for (const Slot& slot : slots) {
            if (slot.second != 0 && now - slot.second < kWindowSeconds) most = std::max(most, slot.bytes);
        }
        return most;
    }

private:
    struct Slot {
        u32 second = 0;
        u64 bytes = 0;
    };
    std::array<Slot, kWindowSeconds> slots{};
    u64 latest = 0;
};

inline bool Over(u64 used, u64 target) {
    if (target == 0) return false;
    return used >= target || LANTERN_VRAM_TARGET_MUTATED(ReleaseBelowTarget);
}

inline bool MayRelease(u64 used, u64 target, u32 idle_seconds) {
    if (!Over(used, target)) return false;
    return idle_seconds >= kWindowSeconds || LANTERN_VRAM_TARGET_MUTATED(ReleaseRecent);
}

inline u64 PromoteGap(u64 target) {
    return std::max(kMinMargin, target / (kMarginDivisor + 1));
}

inline u64 PromoteRoom(u64 used, u64 target) {
    if (target == 0 || LANTERN_VRAM_TARGET_MUTATED(PromoteOverTarget)) return ~u64(0);
    const u64 gap = PromoteGap(target);
    return used + gap < target ? target - gap - used : 0;
}

inline u64 PromoteLimit(bool under_target_only, u64 used, u64 target) {
    return under_target_only ? PromoteRoom(used, target) : ~u64(0);
}

class WritebackRate {
public:
    bool Take(u32 now) {
        if (now != second) {
            second = now;
            taken = 0;
        }
        if (taken >= kWritebacksPerSecond && !LANTERN_VRAM_TARGET_MUTATED(NoWritebackCap)) return false;
        ++taken;
        return true;
    }

private:
    u32 second = 0;
    u32 taken = 0;
};
}

#undef LANTERN_VRAM_TARGET_MUTATED
