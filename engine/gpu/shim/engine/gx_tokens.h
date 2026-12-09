// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "gx_whole.h"
#include "../bbport_native_calls.h"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>

namespace BbEngine::GxTokens {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

enum class Mode : u8 { Off, On, Compare };
inline constexpr const char* kSwitch = "LANTERN_GX_TOKENS";

inline Mode ModeOf(int value) {
    return value >= 2 ? Mode::Compare : value == 1 ? Mode::On : Mode::Off;
}

inline int ModeNumber(Mode mode) {
    return mode == Mode::Compare ? 2 : mode == Mode::On ? 1 : 0;
}

enum class Mutant : u8 {
    None, TokenIdTruncated, TokenMagicIsBody, RoomOffByOne, IdZeroKept, BlockOverlaps, ClaimTakesHeld, TakeComparesLowWord,
    TakeKeepsSlot, TakeFreesHeld, JudgeIgnoresSequence, JudgeIgnoresRecord, JudgeIgnoresDraw, HeldCountedAsDiffer,
    MissingNotDiffer, OrphanMissed, EndKeepsPending, kCount
};
#ifdef LANTERN_GX_TOKENS_MUTANTS
inline Mutant selected_mutant = Mutant::None;
inline bool Mutated(Mutant mutant) {
    return selected_mutant == mutant;
}
#else
inline constexpr bool Mutated(Mutant) {
    return false;
}
#endif

inline constexpr u32 kTokenWords = 4;
inline constexpr u32 kTokenHeader = 0xC0021000u;
inline constexpr u32 kTokenMagic = 0xbb5f7100u;
inline constexpr u32 kBodyMagic = 0xbb5f7000u;
inline constexpr u64 kIdBlock = 64;
inline constexpr u32 kRingBits = 14;
inline constexpr u64 kRingSlots = u64(1) << kRingBits;

inline std::array<u32, kTokenWords> Token(u64 id) {
    const u32 magic = Mutated(Mutant::TokenMagicIsBody) ? kBodyMagic : kTokenMagic;
    const u32 high = Mutated(Mutant::TokenIdTruncated) ? 0 : static_cast<u32>(id >> 32);
    return {kTokenHeader, magic, static_cast<u32>(id), high};
}

inline bool IsToken(std::span<const u32> packet) {
    return packet.size() >= kTokenWords && packet[0] == kTokenHeader && packet[1] == kTokenMagic;
}

inline u64 IdOf(std::span<const u32> packet) {
    return u64(packet[3]) << 32 | packet[2];
}

inline bool Room(u64 cursor, u64 end) {
    if (!cursor || end < cursor) return false;
    const u64 need = Mutated(Mutant::RoomOffByOne) ? kTokenWords - 1 : kTokenWords;
    return (end - cursor) / 4 >= need;
}

struct IdBlock {
    u64 next = 0;
    u64 end = 0;
};

inline u64 NextId(IdBlock& block, std::atomic<u64>& shared) {
    if (block.next == block.end) {
        const u64 step = Mutated(Mutant::BlockOverlaps) ? kIdBlock / 2 : kIdBlock;
        block.next = shared.fetch_add(step, std::memory_order_relaxed);
        block.end = block.next + kIdBlock;
        if (block.next == 0 && !Mutated(Mutant::IdZeroKept)) ++block.next;
    }
    return block.next++;
}

struct Packed {
    u64 record = 0;
    u64 sequence = 0;
    BbNativeCalls::DrawRecord draw;
};
static_assert(std::is_trivially_copyable_v<Packed>);

enum SlotState : u32 { kFree = 0, kWriting = 1, kReady = 2 };

struct alignas(64) Slot {
    std::atomic<u32> state{kFree};
    u64 id = 0;
    Packed packed;
};

inline std::size_t SlotIndex(u64 id) {
    return static_cast<std::size_t>(id & (kRingSlots - 1));
}

inline bool Claim(Slot& slot) {
    if (Mutated(Mutant::ClaimTakesHeld)) {
        slot.state.store(kWriting, std::memory_order_relaxed);
        return true;
    }
    u32 expected = kFree;
    return slot.state.compare_exchange_strong(expected, kWriting, std::memory_order_acquire, std::memory_order_relaxed);
}

inline void Publish(Slot& slot, u64 id, const Packed& packed) {
    slot.id = id;
    slot.packed = packed;
    slot.state.store(kReady, std::memory_order_release);
}

enum class Lookup : u8 { Taken, Missing, Held, Writing, kCount };
inline constexpr const char* kLookupNames[] = {"taken", "no record (slot free)", "slot held by another draw", "slot still being written"};
static_assert(std::size(kLookupNames) == std::size_t(Lookup::kCount));

inline bool SameId(u64 a, u64 b) {
    return Mutated(Mutant::TakeComparesLowWord) ? static_cast<u32>(a) == static_cast<u32>(b) : a == b;
}

inline Lookup Take(Slot& slot, u64 id, Packed& out) {
    const u32 state = slot.state.load(std::memory_order_acquire);
    if (state == kFree) return Lookup::Missing;
    if (state == kWriting) return Lookup::Writing;
    if (!SameId(slot.id, id)) {
        if (Mutated(Mutant::TakeFreesHeld)) slot.state.store(kFree, std::memory_order_release);
        return Lookup::Held;
    }
    out = slot.packed;
    if (!Mutated(Mutant::TakeKeepsSlot)) slot.state.store(kFree, std::memory_order_release);
    return Lookup::Taken;
}

struct Pending {
    bool open = false;
    Lookup lookup = Lookup::Missing;
    Packed packed;
};

struct Old {
    bool asked = false;
    u64 record = 0;
    u64 sequence = 0;
};

enum class Verdict : u8 { Same, Differs, Missed, Fallback, TokenOnly, NotAsked, Untokened, Neither, kCount };
inline constexpr const char* kVerdictNames[] = {
    "same record", "record differs", "token missed a record the address lookup took", "held slot, the draw falls back",
    "token took a record the address lookup lost", "record not asked for", "record without a token", "neither had a record"};
static_assert(std::size(kVerdictNames) == std::size_t(Verdict::kCount));

inline bool SameDraw(const BbNativeCalls::DrawRecord& a, const BbNativeCalls::DrawRecord& b) {
    return a.kind == b.kind && a.predicate == b.predicate && a.index_count == b.index_count && a.index_offset == b.index_offset &&
           a.index_addr == b.index_addr && a.flags == b.flags && a.base_vertex == b.base_vertex && a.instances == b.instances;
}

inline Verdict Judge(const Pending& token, const Old& old, const BbNativeCalls::DrawRecord& drawn) {
    if (!old.asked) return Verdict::NotAsked;
    if (!token.open) return Verdict::Untokened;
    if (token.lookup == Lookup::Held) return Verdict::Fallback;
    if (token.lookup != Lookup::Taken) return old.record ? Verdict::Missed : Verdict::Neither;
    if (!Mutated(Mutant::JudgeIgnoresDraw) && !SameDraw(token.packed.draw, drawn)) return Verdict::Differs;
    if (!old.record) return Verdict::TokenOnly;
    const bool record = Mutated(Mutant::JudgeIgnoresRecord) || token.packed.record == old.record;
    const bool sequence = Mutated(Mutant::JudgeIgnoresSequence) || token.packed.sequence == old.sequence;
    return record && sequence ? Verdict::Same : Verdict::Differs;
}

enum class Proof : u8 { Same, Differs, Unjudged };

inline Proof ProofOf(Verdict verdict) {
    switch (verdict) {
    case Verdict::Same: return Proof::Same;
    case Verdict::Differs: return Proof::Differs;
    case Verdict::Missed: return Mutated(Mutant::MissingNotDiffer) ? Proof::Unjudged : Proof::Differs;
    case Verdict::Fallback: return Mutated(Mutant::HeldCountedAsDiffer) ? Proof::Differs : Proof::Unjudged;
    default: return Proof::Unjudged;
    }
}

struct Counts {
    u64 draws = 0, tokens = 0, no_room = 0, trace = 0, unstamped = 0, published = 0, held = 0;
    u64 seen = 0, orphan = 0, abandoned = 0;
    u64 lookups[std::size_t(Lookup::kCount)]{};
    u64 verdicts[std::size_t(Verdict::kCount)]{};
};
inline constexpr std::size_t kCountWords = sizeof(Counts) / sizeof(u64);
static_assert(kCountWords * sizeof(u64) == sizeof(Counts));

inline void OnToken(Pending& pending, Counts& c, Lookup lookup, const Packed& packed) {
    if (pending.open && !Mutated(Mutant::OrphanMissed)) ++c.orphan;
    ++c.seen;
    ++c.lookups[std::size_t(lookup)];
    pending.open = true;
    pending.lookup = lookup;
    pending.packed = packed;
}

inline Proof OnRecord(Pending& pending, Counts& c, const Old& old, const BbNativeCalls::DrawRecord& drawn) {
    const Verdict verdict = Judge(pending, old, drawn);
    ++c.verdicts[std::size_t(verdict)];
    if (old.asked) pending.open = false;
    return ProofOf(verdict);
}

inline void OnEnd(Pending& pending, Counts& c) {
    if (!pending.open) return;
    ++c.abandoned;
    if (!Mutated(Mutant::EndKeepsPending)) pending.open = false;
}

inline u64 HardErrors(const Counts& c) {
    return c.lookups[std::size_t(Lookup::Missing)] + c.lookups[std::size_t(Lookup::Writing)];
}

using GxWhole::LineBuilder;

inline std::size_t FormatLine(char* out, std::size_t size, Mode mode, const Counts& c, double seconds) {
    using ull = unsigned long long;
    LineBuilder line(out, size);
    line.Add("GX tokens (LANTERN_GX_TOKENS=%d, %.0f s): %llu draws, %llu tokens written, %llu records put in the ring, %llu held slots",
             ModeNumber(mode), seconds, ull(c.draws), ull(c.tokens), ull(c.published), ull(c.held));
    line.Add("; not written: no room %llu, trace %llu, draw without a record %llu", ull(c.no_room), ull(c.trace), ull(c.unstamped));
    line.Add("; stage A: tokens %llu", ull(c.seen));
    for (std::size_t l = 0; l < std::size_t(Lookup::kCount); ++l) line.Add(", %s %llu", kLookupNames[l], ull(c.lookups[l]));
    line.Add(", orphan %llu, abandoned %llu, hard errors %llu", ull(c.orphan), ull(c.abandoned), ull(HardErrors(c)));
    line.Add("; against the address lookup:");
    for (std::size_t v = 0; v < std::size_t(Verdict::kCount); ++v) line.Add("%s %s %llu", v ? "," : "", kVerdictNames[v], ull(c.verdicts[v]));
    return line.Used();
}
}
