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

namespace BbEngine::GxDispatchTokens {
using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

enum class Mode : u8 { Off, On, Compare };
inline constexpr const char* kSwitch = "LANTERN_GX_DISPATCH_TOKENS";

inline Mode ModeOf(int value) {
    return value >= 2 ? Mode::Compare : value == 1 ? Mode::On : Mode::Off;
}

inline int ModeNumber(Mode mode) {
    return mode == Mode::Compare ? 2 : mode == Mode::On ? 1 : 0;
}

enum class Mutant : u8 {
    None, MagicIsDrawToken, IdTruncated, RoomIgnoresEmitter, ValueHighLost, DataPastSixteen, DataOtherStage, UnloadedKept,
    ReadMaskIgnored, LoadedMaskIgnored, DimsComparedIndirect, ProgramIgnored, IndirectIgnored, RootSingleDword,
    LocationPastSixteen, UnknownKept, TakeKeepsSlot, TakeIgnoresId, OrphanMissed, UntokenedJudged, CloseKeepsPending,
    UnreadCountedDiffer, kCount
};
#ifdef LANTERN_GX_DISPATCH_TOKENS_MUTANTS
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
inline constexpr u32 kMagic = 0xbb5f7200u;
inline constexpr u32 kDrawTokenMagic = 0xbb5f7100u;
inline constexpr u32 kEmitterDwords = 7;
inline constexpr u32 kUserRegs = 16;
inline constexpr u64 kIdBlock = 64;
inline constexpr u32 kRingBits = 12;
inline constexpr u64 kRingSlots = u64(1) << kRingBits;

inline std::array<u32, kTokenWords> Token(u64 id) {
    const u32 magic = Mutated(Mutant::MagicIsDrawToken) ? kDrawTokenMagic : kMagic;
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
    const u64 need = Mutated(Mutant::RoomIgnoresEmitter) ? kTokenWords : kTokenWords + kEmitterDwords;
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

struct CsUser {
    std::array<u32, kUserRegs> user{};
    u16 set = 0;
};

inline u16 SlotBits(u32 sgpr, u32 count) {
    return static_cast<u16>(((1u << count) - 1) << sgpr);
}

inline void NoteData(CsUser& u, u32 stage, u32 sgpr, const u32* words, u32 count) {
    const bool stage_ok = stage == 0 || Mutated(Mutant::DataOtherStage);
    const bool fits = sgpr < kUserRegs && count && count <= kUserRegs && (sgpr + count <= kUserRegs || Mutated(Mutant::DataPastSixteen));
    if (!stage_ok || !fits || !words) return;
    const u32 n = std::min(count, kUserRegs - sgpr);
    std::memcpy(u.user.data() + sgpr, words, std::size_t(n) * 4);
    u.set = static_cast<u16>(u.set | SlotBits(sgpr, n));
}

inline void NoteValue(CsUser& u, u32 stage, u32 sgpr, u64 value, u32 count) {
    if ((stage != 0 && !Mutated(Mutant::DataOtherStage)) || sgpr >= kUserRegs || sgpr + count > kUserRegs || !count || count > 2) return;
    u.user[sgpr] = static_cast<u32>(value);
    if (count == 2) u.user[sgpr + 1] = Mutated(Mutant::ValueHighLost) ? 0 : static_cast<u32>(value >> 32);
    u.set = static_cast<u16>(u.set | SlotBits(sgpr, count));
}

struct Record {
    u64 code_va = 0;
    u32 rsrc1 = 0, rsrc2 = 0;
    std::array<u32, 3> threads{};
    std::array<u32, kUserRegs> user{};
    std::array<u32, 3> dims{};
    u64 indirect_va = 0;
    u64 caller = 0;
};
static_assert(std::is_trivially_copyable_v<Record>);

inline u32 Loaded(u32 rsrc2) {
    return std::min<u32>((rsrc2 >> 1) & 0x1f, kUserRegs);
}

inline u64 CodeVa(u32 lo, u32 hi) {
    return u64(hi & 0xff) << 40 | u64(lo) << 8;
}

inline constexpr u32 kProgramWords = 7;

inline Record Build(const u32* program, const CsUser& u, u64 indirect_base, bool indirect, u32 offset, u32 x, u32 y, u32 z, u64 caller) {
    Record r;
    r.code_va = CodeVa(program[0], program[1]);
    r.rsrc1 = program[2];
    r.rsrc2 = program[3];
    r.threads = {program[4], program[5], program[6]};
    r.user = u.user;
    if (!Mutated(Mutant::UnloadedKept)) {
        for (u32 k = Loaded(r.rsrc2); k < kUserRegs; ++k) r.user[k] = 0;
    }
    if (indirect) {
        r.indirect_va = indirect_base + offset;
        r.dims = {1, 1, 1};
    } else {
        r.dims = {x, y, z};
    }
    r.caller = caller;
    return r;
}

inline constexpr u32 kComputeBase = 0x200;
inline constexpr u32 kRegisterWords = 0x50;

inline Record FromRegisters(const u32* cs, u64 indirect_va) {
    Record r;
    r.code_va = CodeVa(cs[0x20c - kComputeBase], cs[0x20d - kComputeBase]);
    r.rsrc1 = cs[0x212 - kComputeBase];
    r.rsrc2 = cs[0x213 - kComputeBase];
    r.threads = {cs[0x207 - kComputeBase], cs[0x208 - kComputeBase], cs[0x209 - kComputeBase]};
    std::memcpy(r.user.data(), cs + (0x240 - kComputeBase), sizeof r.user);
    r.dims = {cs[0x201 - kComputeBase], cs[0x202 - kComputeBase], cs[0x203 - kComputeBase]};
    r.indirect_va = indirect_va;
    return r;
}

struct Reads {
    u32 mask = 0;
    bool known = true;
};

inline void AddDirect(Reads& r, u32 ud_mask) {
    r.mask |= ud_mask & 0xffffu;
}

inline void AddLocation(Reads& r, u32 location) {
    if (location < kUserRegs) r.mask |= 1u << location;
    else if (Mutated(Mutant::LocationPastSixteen) && location < 32) r.mask |= 1u << (location - kUserRegs);
}

inline void AddPointer(Reads& r, u32 sgpr) {
    if (sgpr >= kUserRegs) return;
    r.mask |= 1u << sgpr;
    if (sgpr + 1 < kUserRegs && !Mutated(Mutant::RootSingleDword)) r.mask |= 1u << (sgpr + 1);
}

inline void Unknown(Reads& r) {
    if (!Mutated(Mutant::UnknownKept)) r.known = false;
}

inline u32 MaskOf(const Reads& r) {
    return r.known ? r.mask & 0xffffu : 0xffffu;
}

template <typename Fetch> void AddFetch(Reads& r, const Fetch& fetch, u32 words) {
    const u32 n = std::min<u32>(words, static_cast<u32>(fetch.offsets.size()));
    for (u32 i = 0; i < n; ++i) {
        if ((fetch.load_mask >> i) & 1) AddLocation(r, fetch.offsets[i]);
    }
}

template <typename Info> u32 ReadsOf(const Info& info) {
    Reads r;
    AddDirect(r, info.ud_mask.mask);
    for (const auto& b : info.buffers) AddFetch(r, b.sharp_fetch, 4);
    for (const auto& image : info.images) AddFetch(r, image.sharp_fetch, image.is_r128 ? 4 : 8);
    for (const auto& s : info.samplers) {
        AddFetch(r, s.sharp_fetch, 4);
        if (s.post_op == decltype(s.post_op)::DisableAnisoIfSingleLod) AddLocation(r, s.post_op_tsharp_dw3_off);
    }
    for (const auto& f : info.fmasks) {
        for (u32 i = 0; i < 8; ++i) AddLocation(r, u32(f.sharp_idx) + i);
    }
    if (info.has_fetch_shader) AddPointer(r, info.fetch_shader_sgpr_base);
    const auto& plan = info.table_plan;
    if (info.srt_info.flattened_bufsize_dw > kUserRegs) {
        if (!plan.valid) {
            Unknown(r);
        } else {
            for (const auto& e : plan.entries) AddPointer(r, e.parent);
            for (const auto& op : plan.ops) {
                if (op.op == decltype(op.op)::Flat) AddLocation(r, op.value);
            }
        }
    }
    return MaskOf(r);
}

enum Field : u8 { Program, Rsrc, Threads, UserData, Dims, Indirect, kFields };
inline constexpr const char* kFieldNames[kFields] = {"the program", "RSRC1/2", "the thread counts", "the user data the program reads",
                                                     "the workgroup counts", "the indirect address"};

struct Verdict {
    std::array<bool, kFields> bad{};
    u16 bad_slots = 0;
    bool loaded_unread = false;
    bool unloaded = false;
    u32 read_mask = 0;
    u32 loaded = 0;
    bool Any() const {
        for (const bool b : bad) {
            if (b) return true;
        }
        return false;
    }
};

inline Verdict Judge(const Record& token, const Record& regs, u32 reads) {
    Verdict v;
    v.bad[Program] = token.code_va != regs.code_va && !Mutated(Mutant::ProgramIgnored);
    v.bad[Rsrc] = token.rsrc1 != regs.rsrc1 || token.rsrc2 != regs.rsrc2;
    v.bad[Threads] = token.threads != regs.threads;
    v.loaded = Loaded(regs.rsrc2);
    const u32 loaded_mask = Mutated(Mutant::LoadedMaskIgnored) ? 0xffffu : (v.loaded >= kUserRegs ? 0xffffu : (1u << v.loaded) - 1);
    v.read_mask = (Mutated(Mutant::ReadMaskIgnored) ? 0xffffu : reads) & loaded_mask;
    for (u32 k = 0; k < kUserRegs; ++k) {
        if (token.user[k] == regs.user[k]) continue;
        if ((v.read_mask >> k) & 1) {
            v.bad[UserData] = true;
            v.bad_slots = static_cast<u16>(v.bad_slots | (1u << k));
        } else if (k < v.loaded) {
            v.loaded_unread = true;
        } else {
            v.unloaded = true;
        }
    }
    if (Mutated(Mutant::UnreadCountedDiffer) && (v.loaded_unread || v.unloaded)) v.bad[UserData] = true;
    v.bad[Dims] = (!token.indirect_va || Mutated(Mutant::DimsComparedIndirect)) && token.dims != regs.dims;
    v.bad[Indirect] = token.indirect_va != regs.indirect_va && !Mutated(Mutant::IndirectIgnored);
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
inline constexpr const char* kLookupNames[] = {"taken", "no record (slot free)", "slot held by another dispatch", "slot still being written"};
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
    u64 emits = 0, tokens = 0, no_program = 0, no_base = 0, no_room = 0, held = 0, published = 0;
    u64 seen = 0, orphan = 0;
    u64 lookups[std::size_t(Lookup::kCount)]{};
    u64 dispatches = 0, untokened = 0, compared = 0, same = 0, differ = 0, loaded_unread = 0, unloaded = 0, unknown_reads = 0;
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

inline Proof OnDispatch(Pending& pending, Counts& c, const Record& regs, u32 reads, Verdict* out = nullptr) {
    ++c.dispatches;
    if (!pending.open && !Mutated(Mutant::UntokenedJudged)) {
        ++c.untokened;
        return Proof::Unjudged;
    }
    const Verdict v = Judge(pending.record, regs, reads);
    if (!Mutated(Mutant::CloseKeepsPending)) pending.open = false;
    ++c.compared;
    if (reads == 0xffffu) ++c.unknown_reads;
    for (u32 f = 0; f < kFields; ++f) c.fields[f] += v.bad[f];
    if (out) *out = v;
    if (v.Any()) {
        ++c.differ;
        return Proof::Differs;
    }
    ++c.same;
    if (v.loaded_unread) ++c.loaded_unread;
    else if (v.unloaded) ++c.unloaded;
    return Proof::Same;
}

using GxWhole::LineBuilder;

inline std::size_t FormatLine(char* out, std::size_t size, Mode mode, const Counts& c, double seconds) {
    using ull = unsigned long long;
    LineBuilder line(out, size);
    line.Add("GX dispatch tokens (LANTERN_GX_DISPATCH_TOKENS=%d, %.0f s): %llu dispatch calls, %llu tokens written, %llu records put in the ring",
             ModeNumber(mode), seconds, ull(c.emits), ull(c.tokens), ull(c.published));
    line.Add("; not written: no program %llu, no indirect base %llu, no room %llu, held slot %llu", ull(c.no_program), ull(c.no_base),
             ull(c.no_room), ull(c.held));
    line.Add("; at the packets: tokens %llu", ull(c.seen));
    for (std::size_t l = 0; l < std::size_t(Lookup::kCount); ++l) line.Add(", %s %llu", kLookupNames[l], ull(c.lookups[l]));
    line.Add(", orphan %llu; dispatches %llu, without a token %llu, compared %llu: same %llu (of them differing only in loaded unread "
             "registers %llu, only in unloaded registers %llu), differ %llu, read mask unknown %llu",
             ull(c.orphan), ull(c.dispatches), ull(c.untokened), ull(c.compared), ull(c.same), ull(c.loaded_unread), ull(c.unloaded),
             ull(c.differ), ull(c.unknown_reads));
    bool first = true;
    for (u32 f = 0; f < kFields; ++f) {
        if (!c.fields[f]) continue;
        line.Add("%s %s %llu", first ? "; differing fields:" : ",", kFieldNames[f], ull(c.fields[f]));
        first = false;
    }
    return line.Used();
}

inline std::size_t FormatDiffer(char* out, std::size_t size, const Record& token, const Record& regs, const Verdict& v, u32 reads) {
    using ull = unsigned long long;
    LineBuilder line(out, size);
    line.Add("GX dispatch tokens: token from 0x%llx differs from the packet:", ull(token.caller));
    for (u32 f = 0; f < kFields; ++f) {
        if (v.bad[f]) line.Add(" %s;", kFieldNames[f]);
    }
    line.Add(" program %llx/%llx (loads %u user-data registers, reads %04x of %04x) dims %u,%u,%u/%u,%u,%u", ull(token.code_va),
             ull(regs.code_va), v.loaded, v.read_mask, reads, token.dims[0], token.dims[1], token.dims[2], regs.dims[0], regs.dims[1],
             regs.dims[2]);
    for (u32 k = 0; k < kUserRegs; ++k) {
        if (token.user[k] == regs.user[k]) continue;
        line.Add(" s[%u] %08x/%08x%s", k, token.user[k], regs.user[k],
                 ((v.read_mask >> k) & 1) ? "" : k < v.loaded ? " (loaded, not read)" : " (not loaded)");
    }
    return line.Used();
}
}
