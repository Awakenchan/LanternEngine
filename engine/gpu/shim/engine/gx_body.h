// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "gx_decode_skip.h"
#include "gx_whole.h"
#include "../bbport_native_calls.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <type_traits>

namespace BbEngine::GxBody {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
namespace Skip = GxDecodeSkip;
using Skip::Word;

enum class Mode : u8 { Off, Body, Shadow };
inline constexpr const char* kSwitch = "LANTERN_GX_BODY";

inline Mode ModeOf(int value) {
    return value >= 2 ? Mode::Shadow : value == 1 ? Mode::Body : Mode::Off;
}

inline int ModeNumber(Mode mode) {
    return mode == Mode::Shadow ? 2 : mode == Mode::Body ? 1 : 0;
}

inline constexpr u32 kTokenWords = 4;
inline constexpr u32 kTokenHeader = 0xC0021000u;
inline constexpr u32 kTokenMagic = 0xbb5f7000u;
inline constexpr u64 kIdBlock = 64;
inline constexpr u64 kMaxBodyBytes = 1u << 20;
inline constexpr u32 kMaxWrites = 1024;

inline constexpr u32 kIndexType = Skip::kContext + 0x29f, kIndexBaseHigh = Skip::kContext + 0x1f9, kIndexBaseLow = Skip::kContext + 0x1fa;
inline constexpr u32 kNumIndices = Skip::kUconfig + 0x24c, kNumInstances = Skip::kUconfig + 0x24d;

enum class Mutant : u8 {
    None, TokenLengthWrong, TokenIsRecordTag, RoomOffByOne, IdZeroKept, BlockOverlaps, WalkSkipsBind, IndexBaseSwapped,
    StopIgnored, FullIgnoresValue, MaskedCovered, UserDataWithoutBindings, KeptCovered, KeyIgnored, OrphanMissed,
    RefusedTokenChecked, EndKeepsPending, GateIgnoresWhole, GateIgnoresTakeOff, GateIgnoresClear, GateTakesHull,
    GateTakesLostBindings, GateTakesZeroCount, GateTakesUnknownIndex, InstancedStartSwapped, IndexedAsAuto, PredicateDropped,
    StageBComparesSkipped, StageBRegistersSkipped, SkippedTokenUnmarked, DropIgnored, StageBTakeOffIgnored, DropKeepsUncarried,
    RectListSkipsTake, WholeComparesSkipped, kCount
};
#ifdef LANTERN_GX_BODY_MUTANTS
inline Mutant selected_mutant = Mutant::None;
inline bool Mutated(Mutant mutant) {
    return selected_mutant == mutant;
}
#else
inline constexpr bool Mutated(Mutant) {
    return false;
}
#endif

inline constexpr u32 kSkippedMagic = kTokenMagic | 1u;

inline std::array<u32, kTokenWords> Token(u64 id, u32 key, bool skipped = false) {
    u32 header = kTokenHeader;
    if (Mutated(Mutant::TokenLengthWrong)) header = 0xC0011000u;
    u32 magic = skipped && !Mutated(Mutant::SkippedTokenUnmarked) ? kSkippedMagic : kTokenMagic;
    if (Mutated(Mutant::TokenIsRecordTag)) magic = 0xbb5d0001u;
    return {header, magic, static_cast<u32>(id), key};
}

struct Decoded {
    u32 id = 0;
    u32 key = 0;
    bool skipped = false;
};

inline bool IsToken(std::span<const u32> packet) {
    return packet.size() >= kTokenWords && packet[0] == kTokenHeader && (packet[1] == kTokenMagic || packet[1] == kSkippedMagic);
}

inline Decoded Decode(std::span<const u32> packet) {
    return {packet[2], packet[3], packet[1] == kSkippedMagic};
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

struct Write {
    u32 word;
    u32 value;
};

enum class Walked : u8 { Ok, Stop, Overflow, Ragged, NestedToken };

struct Body {
    std::array<Write, kMaxWrites> writes{};
    u32 count = 0;
    u32 packets = 0;
    u32 stop_opcode = 0;
};

inline bool Add(Body& body, u32 word, u32 value) {
    if (body.count >= kMaxWrites) return false;
    body.writes[body.count++] = {word, value};
    return true;
}

inline Walked WalkBody(std::span<const u32> words, Body& body) {
    body.count = 0;
    body.packets = 0;
    body.stop_opcode = 0;
    std::size_t at = 0;
    while (at < words.size()) {
        const u32 header = words[at];
        if ((header >> 30) == 2) {
            ++at;
            continue;
        }
        if ((header >> 30) != 3) return Walked::Ragged;
        const u32 payload = Skip::PayloadWords(header);
        if (at + 1 + payload > words.size()) return Walked::Ragged;
        const std::span<const u32> packet = words.subspan(at, payload + 1);
        ++body.packets;
        const u32 opcode = Skip::Opcode(header);
        bool ok = true;
        if (const u32 base = Skip::SetBase(opcode)) {
            const u32 first = base + (packet[1] & 0xffff);
            for (u32 i = 0; i + 1 < payload && ok; ++i) ok = Add(body, first + i, packet[2 + i]);
        } else if (opcode == Skip::kOpNop) {
            if (IsToken(packet)) return Walked::NestedToken;
            if (payload >= 1 && packet[1] == Skip::kBindTag && !Mutated(Mutant::WalkSkipsBind)) {
                std::size_t p = 2;
                while (p < packet.size() && ok) {
                    const u32 offset = packet[p] >> 16, count = packet[p] & 0xffff;
                    if (p + 1 + count > packet.size()) return Walked::Ragged;
                    for (u32 i = 0; i < count && ok; ++i) ok = Add(body, Skip::kSh + offset + i, packet[p + 1 + i]);
                    p += count + 1;
                }
            }
        } else if (opcode == Skip::kOpContextControl) {
        } else if (opcode == Skip::kOpIndexType) {
            ok = Add(body, kIndexType, packet[1]);
        } else if (opcode == Skip::kOpIndexBase) {
            const bool swapped = Mutated(Mutant::IndexBaseSwapped);
            ok = payload >= 2 && Add(body, swapped ? kIndexBaseHigh : kIndexBaseLow, packet[1]) &&
                 Add(body, swapped ? kIndexBaseLow : kIndexBaseHigh, packet[2]);
        } else if (opcode == Skip::kOpNumInstances) {
            ok = Add(body, kNumInstances, packet[1]);
        } else if (opcode == Skip::kOpIndexBufferSize) {
            ok = Add(body, kNumIndices, packet[1]);
        } else if (!Mutated(Mutant::StopIgnored)) {
            body.stop_opcode = opcode;
            return Walked::Stop;
        }
        if (!ok) return Walked::Overflow;
        at += payload + 1;
    }
    return Walked::Ok;
}

enum class Refusal : u8 {
    Judged, NoPayload, NotCaptured, Trace, NoRoom, NotStamped, NoStamp, ChunkSwitch, Ragged, OtherPacket, Overflow,
    NestedToken, NoSplit, kCount
};
inline constexpr u32 kRefusals = static_cast<u32>(Refusal::kCount);
inline constexpr std::array<const char*, kRefusals> kRefusalNames = {
    "judged", "no record payload", "whole state not captured", "trace on", "no room for a token", "record not stamped",
    "record without a stamp slot", "body left the chunk", "ragged packets", "other packet in the body", "too many words",
    "token inside a body", "flush end not seen"};

inline Refusal RefusalOf(Walked walked) {
    switch (walked) {
    case Walked::Ok: return Refusal::Judged;
    case Walked::Stop: return Refusal::OtherPacket;
    case Walked::Overflow: return Refusal::Overflow;
    case Walked::NestedToken: return Refusal::NestedToken;
    case Walked::Ragged: break;
    }
    return Refusal::Ragged;
}

enum class Fate : u8 { Same, Differs, Partial, UserData, Carried, Uncovered, kCount };
inline constexpr u32 kFates = static_cast<u32>(Fate::kCount);
inline constexpr std::array<const char*, kFates> kFateNames = {
    "set whole by the record, same", "set whole by the record, differs", "set in part by the record", "user data from the bindings",
    "carried by the record NOP", "not in the record"};

inline Fate FateOf(const Skip::Cover& cover, const Write& write, bool bindings_covered) {
    const Word word = cover.ClassOf(write.word);
    switch (word) {
    case Word::Full: {
        if (Mutated(Mutant::FullIgnoresValue)) return Fate::Same;
        return ((cover.ValueOf(write.word) ^ write.value) & cover.MaskOf(write.word)) == 0 ? Fate::Same : Fate::Differs;
    }
    case Word::Masked:
        if (Mutated(Mutant::MaskedCovered)) return Fate::Same;
        return Fate::Partial;
    case Word::UserData:
        return bindings_covered || Mutated(Mutant::UserDataWithoutBindings) ? Fate::UserData : Fate::Uncovered;
    case Word::Token:
        return Fate::Carried;
    case Word::Kept:
        return Mutated(Mutant::KeptCovered) ? Fate::Same : Fate::Uncovered;
    default:
        return Fate::Uncovered;
    }
}

struct Difference {
    u32 word = 0;
    u32 record = 0;
    u32 body = 0;
};

struct Judgement {
    std::array<u32, kFates> words{};
    bool covered = false;
    bool differs = false;
    Difference first{};
    u32 first_uncovered = 0;
};

inline Judgement JudgeBody(const Body& body, const Skip::Cover& cover, bool bindings_covered) {
    Judgement out;
    bool uncovered = false;
    for (u32 i = 0; i < body.count; ++i) {
        const Write& w = body.writes[i];
        const Fate fate = FateOf(cover, w, bindings_covered);
        ++out.words[static_cast<u32>(fate)];
        if (fate == Fate::Differs && !out.differs) {
            out.differs = true;
            out.first = {w.word, cover.ValueOf(w.word) & cover.MaskOf(w.word), w.value & cover.MaskOf(w.word)};
        }
        if ((fate == Fate::Partial || fate == Fate::Uncovered) && !uncovered) {
            uncovered = true;
            out.first_uncovered = w.word;
        }
    }
    out.covered = !uncovered && !out.differs;
    return out;
}

struct Order {
    bool pending = false;
    Decoded token{};
};

enum class Paired : u8 { None, Matched, Mismatched, Orphan, Refused, Untokened };

inline Paired OnToken(Order& order, Decoded token) {
    Paired out = Paired::None;
    if (order.pending && (order.token.key != 0 || Mutated(Mutant::RefusedTokenChecked)) && !Mutated(Mutant::OrphanMissed)) out = Paired::Orphan;
    order.pending = true;
    order.token = token;
    return out;
}

inline Paired OnRecord(Order& order, bool has_stamp, u32 stamp) {
    if (!order.pending) return Paired::Untokened;
    order.pending = false;
    if (order.token.key == 0 && !Mutated(Mutant::RefusedTokenChecked)) return Paired::Refused;
    if (Mutated(Mutant::KeyIgnored)) return Paired::Matched;
    return has_stamp && stamp == order.token.key ? Paired::Matched : Paired::Mismatched;
}

inline Paired OnEnd(Order& order) {
    if (!order.pending) return Paired::None;
    const bool keyed = order.token.key != 0;
    if (!Mutated(Mutant::EndKeepsPending)) order.pending = false;
    return keyed && !Mutated(Mutant::OrphanMissed) ? Paired::Orphan : Paired::None;
}

inline bool RecordAfterSkipped(const Order& order) {
    return order.pending && order.token.skipped;
}

inline bool DropDraw(bool after_skipped, bool taken, bool carried) {
    if (Mutated(Mutant::DropIgnored)) return false;
    if (Mutated(Mutant::DropKeepsUncarried)) carried = true;
    return after_skipped && !(taken && carried);
}

inline bool TakesRecord(bool rect_list, bool after_skipped) {
    if (Mutated(Mutant::RectListSkipsTake)) return !rect_list;
    return !rect_list || after_skipped;
}

enum class WholeCheck : u8 { Compare, Skip, Kept };

inline WholeCheck WholeCheckOf(bool captured, bool body_skipped) {
    if (!captured) return WholeCheck::Kept;
    if (body_skipped && !Mutated(Mutant::WholeComparesSkipped)) return WholeCheck::Skip;
    return WholeCheck::Compare;
}

inline bool EntryTakenOff(bool route_disabled, bool stage_b_taken_off) {
    if (Mutated(Mutant::StageBTakeOffIgnored)) return route_disabled;
    return route_disabled || stage_b_taken_off;
}

struct Counts {
    u64 draws = 0, tokens = 0, covered = 0, uncovered = 0, differ_draws = 0;
    u64 refused[kRefusals]{};
    u64 words[kFates]{};
    u64 stage_tokens = 0, matched = 0, mismatched = 0, orphan = 0, refused_tokens = 0, untokened = 0;
    u64 take_misses = 0, dropped = 0;
};
static_assert(std::is_trivially_copyable_v<Counts> && sizeof(Counts) % sizeof(u64) == 0);
inline constexpr std::size_t kCountWords = sizeof(Counts) / sizeof(u64);

inline void CountPaired(Counts& c, Paired paired) {
    switch (paired) {
    case Paired::Matched: ++c.matched; break;
    case Paired::Mismatched: ++c.mismatched; break;
    case Paired::Orphan: ++c.orphan; break;
    case Paired::Refused: ++c.refused_tokens; break;
    case Paired::Untokened: ++c.untokened; break;
    case Paired::None: break;
    }
}

inline void CountJudged(Counts& c, const Judgement& j) {
    for (u32 f = 0; f < kFates; ++f) c.words[f] += j.words[f];
    if (j.covered) ++c.covered;
    else ++c.uncovered;
    if (j.differs) ++c.differ_draws;
}

inline u64 Checked(const Counts& c) {
    return c.refused[0] + c.matched + c.mismatched;
}

inline u64 Differ(const Counts& c) {
    return c.differ_draws + c.mismatched + c.orphan + c.take_misses + c.dropped;
}

using GxWhole::LineBuilder;

inline std::size_t FormatLine(char* out, std::size_t size, Mode mode, const Counts& c, double seconds) {
    using ull = unsigned long long;
    LineBuilder line(out, size);
    line.Add("GX body %s (LANTERN_GX_BODY=%d, %.0f s): %llu draws, %llu tokens written; judged %llu: covered %llu (the flushes could be skipped), "
             "uncovered %llu, value differs %llu",
             mode == Mode::Body ? "tokens" : "shadow", ModeNumber(mode), seconds, ull(c.draws), ull(c.tokens), ull(c.refused[0]), ull(c.covered),
             ull(c.uncovered), ull(c.differ_draws));
    bool first = true;
    for (u32 r = 1; r < kRefusals; ++r) {
        if (!c.refused[r]) continue;
        line.Add("%s%s %llu", first ? "; refused: " : ", ", kRefusalNames[r], ull(c.refused[r]));
        first = false;
    }
    first = true;
    for (u32 f = 0; f < kFates; ++f) {
        if (!c.words[f]) continue;
        line.Add("%s%s %llu", first ? "; body words: " : ", ", kFateNames[f], ull(c.words[f]));
        first = false;
    }
    line.Add("; stage A: tokens %llu, matched %llu, mismatched %llu, orphan %llu, refused tokens %llu, records without a token %llu",
             ull(c.stage_tokens), ull(c.matched), ull(c.mismatched), ull(c.orphan), ull(c.refused_tokens), ull(c.untokened));
    line.Add("; record takes that would miss %llu, skipped draws dropped for a missed take %llu", ull(c.take_misses), ull(c.dropped));
    return line.Used();
}

inline std::size_t FormatDifference(char* out, std::size_t size, const Difference& d) {
    const int n = std::snprintf(out, size, "GX body shadow: first value difference at register word %#x: record %#x, body %#x", d.word, d.record,
                                d.body);
    return n > 0 ? std::min<std::size_t>(std::size_t(n), size ? size - 1 : 0) : 0;
}

enum class Method : u8 { Draw, Indexed, Instanced, IndexedInstanced, kCount };

struct Args {
    u32 count = 0;
    u32 a = 0;
    u32 b = 0;
    u32 c = 0;
    u32 command_flags = 0;
};

inline BbNativeCalls::DrawRecord RecordFor(Method method, const Args& args) {
    BbNativeCalls::DrawRecord r;
    r.flags = BbNativeCalls::CarriesBaseVertex | BbNativeCalls::CarriesInstances;
    r.index_count = args.count;
    r.predicate = Mutated(Mutant::PredicateDropped) ? 0 : args.command_flags & 1;
    r.instances = 1;
    const bool indexed = (method == Method::Indexed || method == Method::IndexedInstanced) && !Mutated(Mutant::IndexedAsAuto);
    r.kind = indexed ? BbNativeCalls::DrawIndexOffset : BbNativeCalls::DrawAuto;
    switch (method) {
    case Method::Draw:
        r.base_vertex = args.a;
        break;
    case Method::Indexed:
        r.index_offset = args.a;
        r.base_vertex = args.b;
        break;
    case Method::Instanced:
        r.instances = Mutated(Mutant::InstancedStartSwapped) ? args.b : args.a;
        r.base_vertex = Mutated(Mutant::InstancedStartSwapped) ? args.a : args.b;
        break;
    case Method::IndexedInstanced:
        r.instances = args.a;
        r.index_offset = args.b;
        r.base_vertex = args.c;
        break;
    case Method::kCount:
        break;
    }
    if (!indexed) r.index_offset = 0;
    return r;
}

enum class Gate : u8 {
    Take, NotOn, WholeNotFeed, RecordsNotUsed, TakenOff, Trace, NotCaptured, BindingsLost, NoVertexShader, OtherStages,
    ZeroCount, IndexUnknown, ClearMayRun, NoRoom, kCount
};
inline constexpr u32 kGates = static_cast<u32>(Gate::kCount);
inline constexpr std::array<const char*, kGates> kGateNames = {
    "flushes skipped", "off", "GX whole not at =1", "records not used (LANTERN_GX_RECORDS=3)", "GX whole taken off", "trace on",
    "whole state not captured", "bindings not from the record", "no vertex shader", "hull, domain or geometry stage",
    "no vertices", "index buffer unknown", "a deferred clear may run", "no room for a token"};

struct EntryFacts {
    bool on = false;
    bool whole_feed = false;
    bool records_used = false;
    bool taken_off = false;
    bool trace = false;
    bool captured = false;
    bool bindings_covered = false;
    bool vertex_shader = false;
    bool plain_stages = false;
    bool indexed = false;
    bool index_known = false;
    bool clear_may_run = false;
    u32 count = 0;
};

inline Gate GateOf(const EntryFacts& f) {
    if (!f.on) return Gate::NotOn;
    if (!f.whole_feed && !Mutated(Mutant::GateIgnoresWhole)) return Gate::WholeNotFeed;
    if (!f.records_used) return Gate::RecordsNotUsed;
    if (f.taken_off && !Mutated(Mutant::GateIgnoresTakeOff)) return Gate::TakenOff;
    if (f.trace) return Gate::Trace;
    if (!f.captured) return Gate::NotCaptured;
    if (!f.bindings_covered && !Mutated(Mutant::GateTakesLostBindings)) return Gate::BindingsLost;
    if (!f.vertex_shader) return Gate::NoVertexShader;
    if (!f.plain_stages && !Mutated(Mutant::GateTakesHull)) return Gate::OtherStages;
    if (f.count == 0 && !Mutated(Mutant::GateTakesZeroCount)) return Gate::ZeroCount;
    if (f.indexed && !f.index_known && !Mutated(Mutant::GateTakesUnknownIndex)) return Gate::IndexUnknown;
    if (f.clear_may_run && !Mutated(Mutant::GateIgnoresClear)) return Gate::ClearMayRun;
    return Gate::Take;
}

inline constexpr u32 kStagesVertexPixel = 0, kStagesVertexPixelAlt = 0x200;

inline bool PlainStages(u32 stage_config) {
    return stage_config == kStagesVertexPixel || stage_config == kStagesVertexPixelAlt;
}

inline bool Replaced(u64 recorded, u64 bound) {
    return recorded != bound && recorded + 1 >= 2;
}

struct OutputView {
    u32 sets = 0;
    u32 color_targets = 0;
    std::array<u64, 8> recorded_color{};
    std::array<u64, 8> bound_color{};
    std::array<u32, 8> color_flags{};
    u64 recorded_depth = 0;
    u64 bound_depth = 0;
    u32 depth_flags = 0;
};

inline constexpr u32 kColorClearFlags = 0x8b, kDepthClearFlags = 0x8;

inline bool ClearMayRun(const OutputView& v) {
    const u32 targets = std::min<u32>(v.color_targets, 8);
    for (u32 i = 0; i < targets; ++i) {
        if (Replaced(v.recorded_color[i], v.bound_color[i]) && (v.color_flags[i] & kColorClearFlags)) return true;
    }
    return Replaced(v.recorded_depth, v.bound_depth) && (v.depth_flags & kDepthClearFlags);
}

template <typename Action> Action StageBAction(Action decided, bool body_skipped, bool whole_off) {
    if (!body_skipped || whole_off) return decided;
    if (Mutated(Mutant::StageBRegistersSkipped)) return decided;
    if (Mutated(Mutant::StageBComparesSkipped) && decided == Action::TakeAndCompare) return decided;
    return Action::Take;
}

struct BodyCounts {
    u64 entries = 0;
    u64 gates[kGates]{};
};
static_assert(std::is_trivially_copyable_v<BodyCounts> && sizeof(BodyCounts) % sizeof(u64) == 0);

inline std::size_t FormatBodyLine(char* out, std::size_t size, Mode mode, const BodyCounts& c, double seconds) {
    using ull = unsigned long long;
    LineBuilder line(out, size);
    line.Add("GX body gate (LANTERN_GX_BODY=%d, %.0f s): %llu draws, %s %llu", ModeNumber(mode), seconds, ull(c.entries),
             mode == Mode::Body ? "flushes skipped" : "would skip their flushes", ull(c.gates[0]));
    bool first = true;
    for (u32 g = 1; g < kGates; ++g) {
        if (!c.gates[g]) continue;
        line.Add("%s%s %llu", first ? "; ran their flushes: " : ", ", kGateNames[g], ull(c.gates[g]));
        first = false;
    }
    return line.Used();
}
}
