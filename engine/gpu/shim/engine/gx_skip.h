// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "gx_decode_skip.h"
#include "gx_tokens.h"
#include "gx_whole.h"
#include "../bbport_native_calls.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

namespace BbEngine::GxSkip {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using GxWhole::Value;
namespace Words = GxDecodeSkip;
using Words::Word;

enum class Mode : u8 { Off, On, Shadow };
inline constexpr const char* kSwitch = "LANTERN_GX_SKIP";

inline Mode ModeOf(int value) {
    return value >= 2 ? Mode::Shadow : value == 1 ? Mode::On : Mode::Off;
}

inline int ModeNumber(Mode mode) {
    return mode == Mode::Shadow ? 2 : mode == Mode::On ? 1 : 0;
}

enum class Mutant : u8 {
    None, MagicIsTokens, GateTakesTrace, GateTakesOtherStages, GateTakesZeroCount, GateTakesHighTopology, GateTakesUnknownIndex,
    GateIgnoresVertexShader, HashSkipsRegister, HashIgnoresMask, FileHashUnmasked, UnchangedCounted, MaskedChangeIsProduced,
    TokenFieldLost, UserDataLost, BindRangeDropped, IndexBaseHighDropped, ComputeRangeApplied, DrawIgnored, LossIgnored,
    ClearDueJudged, UnusedJudged, DrawIgnoresBase, DrawIgnoresInstances, TakeKeepsSlot, TakeComparesLowWord, OrphanMissed, EndKeepsWindow, IntactIgnored, kCount
};
#ifdef LANTERN_GX_SKIP_MUTANTS
inline Mutant selected_mutant = Mutant::None;
inline bool Mutated(Mutant mutant) {
    return selected_mutant == mutant;
}
#else
inline constexpr bool Mutated(Mutant) {
    return false;
}
#endif

inline constexpr u32 kTokenWords = GxTokens::kTokenWords;
inline constexpr u32 kTokenHeader = GxTokens::kTokenHeader;
inline constexpr u32 kTokenMagic = 0xbb5f7200u;
inline constexpr u32 kRingBits = GxTokens::kRingBits;
inline constexpr u64 kRingSlots = GxTokens::kRingSlots;
inline constexpr u32 kHighestTopology = GxWhole::kTopologies - 1;
inline constexpr u32 kIndexTypeWord = GxWhole::kContext + 0x29f, kIndexBaseWord = GxWhole::kContext + 0x1f9;
inline constexpr u32 kNumIndicesWord = GxWhole::kUconfig + 0x24c, kNumInstancesWord = GxWhole::kUconfig + 0x24d;
inline constexpr u32 kIndexOffsetWord = GxWhole::kContext + 0x102;
inline constexpr u32 kComputeOffset = 0x200;
inline constexpr u32 kOpClearState = 0x12;
inline constexpr std::array<u32, 10> kDrawOpcodes = {0x24, 0x25, 0x27, 0x2c, 0x2d, 0x30, 0x35, 0x38, 0x9d, 0x15};
static_assert(GxWhole::kFieldInfo[GxWhole::VgtIndexType].first == kIndexTypeWord);
static_assert(GxWhole::kFieldInfo[GxWhole::VgtIndexBase].first == kIndexBaseWord);
static_assert(GxWhole::kFieldInfo[GxWhole::VgtNumIndices].first == kNumIndicesWord);
static_assert(GxWhole::kFieldInfo[GxWhole::VgtNumInstances].first == kNumInstancesWord);
static_assert(GxWhole::kFieldInfo[GxWhole::VgtIndexOffset].first == kIndexOffsetWord);

inline std::array<u32, kTokenWords> Token(u64 id) {
    const u32 magic = Mutated(Mutant::MagicIsTokens) ? GxTokens::kTokenMagic : kTokenMagic;
    return {kTokenHeader, magic, static_cast<u32>(id), static_cast<u32>(id >> 32)};
}

inline bool IsToken(std::span<const u32> packet) {
    return packet.size() >= kTokenWords && packet[0] == kTokenHeader && packet[1] == kTokenMagic;
}

inline u64 IdOf(std::span<const u32> packet) {
    return u64(packet[3]) << 32 | packet[2];
}

enum class Gate : u8 { Take, Trace, NotCaptured, NoVertexShader, OtherStages, ZeroCount, Topology, IndexUnknown, NoRoom, kCount };
inline constexpr u32 kGates = static_cast<u32>(Gate::kCount);
inline constexpr std::array<const char*, kGates> kGateNames = {
    "token written", "trace on", "whole state not captured", "no vertex shader", "hull, domain or geometry stage",
    "no vertices", "topology above 0x29", "index buffer unknown", "no room for a token"};

struct EntryFacts {
    bool trace = false;
    bool captured = false;
    bool vertex_shader = false;
    bool plain_stages = false;
    bool indexed = false;
    bool index_known = false;
    u32 count = 0;
    u32 topology = 0;
};

inline Gate GateOf(const EntryFacts& f) {
    if (f.trace && !Mutated(Mutant::GateTakesTrace)) return Gate::Trace;
    if (!f.captured) return Gate::NotCaptured;
    if (!f.vertex_shader && !Mutated(Mutant::GateIgnoresVertexShader)) return Gate::NoVertexShader;
    if (!f.plain_stages && !Mutated(Mutant::GateTakesOtherStages)) return Gate::OtherStages;
    if (f.count == 0 && !Mutated(Mutant::GateTakesZeroCount)) return Gate::ZeroCount;
    if (f.topology > kHighestTopology && !Mutated(Mutant::GateTakesHighTopology)) return Gate::Topology;
    if (f.indexed && !f.index_known && !Mutated(Mutant::GateTakesUnknownIndex)) return Gate::IndexUnknown;
    return Gate::Take;
}

struct Call {
    BbNativeCalls::DrawRecord draw;
    GxBindings::Render render;
    GxBindings::Whole whole;
    u64 hash = 0;
    u32 values = 0;
    u8 indexed = 0;
    u8 clear_due = 0;
};
static_assert(std::is_trivially_copyable_v<Call>);

inline u64 Mix(u64 h, u32 word) {
    h = (h ^ word) * 0x9E3779B97F4A7C15ull;
    return h ^ (h >> 29);
}

inline constexpr u64 kHashSeed = 0xcbf29ce484222325ull;

inline u64 HashValues(std::span<const Value> values) {
    u64 h = kHashSeed;
    for (std::size_t i = 0; i < values.size(); ++i) {
        const Value& v = values[i];
        if (Mutated(Mutant::HashSkipsRegister) && i + 1 == values.size()) break;
        const u32 mask = Mutated(Mutant::HashIgnoresMask) ? ~0u : v.mask;
        h = Mix(Mix(h, v.reg), v.value & mask);
    }
    return h;
}

inline u64 HashFile(std::span<const u32> file, std::span<const Value> values) {
    u64 h = kHashSeed;
    for (const Value& v : values) {
        const u32 word = v.reg < file.size() ? file[v.reg] : 0;
        const u32 mask = Mutated(Mutant::FileHashUnmasked) ? ~0u : v.mask;
        h = Mix(Mix(h, v.reg), word & mask);
    }
    return h;
}

inline u32 Produce(const Call& call, std::span<Value, GxWhole::kMaxValues> out) {
    return GxWhole::RegistersFromParts(call.render, call.whole, call.indexed != 0, out);
}

inline void Seal(Call& call, std::span<Value, GxWhole::kMaxValues> scratch) {
    call.values = Produce(call, scratch);
    call.hash = HashValues(std::span<const Value>(scratch.data(), call.values));
}

enum SlotState : u32 { kFree = 0, kWriting = 1, kReady = 2 };

struct alignas(64) Slot {
    std::atomic<u32> state{kFree};
    u64 id = 0;
    Call call;
};

inline std::size_t SlotIndex(u64 id) {
    return static_cast<std::size_t>(id & (kRingSlots - 1));
}

inline bool Claim(Slot& slot) {
    u32 expected = kFree;
    return slot.state.compare_exchange_strong(expected, kWriting, std::memory_order_acquire, std::memory_order_relaxed);
}

inline void Publish(Slot& slot, u64 id, const Call& call) {
    slot.id = id;
    slot.call = call;
    slot.state.store(kReady, std::memory_order_release);
}

using GxTokens::Lookup;

inline Lookup Take(Slot& slot, u64 id, Call& out) {
    const u32 state = slot.state.load(std::memory_order_acquire);
    if (state == kFree) return Lookup::Missing;
    if (state == kWriting) return Lookup::Writing;
    const bool same = Mutated(Mutant::TakeComparesLowWord) ? static_cast<u32>(slot.id) == static_cast<u32>(id) : slot.id == id;
    if (!same) return Lookup::Held;
    out = slot.call;
    if (!Mutated(Mutant::TakeKeepsSlot)) slot.state.store(kFree, std::memory_order_release);
    return Lookup::Taken;
}

enum class Packet : u8 { Register, Draw, ClearState, Other };

template <typename Write> Packet ForEachWrite(std::span<const u32> packet, u32 compute_words, Write&& write) {
    if (packet.empty() || (packet[0] >> 30) != 3) return Packet::Other;
    const u32 opcode = Words::Opcode(packet[0]);
    const u32 words = Words::PayloadWords(packet[0]);
    const std::size_t end = std::min<std::size_t>(packet.size(), std::size_t(words) + 1);
    if (const u32 base = Words::SetBase(opcode)) {
        if (end < 2) return Packet::Register;
        const u32 offset = packet[1] & 0xffff;
        if (base == Words::kSh && offset >= kComputeOffset && offset <= kComputeOffset + compute_words &&
            !Mutated(Mutant::ComputeRangeApplied))
            return Packet::Register;
        for (std::size_t at = 2; at < end; ++at) write(base + offset + u32(at - 2), packet[at]);
        return Packet::Register;
    }
    switch (opcode) {
    case Words::kOpNop: {
        if (end < 2 || packet[1] != Words::kBindTag) return Packet::Other;
        std::size_t at = 2;
        while (at < end) {
            const u32 offset = packet[at] >> 16, count = packet[at] & 0xffff;
            if (at + 1 + count > end) break;
            const bool last = at + 1 + count >= end;
            if (!(last && Mutated(Mutant::BindRangeDropped))) {
                for (u32 k = 0; k < count; ++k) write(Words::kSh + offset + k, packet[at + 1 + k]);
            }
            at += count + 1;
        }
        return Packet::Register;
    }
    case Words::kOpIndexType:
        if (end >= 2) write(kIndexTypeWord, packet[1]);
        return Packet::Register;
    case Words::kOpIndexBase:
        if (end >= 2) write(kIndexBaseWord, packet[1]);
        if (end >= 3 && !Mutated(Mutant::IndexBaseHighDropped)) write(kIndexBaseWord + 1, packet[2]);
        return Packet::Register;
    case Words::kOpNumInstances:
        if (end >= 2) write(kNumInstancesWord, packet[1]);
        return Packet::Register;
    case Words::kOpIndexBufferSize:
        if (end >= 2) write(kNumIndicesWord, packet[1]);
        return Packet::Register;
    case kOpClearState: return Packet::ClearState;
    default: return std::find(kDrawOpcodes.begin(), kDrawOpcodes.end(), opcode) != kDrawOpcodes.end() ? Packet::Draw : Packet::Other;
    }
}

enum class Change : u8 { Produced, Token, UserData, Lost };

inline Change ChangeOf(Word word, u32 mask, u32 before, u32 after) {
    switch (word) {
    case Word::Full: return Change::Produced;
    case Word::Masked:
        if (Mutated(Mutant::MaskedChangeIsProduced)) return Change::Produced;
        return ((before ^ after) & ~mask) == 0 ? Change::Produced : Change::Lost;
    case Word::Token: return Mutated(Mutant::TokenFieldLost) ? Change::Lost : Change::Token;
    case Word::UserData: return Mutated(Mutant::UserDataLost) ? Change::Lost : Change::UserData;
    default: return Change::Lost;
    }
}

struct Loss {
    u32 word = 0;
    u32 before = 0;
    u32 after = 0;
    Word klass = Word::Full;
};

struct Window {
    bool open = false;
    Lookup lookup = Lookup::Missing;
    bool intact = false;
    Call call;
    u32 values = 0;
    u32 lost_words = 0;
    u32 user_words = 0;
    u32 token_words = 0;
    u32 produced_words = 0;
    u32 other_packets = 0;
    u32 inner_draws = 0;
    u32 clear_states = 0;
    std::array<u32, Words::kWordClasses> changed{};
    Loss first_loss;
};

inline void NotePacket(Window& w, const Words::Cover& cover, std::span<const u32> packet, std::span<const u32> file, u32 compute_words) {
    if (!w.open || w.lookup != Lookup::Taken) return;
    const Packet kind = ForEachWrite(packet, compute_words, [&](u32 reg, u32 value) {
        if (reg >= file.size()) return;
        const u32 before = file[reg];
        if (before == value && !Mutated(Mutant::UnchangedCounted)) return;
        const Word word = cover.ClassOf(reg);
        ++w.changed[static_cast<u32>(word)];
        switch (ChangeOf(word, cover.MaskOf(reg), before, value)) {
        case Change::Produced: ++w.produced_words; break;
        case Change::Token: ++w.token_words; break;
        case Change::UserData: ++w.user_words; break;
        case Change::Lost:
            if (!w.lost_words) w.first_loss = {reg, before, value, word};
            ++w.lost_words;
            break;
        }
    });
    if (kind == Packet::Draw) ++w.inner_draws;
    else if (kind == Packet::ClearState) ++w.clear_states;
    else if (kind == Packet::Other) ++w.other_packets;
}

inline bool Lost(const Window& w) {
    return w.lost_words || w.inner_draws || w.clear_states;
}

inline bool SameDraw(const BbNativeCalls::DrawRecord& call, const BbNativeCalls::DrawRecord& drawn, std::span<const u32> file) {
    if (Mutated(Mutant::DrawIgnored)) return true;
    if (call.kind != drawn.kind || call.predicate != drawn.predicate || call.index_count != drawn.index_count ||
        call.index_offset != drawn.index_offset)
        return false;
    const u32 base = kIndexOffsetWord < file.size() ? file[kIndexOffsetWord] : 0;
    const u32 instances = kNumInstancesWord < file.size() ? file[kNumInstancesWord] : 0;
    if (base != call.base_vertex && !Mutated(Mutant::DrawIgnoresBase)) return false;
    return instances == call.instances || Mutated(Mutant::DrawIgnoresInstances);
}

enum class Verdict : u8 { Same, DrawDiffers, ValuesDiffer, Lost, ClearDue, NotTaken, Broken, kCount };
inline constexpr std::array<const char*, static_cast<std::size_t>(Verdict::kCount)> kVerdictNames = {
    "same", "draw differs", "produced values differ", "the method wrote what the skip loses", "values same, a deferred clear ran its pass",
    "no call record (slot not taken)", "call record broken"};

struct Judged {
    Verdict verdict = Verdict::NotTaken;
    bool hash_same = false;
    u32 read_differ = 0;
    u32 unused_differ = 0;
    GxWhole::Difference first{};
};

inline Judged Judge(const Window& w, std::span<const u32> file, std::span<const Value> values, const BbNativeCalls::DrawRecord& drawn,
                    GxWhole::Counts& scratch) {
    Judged j;
    if (!w.open || w.lookup != Lookup::Taken) return j;
    if (!w.intact && !Mutated(Mutant::IntactIgnored)) {
        j.verdict = Verdict::Broken;
        return j;
    }
    j.hash_same = HashFile(file, values) == w.call.hash;
    if (!j.hash_same) {
        std::array<GxWhole::Difference, GxWhole::kEvidencePerDraw> evidence{};
        const u64 unused_before = scratch.unused_differ;
        j.read_differ = GxWhole::CompareRecord(file, values, scratch, evidence, &w.call.render);
        j.unused_differ = static_cast<u32>(scratch.unused_differ - unused_before);
        if (Mutated(Mutant::UnusedJudged)) j.read_differ += j.unused_differ;
        if (j.read_differ) j.first = evidence[0];
    }
    const bool draw_same = SameDraw(w.call.draw, drawn, file);
    if (!draw_same) j.verdict = Verdict::DrawDiffers;
    else if (j.read_differ) j.verdict = Verdict::ValuesDiffer;
    else if (w.call.clear_due && !Mutated(Mutant::ClearDueJudged)) j.verdict = Verdict::ClearDue;
    else if (Lost(w) && !Mutated(Mutant::LossIgnored)) j.verdict = Verdict::Lost;
    else j.verdict = Verdict::Same;
    return j;
}

enum class Proof : u8 { Same, Differs, Unjudged };

inline Proof ProofOf(Verdict verdict) {
    switch (verdict) {
    case Verdict::Same:
    case Verdict::ClearDue: return Proof::Same;
    case Verdict::DrawDiffers:
    case Verdict::ValuesDiffer:
    case Verdict::Lost:
    case Verdict::Broken: return Proof::Differs;
    default: return Proof::Unjudged;
    }
}

struct Counts {
    u64 draws = 0, tokens = 0, published = 0, held = 0;
    u64 gates[kGates]{};
    u64 clear_due = 0;
    u64 seen = 0, orphan = 0, abandoned = 0, broken = 0, hash_same = 0;
    u64 lookups[std::size_t(Lookup::kCount)]{};
    u64 verdicts[std::size_t(Verdict::kCount)]{};
    u64 produced_words = 0, token_words = 0, user_words = 0, lost_words = 0;
    u64 lost_draws_by[Words::kWordClasses]{};
    u64 changed[Words::kWordClasses]{};
    u64 other_packets = 0, inner_draws = 0, clear_states = 0;
    u64 read_differ = 0, unused_differ = 0;
};
inline constexpr std::size_t kCountWords = sizeof(Counts) / sizeof(u64);
static_assert(kCountWords * sizeof(u64) == sizeof(Counts));

inline void OnToken(Window& w, Counts& c, Lookup lookup, const Call& call, std::span<Value, GxWhole::kMaxValues> scratch,
                    Words::Cover& cover) {
    if (w.open && !Mutated(Mutant::OrphanMissed)) ++c.orphan;
    ++c.seen;
    ++c.lookups[std::size_t(lookup)];
    w = {};
    w.open = true;
    w.lookup = lookup;
    if (lookup != Lookup::Taken) return;
    w.call = call;
    w.values = Produce(call, scratch);
    const std::span<const Value> values(scratch.data(), w.values);
    w.intact = w.values == call.values && HashValues(values) == call.hash;
    cover.Build(values);
}

inline Proof OnDraw(Window& w, Counts& c, const Judged& j) {
    if (!w.open) return Proof::Unjudged;
    w.open = false;
    ++c.verdicts[std::size_t(j.verdict)];
    if (j.verdict == Verdict::NotTaken) return Proof::Unjudged;
    if (j.verdict == Verdict::Broken) {
        ++c.broken;
        return ProofOf(j.verdict);
    }
    c.hash_same += j.hash_same;
    c.read_differ += j.read_differ;
    c.unused_differ += j.unused_differ;
    c.produced_words += w.produced_words;
    c.token_words += w.token_words;
    c.user_words += w.user_words;
    c.lost_words += w.lost_words;
    c.other_packets += w.other_packets;
    c.inner_draws += w.inner_draws;
    c.clear_states += w.clear_states;
    for (u32 k = 0; k < Words::kWordClasses; ++k) c.changed[k] += w.changed[k];
    if (w.lost_words) ++c.lost_draws_by[static_cast<u32>(w.first_loss.klass)];
    return ProofOf(j.verdict);
}

inline void OnEnd(Window& w, Counts& c) {
    if (!w.open) return;
    ++c.abandoned;
    if (!Mutated(Mutant::EndKeepsWindow)) w.open = false;
}

inline u64 HardErrors(const Counts& c) {
    return c.lookups[std::size_t(Lookup::Missing)] + c.lookups[std::size_t(Lookup::Writing)] + c.broken;
}

inline std::size_t FormatLine(char* out, std::size_t size, Mode mode, const Counts& c, double seconds) {
    using ull = unsigned long long;
    GxWhole::LineBuilder line(out, size);
    line.Add("GX skip (LANTERN_GX_SKIP=%d, %.0f s): %llu draws, %llu tokens, %llu call records in the ring, %llu held slots, %llu with a deferred clear due",
             ModeNumber(mode), seconds, ull(c.draws), ull(c.tokens), ull(c.published), ull(c.held), ull(c.clear_due));
    line.Add("; method ran whole:");
    for (u32 g = 1; g < kGates; ++g) line.Add("%s %s %llu", g > 1 ? "," : "", kGateNames[g], ull(c.gates[g]));
    line.Add("; stage A: tokens %llu", ull(c.seen));
    for (std::size_t l = 0; l < std::size_t(Lookup::kCount); ++l) line.Add(", %s %llu", GxTokens::kLookupNames[l], ull(c.lookups[l]));
    line.Add(", orphan %llu, abandoned %llu, hard errors %llu", ull(c.orphan), ull(c.abandoned), ull(HardErrors(c)));
    line.Add("; at the draw:");
    for (std::size_t v = 0; v < std::size_t(Verdict::kCount); ++v) line.Add("%s %s %llu", v ? "," : "", kVerdictNames[v], ull(c.verdicts[v]));
    line.Add("; register hash same %llu, read words differ %llu, unused words differ %llu", ull(c.hash_same), ull(c.read_differ),
             ull(c.unused_differ));
    line.Add("; words the method changed: produced %llu, token %llu, user data %llu, lost %llu (", ull(c.produced_words),
             ull(c.token_words), ull(c.user_words), ull(c.lost_words));
    bool first = true;
    for (u32 k = 0; k < Words::kWordClasses; ++k) {
        if (!c.changed[k]) continue;
        line.Add("%s%s %llu", first ? "" : ", ", Words::kWordNames[k], ull(c.changed[k]));
        first = false;
    }
    line.Add("); draws with a loss by first class:");
    first = true;
    for (u32 k = 0; k < Words::kWordClasses; ++k) {
        if (!c.lost_draws_by[k]) continue;
        line.Add("%s %s %llu", first ? "" : ",", Words::kWordNames[k], ull(c.lost_draws_by[k]));
        first = false;
    }
    if (first) line.Add(" none");
    line.Add("; other packets %llu, draws or dispatches inside %llu, clear states %llu", ull(c.other_packets), ull(c.inner_draws), ull(c.clear_states));
    return line.Used();
}

inline std::size_t FormatLoss(char* out, std::size_t size, const Loss& loss, u64 draw) {
    GxWhole::LineBuilder line(out, size);
    line.Add("GX skip: first loss at judged draw %llu: register %#x (%s) %08x -> %08x, written by the method, not produced by its call record",
             static_cast<unsigned long long>(draw), loss.word, Words::kWordNames[static_cast<u32>(loss.klass)], loss.before, loss.after);
    return line.Used();
}

inline std::size_t FormatDifference(char* out, std::size_t size, const GxWhole::Difference& d, u64 draw) {
    GxWhole::LineBuilder line(out, size);
    line.Add("GX skip: first produced value that differs at judged draw %llu: %s register %#x, call %08x, registers at the draw %08x",
             static_cast<unsigned long long>(draw), GxWhole::kFieldInfo[d.field].name, d.reg, d.ours, d.registers);
    return line.Used();
}
}
