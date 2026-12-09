// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "gx_whole.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <type_traits>
#include <vector>

namespace BbEngine::GxDecodeSkip {
using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using GxWhole::Value;

enum class Mode : u8 { Off, Use, Compare };
inline constexpr const char* kSwitch = "LANTERN_DECODE_SKIP";

inline Mode ModeOf(int value) {
    return value >= 2 ? Mode::Compare : value == 1 ? Mode::Use : Mode::Off;
}

inline int ModeNumber(Mode mode) {
    return mode == Mode::Compare ? 2 : mode == Mode::Use ? 1 : 0;
}

inline constexpr u32 kWords = GxWhole::kRegisterWords;
inline constexpr u32 kConfig = 0x2000, kSh = GxWhole::kSh, kContext = GxWhole::kContext, kUconfig = GxWhole::kUconfig;
inline constexpr u32 kPsUserData = kSh + 0x00c, kVsUserData = kSh + 0x04c, kUserDataWords = 16;
inline constexpr u32 kComputeSh = kSh + 0x200;
inline constexpr u32 kDepthInfo = kContext + 0x010, kColorBase = kContext + 0x318, kColorCmask = kContext + 0x31f;
inline constexpr u32 kColorStride = GxWhole::kColorStride, kColorTargets = GxWhole::kColorTargets;
inline constexpr u32 kBindTag = 0xbb5e0000u;

inline constexpr u32 kOpNop = 0x10, kOpIndexBufferSize = 0x13, kOpIndexBase = 0x26, kOpContextControl = 0x28;
inline constexpr u32 kOpIndexType = 0x2a, kOpNumInstances = 0x2f, kOpSetConfigReg = 0x68, kOpSetContextReg = 0x69;
inline constexpr u32 kOpSetShReg = 0x76, kOpSetUconfigReg = 0x79;

inline constexpr u32 kMaxRanges = 128, kMaxPackets = 64;
inline constexpr u32 kSuspectTokens = 4096, kSampleEvery = 8;

enum class Mutant : u8 {
    None, MaskOverwrites, MaskedSkippable, HintSkippable, BindLastRangeDropped, StopKeepsRun, PredicatedEligible,
    RectListEligible, OverflowEligible, CompareIgnoresValue, JudgeSkipsLastRange, ClearKeepsPackets, UserDataSkippable,
    ComputeSkippable, NeverSamples, kCount
};
#ifdef LANTERN_DECODE_SKIP_MUTANTS
inline Mutant selected_mutant = Mutant::None;
inline bool Mutated(Mutant mutant) {
    return selected_mutant == mutant;
}
#else
inline constexpr bool Mutated(Mutant) {
    return false;
}
#endif

enum class Word : u8 { Full, Masked, Unset, UserData, Kept, Token, Shader, Compute, Context, Uconfig, Config, Outside, kCount };
inline constexpr u32 kWordClasses = static_cast<u32>(Word::kCount);
inline constexpr std::array<const char*, kWordClasses> kWordNames = {
    "set whole by the record", "set in part by the record", "a record field left unset", "user data",
    "kept (outside the record)", "carried by the token", "other shader", "compute", "other context", "uconfig",
    "config", "outside the file"};

inline Word BankOf(u32 word) {
    if (word >= kWords) return Word::Outside;
    if (word >= kUconfig) return Word::Uconfig;
    if (word >= kContext) return Word::Context;
    if (word >= kComputeSh) return Word::Compute;
    if (word >= kSh) return Word::Shader;
    return Word::Config;
}

inline bool IsUserData(u32 word) {
    return (word >= kPsUserData && word < kPsUserData + kUserDataWords) || (word >= kVsUserData && word < kVsUserData + kUserDataWords);
}

inline Word StaticClassOf(u32 word) {
    if (word >= kWords) return Word::Outside;
    if (IsUserData(word)) return Word::UserData;
    for (const GxWhole::FieldInfo& field : GxWhole::kFieldInfo) {
        if (word < field.first || word >= field.first + field.count) continue;
        if (field.source == GxWhole::Source::Kept) return Word::Kept;
        if (field.source == GxWhole::Source::Token) return Word::Token;
        return Word::Unset;
    }
    return BankOf(word);
}

inline const std::vector<u8>& StaticTable() {
    static const std::vector<u8> table = [] {
        std::vector<u8> built(kWords);
        for (u32 word = 0; word < kWords; ++word) built[word] = static_cast<u8>(StaticClassOf(word));
        return built;
    }();
    return table;
}

inline Word StaticClass(u32 word) {
    return word < kWords ? static_cast<Word>(StaticTable()[word]) : Word::Outside;
}

inline bool HintStart(u32 word) {
    if (word == kDepthInfo) return true;
    for (u32 target = 0; target < kColorTargets; ++target) {
        if (word == kColorBase + target * kColorStride || word == kColorCmask + target * kColorStride) return true;
    }
    return false;
}

class Cover {
public:
    Cover() : stamp_(kWords, 0), mask_(kWords, 0), set_(kWords, 0) {}

    void Build(std::span<const Value> values) {
        if (++generation_ == 0) {
            std::fill(stamp_.begin(), stamp_.end(), 0u);
            generation_ = 1;
        }
        for (const Value& v : values) {
            if (v.reg >= kWords || v.mask == 0) continue;
            if (stamp_[v.reg] != generation_) {
                stamp_[v.reg] = generation_;
                mask_[v.reg] = 0;
                set_[v.reg] = 0;
            }
            mask_[v.reg] = Mutated(Mutant::MaskOverwrites) ? v.mask : mask_[v.reg] | v.mask;
            set_[v.reg] = (set_[v.reg] & ~v.mask) | (v.value & v.mask);
        }
    }

    void PresetGeneration(u32 generation) {
        generation_ = generation;
    }

    u32 MaskOf(u32 word) const {
        return word < kWords && stamp_[word] == generation_ ? mask_[word] : 0;
    }

    u32 ValueOf(u32 word) const {
        return word < kWords && stamp_[word] == generation_ ? set_[word] : 0;
    }

    Word ClassOf(u32 word) const {
        const u32 mask = MaskOf(word);
        if (mask == ~0u) return Word::Full;
        if (mask) return Word::Masked;
        return StaticClass(word);
    }

private:
    std::vector<u32> stamp_;
    std::vector<u32> mask_;
    std::vector<u32> set_;
    u32 generation_ = 0;
};

enum class Kind : u8 { Register, Bind, Index, Neutral, Stop, Token };

struct Range {
    u32 first;
    u32 count;
    u16 packet;
};

struct PacketInfo {
    Kind kind = Kind::Neutral;
    bool hint = false;
    u32 dwords = 0;
};

struct Run {
    std::array<Range, kMaxRanges> ranges{};
    u32 range_count = 0;
    std::array<PacketInfo, kMaxPackets> packets{};
    u32 packet_count = 0;
    bool overflow = false;
};

inline void Clear(Run& run) {
    run.range_count = 0;
    if (!Mutated(Mutant::ClearKeepsPackets)) run.packet_count = 0;
    run.overflow = false;
}

inline u32 Opcode(u32 header) {
    return (header >> 8) & 0xff;
}

inline u32 PayloadWords(u32 header) {
    return ((header >> 16) & 0x3fff) + 1;
}

inline u32 SetBase(u32 opcode) {
    switch (opcode) {
    case kOpSetConfigReg: return kConfig;
    case kOpSetContextReg: return kContext;
    case kOpSetShReg: return kSh;
    case kOpSetUconfigReg: return kUconfig;
    default: return 0;
    }
}

inline Kind KindOf(std::span<const u32> packet, bool token) {
    if (token) return Kind::Token;
    if (packet.empty() || (packet[0] >> 30) != 3) return Kind::Stop;
    const u32 opcode = Opcode(packet[0]);
    if (SetBase(opcode)) return Kind::Register;
    switch (opcode) {
    case kOpNop: return packet.size() > 1 && packet[1] == kBindTag ? Kind::Bind : Kind::Neutral;
    case kOpContextControl: return Kind::Neutral;
    case kOpIndexType:
    case kOpIndexBase:
    case kOpNumInstances:
    case kOpIndexBufferSize: return Kind::Index;
    default: return Kind::Stop;
    }
}

inline bool AddRange(Run& run, u32 first, u32 count, u16 packet) {
    if (run.range_count >= kMaxRanges) {
        run.overflow = true;
        return false;
    }
    run.ranges[run.range_count++] = {first, count, packet};
    return true;
}

inline Kind NotePacket(Run& run, std::span<const u32> packet, bool token) {
    const Kind kind = KindOf(packet, token);
    if (kind == Kind::Stop) {
        if (!Mutated(Mutant::StopKeepsRun)) Clear(run);
        return kind;
    }
    if (kind == Kind::Token) return kind;
    if (run.packet_count >= kMaxPackets) {
        run.overflow = true;
        return kind;
    }
    const u16 index = static_cast<u16>(run.packet_count++);
    PacketInfo& info = run.packets[index];
    info = {kind, false, static_cast<u32>(packet.size())};
    const u32 words = PayloadWords(packet[0]);
    const std::size_t end = std::min<std::size_t>(packet.size(), std::size_t(words) + 1);
    if (kind == Kind::Register) {
        if (end < 2) return kind;
        const u32 first = SetBase(Opcode(packet[0])) + (packet[1] & 0xffff);
        info.hint = SetBase(Opcode(packet[0])) == kContext && HintStart(first);
        if (words > 1) AddRange(run, first, words - 1, index);
        return kind;
    }
    if (kind != Kind::Bind) return kind;
    std::size_t at = 2;
    u32 found = 0;
    std::array<Range, kMaxRanges> local{};
    while (at < end) {
        const u32 offset = packet[at] >> 16, count = packet[at] & 0xffff;
        if (at + 1 + count > end) {
            run.overflow = true;
            break;
        }
        if (found < kMaxRanges) local[found++] = {kSh + offset, count, index};
        at += count + 1;
    }
    if (Mutated(Mutant::BindLastRangeDropped) && found) --found;
    for (u32 i = 0; i < found; ++i) {
        if (local[i].count) AddRange(run, local[i].first, local[i].count, index);
    }
    return kind;
}

struct Judged {
    u32 packets = 0, register_packets = 0, skippable_packets = 0, register_dwords = 0, skippable_dwords = 0;
    u32 batchable_packets = 0;
    std::array<u32, kWordClasses> dwords{};
    u64 skipped = 0;
    bool overflow = false;
};

inline bool Skippable(Word word) {
    if (word == Word::Full) return true;
    if (word == Word::Masked && Mutated(Mutant::MaskedSkippable)) return true;
    if (word == Word::UserData && Mutated(Mutant::UserDataSkippable)) return true;
    if (word == Word::Compute && Mutated(Mutant::ComputeSkippable)) return true;
    return false;
}

inline Judged Judge(const Run& run, const Cover& cover) {
    Judged out;
    out.overflow = run.overflow;
    out.packets = run.packet_count;
    std::array<bool, kMaxPackets> blocked{};
    std::array<u32, kMaxPackets> last{};
    for (u32 r = 0; r < run.range_count; ++r) last[run.ranges[r].packet] = r + 1;
    for (u32 r = 0; r < run.range_count; ++r) {
        const Range& range = run.ranges[r];
        const bool final_range = last[range.packet] == r + 1;
        for (u32 w = 0; w < range.count; ++w) {
            const Word word = cover.ClassOf(range.first + w);
            ++out.dwords[static_cast<u32>(word)];
            if (final_range && Mutated(Mutant::JudgeSkipsLastRange)) continue;
            if (!Skippable(word)) blocked[range.packet] = true;
        }
    }
    for (u32 p = 0; p < run.packet_count; ++p) {
        const PacketInfo& info = run.packets[p];
        if (info.kind != Kind::Register && info.kind != Kind::Bind) continue;
        ++out.register_packets;
        out.register_dwords += info.dwords;
        const bool hint = info.hint && !Mutated(Mutant::HintSkippable);
        if (!hint) ++out.batchable_packets;
        if (run.overflow || hint || blocked[p] || last[p] == 0) continue;
        ++out.skippable_packets;
        out.skippable_dwords += info.dwords;
        out.skipped |= u64(1) << p;
    }
    return out;
}

struct Difference {
    u32 word = 0;
    u32 record = 0;
    u32 decoded = 0;
};

struct Compared {
    u32 checked = 0;
    u32 differ = 0;
    Difference first{};
};

inline Compared CompareSkipped(const Run& run, const Judged& judged, const Cover& cover, std::span<const u32> file) {
    Compared out;
    for (u32 r = 0; r < run.range_count; ++r) {
        const Range& range = run.ranges[r];
        if (!((judged.skipped >> range.packet) & 1)) continue;
        for (u32 w = 0; w < range.count; ++w) {
            const u32 word = range.first + w;
            if (word >= file.size()) continue;
            ++out.checked;
            const u32 mask = cover.MaskOf(word);
            const u32 record = cover.ValueOf(word);
            const u32 decoded = file[word];
            if (Mutated(Mutant::CompareIgnoresValue)) continue;
            if (((record ^ decoded) & mask) == 0) continue;
            if (!out.differ) out.first = {word, record, decoded};
            ++out.differ;
        }
    }
    return out;
}

enum class Left : u8 { Eligible, NoRecord, NoPayload, NotCaptured, NoVertexShader, RectList, HullOrGeometry, Predicated, Overflow, kCount };
inline constexpr u32 kLefts = static_cast<u32>(Left::kCount);
inline constexpr std::array<const char*, kLefts> kLeftNames = {
    "eligible", "no record", "record lost", "whole state not captured", "no vertex shader", "rect list",
    "hull or geometry stage", "predicated", "run too long"};

struct Facts {
    bool record = false;
    bool payload = false;
    bool captured = false;
    bool vertex_shader = false;
    bool rect_list = false;
    bool hull_or_geometry = false;
    bool predicated = false;
};

inline Left LeftOf(const Facts& f, bool overflow) {
    if (f.hull_or_geometry) return Left::HullOrGeometry;
    if (f.rect_list && !Mutated(Mutant::RectListEligible)) return Left::RectList;
    if (f.predicated && !Mutated(Mutant::PredicatedEligible)) return Left::Predicated;
    if (!f.record) return Left::NoRecord;
    if (!f.payload) return Left::NoPayload;
    if (!f.captured) return Left::NotCaptured;
    if (!f.vertex_shader) return Left::NoVertexShader;
    if (overflow && !Mutated(Mutant::OverflowEligible)) return Left::Overflow;
    return Left::Eligible;
}

struct Counts {
    u64 frames = 0, tokens = 0, eligible = 0, stops = 0;
    u64 left[kLefts]{};
    u64 judged_tokens = 0, judged_eligible = 0;
    u64 packets = 0, register_packets = 0, skippable_packets = 0, register_dwords = 0, skippable_dwords = 0;
    u64 dwords[kWordClasses]{};
    u64 all_register_packets = 0, all_batchable_packets = 0;
    u64 compared_draws = 0, checked_words = 0, differ_words = 0, differ_draws = 0;
};
static_assert(std::is_trivially_copyable_v<Counts>);

inline bool ShouldJudge(Mode mode, u64 token_index) {
    if (mode != Mode::Off) return true;
    if (Mutated(Mutant::NeverSamples)) return false;
    return token_index % kSampleEvery == 0;
}

inline void CountToken(Counts& counts, Left left) {
    ++counts.tokens;
    ++counts.left[static_cast<u32>(left)];
    counts.eligible += left == Left::Eligible;
}

inline void CountJudged(Counts& counts, Left left, const Judged& judged) {
    ++counts.judged_tokens;
    counts.all_register_packets += judged.register_packets;
    counts.all_batchable_packets += judged.batchable_packets;
    if (left != Left::Eligible) return;
    ++counts.judged_eligible;
    counts.packets += judged.packets;
    counts.register_packets += judged.register_packets;
    counts.skippable_packets += judged.skippable_packets;
    counts.register_dwords += judged.register_dwords;
    counts.skippable_dwords += judged.skippable_dwords;
    for (u32 c = 0; c < kWordClasses; ++c) counts.dwords[c] += judged.dwords[c];
}

inline void CountCompare(Counts& counts, const Compared& compared) {
    ++counts.compared_draws;
    counts.checked_words += compared.checked;
    counts.differ_words += compared.differ;
    counts.differ_draws += compared.differ != 0;
}

inline bool InstrumentSuspect(Mode mode, const Counts& c) {
    if (c.tokens >= kSuspectTokens && c.eligible == 0) return true;
    if (c.tokens >= kSuspectTokens && c.judged_tokens == 0) return true;
    if (mode == Mode::Off) return false;
    if (c.eligible > 0 && c.compared_draws == 0) return true;
    return c.skippable_packets > 0 && c.checked_words == 0;
}

inline std::size_t FormatLine(char* out, std::size_t size, Mode mode, const Counts& c) {
    if (!size) return 0;
    out[0] = '\0';
    std::size_t used = 0;
    const auto put = [&](int written) {
        if (written > 0) used += static_cast<std::size_t>(written);
        if (used >= size) used = size - 1;
    };
    using ull = unsigned long long;
    const double frames = c.frames ? double(c.frames) : 1.0;
    const auto per = [](u64 value, u64 count) { return count ? double(value) / double(count) : 0.0; };
    const auto share = [](u64 part, u64 whole) { return whole ? 100.0 * double(part) / double(whole) : 0.0; };
    put(std::snprintf(out + used, size - used,
                      "Decode skip census (LANTERN_DECODE_SKIP=%d, %llu frames): %.0f token draws/frame, %.1f%% eligible",
                      ModeNumber(mode), ull(c.frames), double(c.tokens) / frames, share(c.eligible, c.tokens)));
    bool first = true;
    for (u32 l = 1; l < kLefts; ++l) {
        if (!c.left[l]) continue;
        put(std::snprintf(out + used, size - used, "%s%s %.1f%%", first ? " (left out: " : ", ", kLeftNames[l], share(c.left[l], c.tokens)));
        first = false;
    }
    if (!first) put(std::snprintf(out + used, size - used, ")"));
    put(std::snprintf(out + used, size - used,
                      "; per eligible draw (%s) %.1f register packets in %.1f dwords, %.1f of them skippable (%.1f dwords, %.1f%% of the packets)",
                      mode == Mode::Off ? "one in 8 judged" : "every one judged", per(c.register_packets, c.judged_eligible), per(c.register_dwords, c.judged_eligible), per(c.skippable_packets, c.judged_eligible),
                      per(c.skippable_dwords, c.judged_eligible), share(c.skippable_packets, c.register_packets)));
    u64 words = 0;
    for (u32 w = 0; w < kWordClasses; ++w) words += c.dwords[w];
    first = true;
    for (u32 w = 0; w < kWordClasses; ++w) {
        if (!c.dwords[w]) continue;
        put(std::snprintf(out + used, size - used, "%s%s %.1f%%", first ? "; their register words: " : ", ", kWordNames[w], share(c.dwords[w], words)));
        first = false;
    }
    put(std::snprintf(out + used, size - used,
                      "; all token draws: %.1f register packets/draw, %.1f%% of them plain register writes; runs cut by other packets %.1f/frame",
                      per(c.all_register_packets, c.judged_tokens), share(c.all_batchable_packets, c.all_register_packets), double(c.stops) / frames));
    if (mode != Mode::Off) {
        put(std::snprintf(out + used, size - used, "; compared %llu draws, %llu skipped words, %llu differ in %llu draws",
                          ull(c.compared_draws), ull(c.checked_words), ull(c.differ_words), ull(c.differ_draws)));
    }
    if (InstrumentSuspect(mode, c)) put(std::snprintf(out + used, size - used, "\nINSTRUMENT SUSPECT: Decode skip census"));
    return used;
}

inline std::size_t FormatDifference(char* out, std::size_t size, const Difference& d, u64 draw) {
    if (!size) return 0;
    const int written = std::snprintf(out, size, "Decode skip: first difference at eligible draw %llu: register %#x (%s), record %08x, decoded %08x",
                                      static_cast<unsigned long long>(draw), d.word, kWordNames[static_cast<u32>(StaticClass(d.word))],
                                      d.record, d.decoded);
    if (written <= 0) {
        out[0] = '\0';
        return 0;
    }
    return static_cast<std::size_t>(written) < size ? static_cast<std::size_t>(written) : size - 1;
}
}
