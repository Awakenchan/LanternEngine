// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <span>

namespace BbEngine::VramCompact {
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr u64 kMiB = u64(1) << 20;
inline constexpr u64 kBytesPerSecond = 32 * kMiB;
inline constexpr u64 kMostUsed = 160 * kMiB;
inline constexpr u64 kRoomOver = 64 * kMiB;
inline constexpr u64 kSpare = 32 * kMiB;
inline constexpr u32 kSettleSeconds = 30;
inline constexpr u32 kQuietSeconds = 30;
inline constexpr u32 kGiveUpSeconds = 30;
inline constexpr u32 kDrainSettleSeconds = 10;
inline constexpr u32 kDrainHoldSeconds = 60;
inline constexpr std::size_t kNone = ~std::size_t(0);

#ifdef LANTERN_VRAM_COMPACT_MUTANTS
enum class Mutant : std::uint8_t { None, OnByDefault, IdleHomedMoves, HotStays, OffMoves, SourceTaken, EmptiestTaken,
                                   FullTaken, Uncapped, CapNeverResets, GpuWrittenInPlace, EvictDuringDma,
                                   EvictGpuWritten, HomelessStays, BeginsLoading, BeginsUnsettled, BeginsBeforeQuiet,
                                   BeginsWithEmpty, NeverStops, FullChunkTaken, RoomUnchecked, SpareUnchecked,
                                   SettledWithoutLoad, DrainNeverEnds, DrainOtherChunk, DrainSettleIgnored, kCount };
inline Mutant selected_mutant = Mutant::None;
inline bool Mutated(Mutant mutant) {
    return selected_mutant == mutant;
}
#define LANTERN_VRAM_COMPACT_MUTATED(name) Mutated(Mutant::name)
#else
#define LANTERN_VRAM_COMPACT_MUTATED(name) false
#endif

inline bool Enabled(const char* text) {
    if (LANTERN_VRAM_COMPACT_MUTATED(OnByDefault)) return !text || text[0] != '0';
    return text && text[0] == '1';
}

enum class Fate : std::uint8_t { Stay, InPlace, CopyBack, Evict, Move };

struct Block {
    bool idle = false;
    bool has_home = false;
    bool gpu_written = false;
    bool shaders_direct = false;
};

inline Fate Evacuate(bool compact, bool vram_full, bool in_use_too, const Block& b) {
    if (b.idle && !LANTERN_VRAM_COMPACT_MUTATED(IdleHomedMoves)) {
        if (b.has_home) {
            return b.gpu_written && !LANTERN_VRAM_COMPACT_MUTATED(GpuWrittenInPlace) ? Fate::CopyBack : Fate::InPlace;
        }
        const bool dma = b.shaders_direct && !LANTERN_VRAM_COMPACT_MUTATED(EvictDuringDma);
        const bool written = b.gpu_written && !LANTERN_VRAM_COMPACT_MUTATED(EvictGpuWritten);
        if (!written && !dma && !LANTERN_VRAM_COMPACT_MUTATED(HomelessStays)) return Fate::Evict;
        return compact ? Fate::Move : Fate::Stay;
    }
    if (compact) {
        if (LANTERN_VRAM_COMPACT_MUTATED(HotStays)) return Fate::Stay;
        return Fate::Move;
    }
    if (LANTERN_VRAM_COMPACT_MUTATED(OffMoves)) return Fate::Move;
    return vram_full || in_use_too ? Fate::InPlace : Fate::Stay;
}

struct Chunk {
    u64 id = 0;
    u64 used = 0;
    u64 free_slots = 0;
};

inline std::size_t PickDestination(std::span<const Chunk> chunks, u64 source) {
    std::size_t best = kNone;
    for (std::size_t i = 0; i < chunks.size(); ++i) {
        const Chunk& c = chunks[i];
        if (c.free_slots == 0 && !LANTERN_VRAM_COMPACT_MUTATED(FullTaken)) continue;
        if (c.id == source && !LANTERN_VRAM_COMPACT_MUTATED(SourceTaken)) continue;
        if (best == kNone) {
            best = i;
            continue;
        }
        const bool better = LANTERN_VRAM_COMPACT_MUTATED(EmptiestTaken) ? c.used < chunks[best].used
                                                                        : c.used > chunks[best].used;
        if (better) best = i;
    }
    return best;
}

inline bool Settled(u32 now, u32 last_loading_second, bool loading, u32 settle_seconds = kSettleSeconds) {
    if (loading && !LANTERN_VRAM_COMPACT_MUTATED(BeginsLoading)) return false;
    if (last_loading_second == 0 && !LANTERN_VRAM_COMPACT_MUTATED(SettledWithoutLoad)) return false;
    return now - last_loading_second >= settle_seconds || LANTERN_VRAM_COMPACT_MUTATED(BeginsUnsettled);
}

inline u32 SettleSeconds(bool drain) {
    return drain && !LANTERN_VRAM_COMPACT_MUTATED(DrainSettleIgnored) ? kDrainSettleSeconds : kSettleSeconds;
}

inline bool Avoided(bool on, u64 chunk, u64 draining, u32 now, u32 since) {
    if (!on) return false;
    if (chunk != draining && !LANTERN_VRAM_COMPACT_MUTATED(DrainOtherChunk)) return false;
    return now - since < kDrainHoldSeconds || LANTERN_VRAM_COMPACT_MUTATED(DrainNeverEnds);
}

inline bool MayBegin(bool settled, bool empty_chunk, u32 now, u32 quiet_until) {
    if (!settled) return false;
    if (empty_chunk && !LANTERN_VRAM_COMPACT_MUTATED(BeginsWithEmpty)) return false;
    return now >= quiet_until || LANTERN_VRAM_COMPACT_MUTATED(BeginsBeforeQuiet);
}

inline bool Takes(u64 source_used, u64 free_elsewhere, u64 free_total, u64 chunk_bytes) {
    if (source_used > kMostUsed && !LANTERN_VRAM_COMPACT_MUTATED(FullChunkTaken)) return false;
    if (free_total < chunk_bytes + kRoomOver && !LANTERN_VRAM_COMPACT_MUTATED(RoomUnchecked)) return false;
    return free_elsewhere >= source_used + kSpare || LANTERN_VRAM_COMPACT_MUTATED(SpareUnchecked);
}

inline bool MustStop(bool settled, u32 now, u32 began) {
    if (LANTERN_VRAM_COMPACT_MUTATED(NeverStops)) return false;
    return !settled || now - began >= kGiveUpSeconds;
}

class Rate {
public:
    u64 Room(u32 now) {
        if (now != second && !LANTERN_VRAM_COMPACT_MUTATED(CapNeverResets)) {
            second = now;
            spent = 0;
        }
        if (LANTERN_VRAM_COMPACT_MUTATED(Uncapped)) return ~u64(0);
        return spent < kBytesPerSecond ? kBytesPerSecond - spent : 0;
    }

    void Spend(u64 bytes) {
        spent += bytes;
    }

private:
    u32 second = 0;
    u64 spent = 0;
};
}

#undef LANTERN_VRAM_COMPACT_MUTATED
