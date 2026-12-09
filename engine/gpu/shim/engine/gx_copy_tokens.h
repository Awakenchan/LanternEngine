// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "gx_whole.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>

namespace BbEngine::GxCopyTokens {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

enum class Mode : u8 { Off, On, Compare };
inline constexpr const char* kSwitch = "LANTERN_GX_COPY_TOKENS";

inline Mode ModeOf(int value) {
    return value >= 2 ? Mode::Compare : value == 1 ? Mode::On : Mode::Off;
}

inline int ModeNumber(Mode mode) {
    return mode == Mode::Compare ? 2 : mode == Mode::On ? 1 : 0;
}

enum class Mutant : u8 {
    None, MagicIsDispatchToken, IdTruncated, RoomOffByOne, CopyBytesUnrounded, CopyGroupsUnrounded, CopySizeWide, FillBytesUnrounded,
    FillGroupsFromBytes, FillOffsetIgnored, DimsYzIgnored, DestinationReadAccepted, SizeIgnored, SourceIgnored, ValueIgnored,
    ValueUnknownAccepted, NotRunJudged, TakeKeepsSlot, TakeIgnoresId, OrphanMissed, CloseKeepsPending, kCount
};
#ifdef LANTERN_GX_COPY_TOKENS_MUTANTS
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
inline constexpr u32 kMagic = 0xbb5f7300u;
inline constexpr u32 kDispatchMagic = 0xbb5f7200u;
inline constexpr u64 kIdBlock = 64;
inline constexpr u32 kRingBits = 10;
inline constexpr u64 kRingSlots = u64(1) << kRingBits;
inline constexpr u32 kValueWords = 4;
inline constexpr u32 kGroupThreads = 64;

inline std::array<u32, kTokenWords> Token(u64 id) {
    const u32 magic = Mutated(Mutant::MagicIsDispatchToken) ? kDispatchMagic : kMagic;
    const u32 high = Mutated(Mutant::IdTruncated) ? 0 : static_cast<u32>(id >> 32);
    return {kTokenHeader, magic, static_cast<u32>(id), high};
}

inline bool IsToken(std::span<const u32> packet) {
    return packet.size() >= kTokenWords && packet[0] == kTokenHeader && packet[1] == kMagic;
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
        block.next = shared.fetch_add(kIdBlock, std::memory_order_relaxed);
        block.end = block.next + kIdBlock;
        if (block.next == 0) ++block.next;
    }
    return block.next++;
}

enum class Kind : u8 { Copy, Fill, kCount };
inline constexpr const char* kKindNames[] = {"copy", "fill"};
static_assert(std::size(kKindNames) == std::size_t(Kind::kCount));

struct Record {
    Kind kind = Kind::Copy;
    u64 dst = 0;
    u64 src = 0;
    u64 bytes = 0;
    u32 groups = 0;
    std::array<u32, kValueWords> value{};
    u64 caller = 0;
};
static_assert(std::is_trivially_copyable_v<Record>);

inline Record Copy(u64 dst, u64 src, u64 size, u64 caller) {
    Record r;
    r.kind = Kind::Copy;
    r.dst = dst;
    r.src = src;
    const u64 dwords = size >> 2;
    r.bytes = Mutated(Mutant::CopyBytesUnrounded) ? size : Mutated(Mutant::CopySizeWide) ? dwords * 4 : u64(static_cast<u32>(dwords)) * 4;
    r.groups = static_cast<u32>(Mutated(Mutant::CopyGroupsUnrounded) ? dwords / kGroupThreads : (dwords + kGroupThreads - 1) / kGroupThreads);
    r.caller = caller;
    return r;
}

inline Record Fill(u64 memory, u64 offset, u64 bytes, const u32* value, u64 caller) {
    Record r;
    r.kind = Kind::Fill;
    r.dst = memory + (Mutated(Mutant::FillOffsetIgnored) ? 0 : u64(static_cast<u32>(offset)));
    const u64 elements = (bytes + 15) >> 4;
    r.bytes = Mutated(Mutant::FillBytesUnrounded) ? bytes : u64(static_cast<u32>(elements)) * 16;
    r.groups = static_cast<u32>(Mutated(Mutant::FillGroupsFromBytes) ? (bytes + kGroupThreads - 1) / kGroupThreads
                                                                     : (elements + kGroupThreads - 1) / kGroupThreads);
    std::memcpy(r.value.data(), value, sizeof r.value);
    r.caller = caller;
    return r;
}

struct Buffer {
    u64 base = 0;
    u64 size = 0;
    bool written = false;
    bool head_known = false;
    std::array<u32, kValueWords> head{};
};

inline constexpr u32 kPartnerBuffers = 8;
inline constexpr u64 kValueBytes = kValueWords * 4;

struct Partner {
    bool ran = false;
    std::array<u32, 3> dims{};
    u32 count = 0;
    std::array<Buffer, kPartnerBuffers> buffers{};
    void Add(u64 base, u64 size, bool written) {
        if (count < kPartnerBuffers) buffers[count++] = {base, size, written, false, {}};
    }
};

enum Field : u8 { Ran, Dims, Destination, Source, Value, kFields };
inline constexpr const char* kFieldNames[kFields] = {"the pass's dispatch", "the workgroup counts", "the destination buffer",
                                                     "the source buffer", "the fill value"};

struct Verdict {
    std::array<bool, kFields> bad{};
    bool Any() const {
        for (const bool b : bad) {
            if (b) return true;
        }
        return false;
    }
};

inline bool HasBuffer(const Partner& p, u64 base, u64 bytes, bool written) {
    for (u32 i = 0; i < std::min(p.count, kPartnerBuffers); ++i) {
        const Buffer& b = p.buffers[i];
        if (b.base != base) continue;
        if (b.size != bytes && !Mutated(Mutant::SizeIgnored)) continue;
        if (b.written != written && !(written && Mutated(Mutant::DestinationReadAccepted))) continue;
        return true;
    }
    return false;
}

inline bool HasValue(const Partner& p, const std::array<u32, kValueWords>& value) {
    for (u32 i = 0; i < std::min(p.count, kPartnerBuffers); ++i) {
        const Buffer& b = p.buffers[i];
        if (b.written || b.size != kValueBytes) continue;
        if (!b.head_known) {
            if (Mutated(Mutant::ValueUnknownAccepted)) return true;
            continue;
        }
        if (b.head == value) return true;
    }
    return false;
}

inline Verdict Judge(const Record& r, const Partner& p) {
    Verdict v;
    if (!p.ran && !Mutated(Mutant::NotRunJudged)) {
        v.bad[Ran] = true;
        return v;
    }
    const bool yz = Mutated(Mutant::DimsYzIgnored) || (p.dims[1] == 1 && p.dims[2] == 1);
    v.bad[Dims] = p.dims[0] != r.groups || !yz;
    v.bad[Destination] = !HasBuffer(p, r.dst, r.bytes, true);
    if (r.kind == Kind::Copy) v.bad[Source] = !Mutated(Mutant::SourceIgnored) && !HasBuffer(p, r.src, r.bytes, false);
    if (r.kind == Kind::Fill) v.bad[Value] = !Mutated(Mutant::ValueIgnored) && !HasValue(p, r.value);
    return v;
}

enum SlotState : u32 { kFree = 0, kWriting = 1, kReady = 2 };

struct alignas(64) Slot {
    std::atomic<u32> state{kFree};
    u64 id = 0;
    Record record;
};

inline std::size_t SlotIndex(u64 id) {
    return static_cast<std::size_t>(id & (kRingSlots - 1));
}

inline bool Claim(Slot& slot) {
    u32 expected = kFree;
    return slot.state.compare_exchange_strong(expected, kWriting, std::memory_order_acquire, std::memory_order_relaxed);
}

inline void Publish(Slot& slot, u64 id, const Record& record) {
    slot.id = id;
    slot.record = record;
    slot.state.store(kReady, std::memory_order_release);
}

enum class Lookup : u8 { Taken, Missing, Held, Writing, kCount };
inline constexpr const char* kLookupNames[] = {"taken", "no record (slot free)", "slot held by another pass", "slot still being written"};
static_assert(std::size(kLookupNames) == std::size_t(Lookup::kCount));

inline Lookup Take(Slot& slot, u64 id, Record& out) {
    const u32 state = slot.state.load(std::memory_order_acquire);
    if (state == kFree) return Lookup::Missing;
    if (state == kWriting) return Lookup::Writing;
    if (slot.id != id && !Mutated(Mutant::TakeIgnoresId)) return Lookup::Held;
    out = slot.record;
    if (!Mutated(Mutant::TakeKeepsSlot)) slot.state.store(kFree, std::memory_order_release);
    return Lookup::Taken;
}

struct Pending {
    bool open = false;
    Record record;
};

struct Counts {
    u64 calls[std::size_t(Kind::kCount)]{};
    u64 tokens = 0, no_resource = 0, no_room = 0, held = 0, published = 0;
    u64 seen = 0, orphan = 0;
    u64 lookups[std::size_t(Lookup::kCount)]{};
    u64 compared[std::size_t(Kind::kCount)]{};
    u64 same = 0, differ = 0;
    u64 fields[kFields]{};
};
inline constexpr std::size_t kCountWords = sizeof(Counts) / sizeof(u64);
static_assert(kCountWords * sizeof(u64) == sizeof(Counts));

inline void OnToken(Pending& pending, Counts& c, Lookup lookup, const Record& record) {
    if (pending.open && !Mutated(Mutant::OrphanMissed)) ++c.orphan;
    ++c.seen;
    ++c.lookups[std::size_t(lookup)];
    pending.open = lookup == Lookup::Taken;
    if (pending.open) pending.record = record;
}

enum class Proof : u8 { Same, Differs, Unjudged };

inline Proof OnDispatch(Pending& pending, Counts& c, const Partner& partner, Verdict* out = nullptr) {
    if (!pending.open) return Proof::Unjudged;
    const Verdict v = Judge(pending.record, partner);
    if (!Mutated(Mutant::CloseKeepsPending)) pending.open = false;
    ++c.compared[std::size_t(pending.record.kind)];
    for (u32 f = 0; f < kFields; ++f) c.fields[f] += v.bad[f];
    if (out) *out = v;
    if (v.Any()) {
        ++c.differ;
        return Proof::Differs;
    }
    ++c.same;
    return Proof::Same;
}

using GxWhole::LineBuilder;

inline std::size_t FormatLine(char* out, std::size_t size, Mode mode, const Counts& c, double seconds) {
    using ull = unsigned long long;
    LineBuilder line(out, size);
    line.Add("GX copy tokens (LANTERN_GX_COPY_TOKENS=%d, %.0f s): %llu copy calls, %llu fill calls, %llu tokens written, %llu records put in "
             "the ring",
             ModeNumber(mode), seconds, ull(c.calls[0]), ull(c.calls[1]), ull(c.tokens), ull(c.published));
    line.Add("; not written: no resource memory %llu, no room %llu, held slot %llu", ull(c.no_resource), ull(c.no_room), ull(c.held));
    line.Add("; at the packets: tokens %llu", ull(c.seen));
    for (std::size_t l = 0; l < std::size_t(Lookup::kCount); ++l) line.Add(", %s %llu", kLookupNames[l], ull(c.lookups[l]));
    line.Add(", orphan %llu; compared with the pass's dispatch: copies %llu, fills %llu, same %llu, differ %llu", ull(c.orphan),
             ull(c.compared[0]), ull(c.compared[1]), ull(c.same), ull(c.differ));
    bool first = true;
    for (u32 f = 0; f < kFields; ++f) {
        if (!c.fields[f]) continue;
        line.Add("%s %s %llu", first ? "; differing fields:" : ",", kFieldNames[f], ull(c.fields[f]));
        first = false;
    }
    return line.Used();
}

inline std::size_t FormatDiffer(char* out, std::size_t size, const Record& r, const Partner& p, const Verdict& v) {
    using ull = unsigned long long;
    LineBuilder line(out, size);
    line.Add("GX copy tokens: %s token from 0x%llx differs from its pass's dispatch:", kKindNames[std::size_t(r.kind)], ull(r.caller));
    for (u32 f = 0; f < kFields; ++f) {
        if (v.bad[f]) line.Add(" %s;", kFieldNames[f]);
    }
    line.Add(" token dst %llx src %llx bytes %llu groups %u value %08x %08x %08x %08x; dispatch %s dims %u,%u,%u buffers", ull(r.dst),
             ull(r.src), ull(r.bytes), r.groups, r.value[0], r.value[1], r.value[2], r.value[3], p.ran ? "ran" : "did not run", p.dims[0],
             p.dims[1], p.dims[2]);
    for (u32 i = 0; i < std::min(p.count, kPartnerBuffers); ++i) {
        const Buffer& b = p.buffers[i];
        line.Add(" %s %llx+%llu", b.written ? "w" : "r", ull(b.base), ull(b.size));
        if (b.head_known) line.Add(" (%08x %08x %08x %08x)", b.head[0], b.head[1], b.head[2], b.head[3]);
    }
    return line.Used();
}
}
