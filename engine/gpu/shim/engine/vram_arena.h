// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstdint>

namespace BbEngine::VramArena {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr u64 kMiB = u64(1) << 20;
inline constexpr u32 kRingWindowSeconds = 8;
inline constexpr u32 kRingWrites = 4;
inline constexpr u32 kHotPercent = 80;
inline constexpr u64 kBudgetDivisor = 8;
inline constexpr u64 kBudgetMin = 256 * kMiB;
inline constexpr u64 kBudgetMax = 512 * kMiB;
inline constexpr u64 kReserveDivisor = 12;
inline constexpr u64 kReserveMin = 256 * kMiB;
inline constexpr u64 kReserveMax = 512 * kMiB;

#ifdef LANTERN_VRAM_ARENA_MUTANTS
enum class Mutant : std::uint8_t { None, RingAtFour, WindowNeverResets, PeakForgotten, HotFromAnyUse, ColdIsWarm,
                                   BudgetUnclamped, ReserveUnclamped, OnByDefault, MaskIgnored, AnyImportType,
                                   CoherentIgnored, LaterTypeTaken, StrictByDefault, kCount };
inline Mutant selected_mutant = Mutant::None;
inline bool Mutated(Mutant mutant) {
    return selected_mutant == mutant;
}
#define LANTERN_VRAM_ARENA_MUTATED(name) Mutated(Mutant::name)
#else
#define LANTERN_VRAM_ARENA_MUTATED(name) false
#endif

enum class Heat : u8 { Cold, Warm, Hot, Ring, kCount };

inline constexpr const char* kHeatNames[] = {"cold", "warm", "hot", "rewritten often"};

struct WriteWindow {
    u32 start = 0;
    u8 count = 0;
    u8 peak = 0;

    void Note(u32 now) {
        if (now - start >= kRingWindowSeconds && !LANTERN_VRAM_ARENA_MUTATED(WindowNeverResets)) {
            start = now;
            count = 0;
        }
        if (count < 255) ++count;
        if (!LANTERN_VRAM_ARENA_MUTATED(PeakForgotten)) peak = std::max(peak, count);
    }

    void NewPeriod() {
        peak = 0;
    }
};

inline bool IsRing(u32 peak_writes) {
    if (LANTERN_VRAM_ARENA_MUTATED(RingAtFour)) return peak_writes >= kRingWrites;
    return peak_writes > kRingWrites;
}

inline Heat Classify(u32 seconds_used, u32 period_seconds, u32 peak_writes) {
    if (IsRing(peak_writes)) return Heat::Ring;
    if (seconds_used == 0) return LANTERN_VRAM_ARENA_MUTATED(ColdIsWarm) ? Heat::Warm : Heat::Cold;
    if (LANTERN_VRAM_ARENA_MUTATED(HotFromAnyUse)) return Heat::Hot;
    return u64(seconds_used) * 100 >= u64(period_seconds) * kHotPercent ? Heat::Hot : Heat::Warm;
}

inline u64 Budget(u64 device_budget) {
    if (LANTERN_VRAM_ARENA_MUTATED(BudgetUnclamped)) return device_budget / kBudgetDivisor;
    return std::clamp(device_budget / kBudgetDivisor, kBudgetMin, kBudgetMax);
}

inline u64 Reserve(u64 device_budget) {
    if (LANTERN_VRAM_ARENA_MUTATED(ReserveUnclamped)) return device_budget / kReserveDivisor;
    return std::clamp(device_budget / kReserveDivisor, kReserveMin, kReserveMax);
}

inline bool Enabled(const char* text) {
    if (LANTERN_VRAM_ARENA_MUTATED(OnByDefault)) return !text || text[0] != '0';
    return text && text[0] == '1';
}

inline constexpr u32 kHostVisible = 0x2;
inline constexpr u32 kHostCoherent = 0x4;

enum class Refusal : u8 { None, NoImportType };

struct Driver {
    u32 arena_types = 0;
    u32 chunk_types = 0;
};

inline Refusal StartCheck(const Driver& d) {
    const bool shared = LANTERN_VRAM_ARENA_MUTATED(AnyImportType) ? d.chunk_types != 0
                                                                  : (d.arena_types & d.chunk_types) != 0;
    if (!shared && !LANTERN_VRAM_ARENA_MUTATED(MaskIgnored)) return Refusal::NoImportType;
    return Refusal::None;
}

inline bool StrictImportEnabled(const char* text) {
    if (LANTERN_VRAM_ARENA_MUTATED(StrictByDefault)) return !text || text[0] != '0';
    return text && text[0] == '1';
}

inline u32 ImportType(u32 host_pointer_bits, const u32* type_flags, u32 type_count, bool coherent = true) {
    const u32 want = !coherent || LANTERN_VRAM_ARENA_MUTATED(CoherentIgnored) ? kHostVisible : kHostVisible | kHostCoherent;
    u32 picked = ~0u;
    for (u32 i = 0; i < type_count && i < 32; ++i) {
        if ((host_pointer_bits & (1u << i)) && (type_flags[i] & want) == want) {
            picked = i;
            if (!LANTERN_VRAM_ARENA_MUTATED(LaterTypeTaken)) break;
        }
    }
    return picked;
}

inline u32 ImportMask(u32 host_pointer_bits, const u32* type_flags, u32 type_count) {
    const u32 type = ImportType(host_pointer_bits, type_flags, type_count);
    return type == ~0u ? 0 : 1u << type;
}

inline bool InPlaceAllowed(u32 arena_types, u32 import_mask) {
    Driver d;
    d.arena_types = arena_types;
    d.chunk_types = import_mask;
    return StartCheck(d) == Refusal::None;
}

struct Census {
    u64 bytes[2][u64(Heat::kCount)] = {};

    void Add(bool has_home, Heat heat, u64 size) {
        bytes[has_home ? 1 : 0][u64(heat)] += size;
    }

    u64 Of(Heat heat) const {
        return bytes[0][u64(heat)] + bytes[1][u64(heat)];
    }

    u64 Total() const {
        u64 total = 0;
        for (const auto& row : bytes) {
            for (const u64 v : row) total += v;
        }
        return total;
    }
};
}

#undef LANTERN_VRAM_ARENA_MUTATED
