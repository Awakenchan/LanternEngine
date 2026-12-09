// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/gx_decode_skip.h"
#include "gpu/shim/engine/gx_draws.h"
#include "video_core/amdgpu/pm4_opcodes.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace {
namespace S = BbEngine::GxDecodeSkip;
namespace W = BbEngine::GxWhole;
using Op = AmdGpu::PM4ItOpcode;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

int g_failed = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAILED: %s\n", what);
        ++g_failed;
    }
}

constexpr bool Same(Op op, u32 value) {
    return static_cast<u32>(op) == value;
}
static_assert(Same(Op::Nop, S::kOpNop));
static_assert(Same(Op::IndexBufferSize, S::kOpIndexBufferSize));
static_assert(Same(Op::IndexBase, S::kOpIndexBase));
static_assert(Same(Op::ContextControl, S::kOpContextControl));
static_assert(Same(Op::IndexType, S::kOpIndexType));
static_assert(Same(Op::NumInstances, S::kOpNumInstances));
static_assert(Same(Op::SetConfigReg, S::kOpSetConfigReg));
static_assert(Same(Op::SetContextReg, S::kOpSetContextReg));
static_assert(Same(Op::SetShReg, S::kOpSetShReg));
static_assert(Same(Op::SetUconfigReg, S::kOpSetUconfigReg));
static_assert(S::kBindTag == BbEngine::GxDraws::kBindTag);
static_assert(S::kWords == 0xD000);
static_assert(S::kConfig == 0x2000 && S::kSh == 0x2C00);
static_assert(S::kContext == 0xA000 && S::kUconfig == 0xC000);
static_assert(S::kDepthInfo == 0xA010 && S::kColorBase == 0xA318 && S::kColorCmask == 0xA31F);
static_assert(S::kColorBase + S::kColorStride == 0xA327 && S::kColorCmask + S::kColorStride == 0xA32E);
static_assert(S::kComputeSh == S::kSh + 0x200);

u32 Header(u32 opcode, u32 payload) {
    return (3u << 30) | ((payload - 1) << 16) | (opcode << 8);
}

std::vector<u32> Set(u32 opcode, u32 first, std::initializer_list<u32> values) {
    std::vector<u32> p;
    p.push_back(Header(opcode, u32(values.size()) + 1));
    p.push_back(first - S::SetBase(opcode));
    for (u32 v : values) p.push_back(v);
    return p;
}

std::vector<u32> Bind(std::initializer_list<std::pair<u32, std::vector<u32>>> groups) {
    std::vector<u32> body{S::kBindTag};
    for (const auto& [offset, values] : groups) {
        body.push_back(offset << 16 | u32(values.size()));
        body.insert(body.end(), values.begin(), values.end());
    }
    std::vector<u32> p{Header(S::kOpNop, u32(body.size()))};
    p.insert(p.end(), body.begin(), body.end());
    return p;
}

std::vector<u32> Plain(u32 opcode, u32 payload) {
    std::vector<u32> p{Header(opcode, payload)};
    p.resize(payload + 1, 0);
    return p;
}

constexpr u32 kBlend = S::kContext + 0x1e0;
constexpr u32 kDepthControl = S::kContext + 0x200;
constexpr u32 kClip = S::kContext + 0x204;
constexpr u32 kVsUser = S::kVsUserData;
constexpr u32 kAaConfig = S::kContext + 0x2f8;

std::vector<W::Value> Record() {
    std::vector<W::Value> values;
    for (u32 i = 0; i < 8; ++i) values.push_back({W::CbBlendControl, kBlend + i, 0x100 + i, ~0u});
    values.push_back({W::DbDepthControl, kDepthControl, 0x77, ~0u});
    values.push_back({W::PaClClipCntl, kClip, 0x5, W::kClipMask});
    return values;
}

void TestStaticClasses() {
    Check(S::StaticClass(kVsUser) == S::Word::UserData, "VS user data is user data");
    Check(S::StaticClass(S::kPsUserData + 15) == S::Word::UserData, "the last PS user data word is user data");
    Check(S::StaticClass(S::kPsUserData + 16) == S::Word::Shader, "past the PS user data is another shader register");
    Check(S::StaticClass(kAaConfig) == S::Word::Kept, "PA_SC_AA_CONFIG is kept, not in the record");
    Check(S::StaticClass(S::kUconfig + 0x24c) == S::Word::Token, "VGT_NUM_INDICES comes with the token");
    Check(S::StaticClass(kBlend) == S::Word::Unset, "a record field the draw did not set is unset");
    Check(S::StaticClass(S::kComputeSh + 4) == S::Word::Compute, "compute SH words are compute");
    Check(S::StaticClass(S::kContext + 0x3ff) == S::Word::Context, "an unlisted context word is other context");
    Check(S::StaticClass(S::kWords) == S::Word::Outside, "past the file is outside");
    Check(S::HintStart(S::kColorBase + 3 * S::kColorStride) && S::HintStart(S::kColorCmask + 7 * S::kColorStride) &&
              S::HintStart(S::kDepthInfo) && !S::HintStart(S::kColorBase + 1),
          "CB base, CB CMASK and DB_Z_INFO starts carry extent hints");
}

void TestCover() {
    auto cover = std::make_unique<S::Cover>();
    const auto values = Record();
    cover->Build(values);
    Check(cover->ClassOf(kBlend + 3) == S::Word::Full, "a full-mask value sets its word whole");
    Check(cover->ClassOf(kClip) == S::Word::Masked, "a masked value sets its word in part");
    Check(cover->ValueOf(kDepthControl) == 0x77, "the cover holds the record's value");
    const std::vector<W::Value> halves = {{W::PaClClipCntl, kClip, 0x1, 0x0000ffff}, {W::PaClClipCntl, kClip, 0x20000, 0xffff0000}};
    cover->Build(halves);
    Check(cover->ClassOf(kClip) == S::Word::Full, "two halves together set the word whole");
    Check(cover->ValueOf(kClip) == 0x20001, "two halves merge their values");
    Check(cover->ClassOf(kBlend) == S::Word::Unset, "a new build forgets the last draw's words");
    cover->PresetGeneration(~0u);
    cover->Build(values);
    Check(cover->ClassOf(kBlend) == S::Word::Full && cover->ClassOf(kClip) == S::Word::Masked, "the generation wraps cleanly");
}

S::Kind Note(S::Run& run, const std::vector<u32>& packet, bool token = false) {
    return S::NotePacket(run, std::span<const u32>(packet), token);
}

void TestPackets() {
    S::Run run;
    Check(Note(run, Set(S::kOpSetContextReg, kBlend, {1, 2})) == S::Kind::Register, "SET_CONTEXT_REG is a register packet");
    Check(Note(run, Bind({{0x4c, {1, 2}}, {0x0c, {3}}})) == S::Kind::Bind, "a bind-tag NOP is a bind packet");
    Check(Note(run, Plain(S::kOpNop, 2)) == S::Kind::Neutral, "a marker NOP is neutral");
    Check(Note(run, Plain(S::kOpIndexType, 1)) == S::Kind::Index, "INDEX_TYPE is an index packet");
    Check(run.packet_count == 4 && run.range_count == 3, "four packets and three ranges are noted");
    Check(run.ranges[1].first == kVsUser && run.ranges[1].count == 2 && run.ranges[2].first == S::kPsUserData &&
              run.ranges[2].count == 1,
          "bind ranges land on the SH user data");
    Check(Note(run, Plain(0x3c, 6)) == S::Kind::Stop, "WAIT_REG_MEM cuts the run");
    Check(run.packet_count == 0 && run.range_count == 0, "a cut empties the run");
    Check(Note(run, Plain(S::kOpNop, 4), true) == S::Kind::Token && run.packet_count == 0, "the token is not part of its run");
    Check(Note(run, Set(S::kOpSetContextReg, S::kColorBase + S::kColorStride, {1, 2, 3})) == S::Kind::Register && run.packets[0].hint,
          "a CB base packet keeps its hint");
    S::Run full;
    for (u32 i = 0; i < S::kMaxPackets + 1; ++i) Note(full, Set(S::kOpSetContextReg, kBlend, {1}));
    Check(full.overflow, "too many packets overflow the run");
    S::Clear(full);
    Check(!full.overflow && full.packet_count == 0, "clear resets the overflow");
    S::Run torn;
    std::vector<u32> bad = Bind({{0x4c, {1, 2}}});
    bad[2] = (0x4c << 16) | 9;
    Note(torn, bad);
    Check(torn.overflow, "a bind range past its packet overflows the run");
}

void TestJudge() {
    auto cover = std::make_unique<S::Cover>();
    const auto values = Record();
    cover->Build(values);
    S::Run run;
    Note(run, Set(S::kOpSetContextReg, kBlend, {0x100, 0x101, 0x102, 0x103}));
    Note(run, Set(S::kOpSetContextReg, kDepthControl, {0x77}));
    Note(run, Set(S::kOpSetContextReg, kClip, {0x5}));
    Note(run, Bind({{0x4c, {1, 2}}}));
    Note(run, Set(S::kOpSetContextReg, kBlend + 6, {0x106, 0x107, 0}));
    Note(run, Plain(S::kOpNop, 2));
    Note(run, Set(S::kOpSetShReg, S::kComputeSh + 2, {9}));
    Note(run, Bind({{0x4c, {1}}, {0x0c, {2}}}));
    const S::Judged j = S::Judge(run, *cover);
    Check(j.packets == 8 && j.register_packets == 7, "seven register packets of eight");
    Check(j.skippable_packets == 2 && j.skipped == 0b11, "only the two packets set whole by the record are skippable");
    Check(j.dwords[u32(S::Word::Full)] == 7, "seven words set whole");
    Check(j.dwords[u32(S::Word::Masked)] == 1, "one word set in part");
    Check(j.dwords[u32(S::Word::UserData)] == 4, "four user data words");
    Check(j.dwords[u32(S::Word::Compute)] == 1, "one compute word");
    Check(j.skippable_dwords == 6 + 3, "the skippable dwords are the two packets' dwords");
    Check(j.batchable_packets == 7, "every register packet without a hint is batchable");
    S::Run hint;
    Note(hint, Set(S::kOpSetContextReg, S::kColorBase, {1}));
    std::vector<W::Value> target = {{W::CbColorTarget, S::kColorBase, 1, ~0u}};
    cover->Build(target);
    const S::Judged h = S::Judge(hint, *cover);
    Check(h.skippable_packets == 0 && h.batchable_packets == 0, "a hint packet is never skipped or batched");
    S::Run over;
    for (u32 i = 0; i < S::kMaxPackets + 2; ++i) Note(over, Set(S::kOpSetContextReg, S::kColorBase + 1, {1}));
    Check(S::Judge(over, *cover).skippable_packets == 0, "an overflowing run skips nothing");
}

void TestCompare() {
    auto cover = std::make_unique<S::Cover>();
    const auto values = Record();
    cover->Build(values);
    S::Run run;
    Note(run, Set(S::kOpSetContextReg, kBlend, {0x100, 0x101}));
    Note(run, Set(S::kOpSetContextReg, kClip, {0x5}));
    const S::Judged j = S::Judge(run, *cover);
    std::vector<u32> file(S::kWords, 0);
    file[kBlend] = 0x100;
    file[kBlend + 1] = 0x101;
    file[kClip] = 0xdead0005;
    S::Compared c = S::CompareSkipped(run, j, *cover, file);
    Check(c.checked == 2 && c.differ == 0, "equal decoded words do not differ");
    file[kBlend + 1] = 0x999;
    c = S::CompareSkipped(run, j, *cover, file);
    Check(c.differ == 1 && c.first.word == kBlend + 1 && c.first.record == 0x101 && c.first.decoded == 0x999,
          "a decoded word unlike the record differs, with its evidence");
    char line[256];
    S::FormatDifference(line, sizeof line, c.first, 7);
    Check(std::string(line).find("register 0xa1e1") != std::string::npos && std::string(line).find("record 00000101") != std::string::npos,
          "the difference line names both values");
}

void TestEligibility() {
    S::Facts f{true, true, true, true, false, false, false};
    Check(S::LeftOf(f, false) == S::Left::Eligible, "a captured record with a vertex shader is eligible");
    Check(S::LeftOf(f, true) == S::Left::Overflow, "an overflowing run is left out");
    S::Facts r = f;
    r.rect_list = true;
    Check(S::LeftOf(r, false) == S::Left::RectList, "rect lists are left out");
    S::Facts p = f;
    p.predicated = true;
    Check(S::LeftOf(p, false) == S::Left::Predicated, "predicated draws are left out");
    S::Facts h = f;
    h.hull_or_geometry = true;
    Check(S::LeftOf(h, false) == S::Left::HullOrGeometry, "hull or geometry stages are left out");
    S::Facts n = f;
    n.record = false;
    Check(S::LeftOf(n, false) == S::Left::NoRecord, "no record is left out");
    S::Facts l = f;
    l.payload = false;
    Check(S::LeftOf(l, false) == S::Left::NoPayload, "a lost record is left out");
    S::Facts c = f;
    c.captured = false;
    Check(S::LeftOf(c, false) == S::Left::NotCaptured, "an uncaptured record is left out");
    S::Facts v = f;
    v.vertex_shader = false;
    Check(S::LeftOf(v, false) == S::Left::NoVertexShader, "no vertex shader is left out");
}

void TestCounts() {
    S::Counts counts;
    S::Judged j;
    j.packets = 5;
    j.register_packets = 4;
    j.skippable_packets = 3;
    j.register_dwords = 40;
    j.skippable_dwords = 20;
    j.batchable_packets = 4;
    j.dwords[u32(S::Word::Full)] = 30;
    S::CountToken(counts, S::Left::Eligible);
    S::CountToken(counts, S::Left::NoRecord);
    S::CountJudged(counts, S::Left::Eligible, j);
    S::CountJudged(counts, S::Left::NoRecord, j);
    Check(counts.tokens == 2 && counts.eligible == 1 && counts.left[u32(S::Left::NoRecord)] == 1, "tokens counted by verdict");
    Check(counts.judged_tokens == 2 && counts.judged_eligible == 1, "judged draws counted apart from all tokens");
    Check(counts.skippable_packets == 3 && counts.all_register_packets == 8, "eligible draws only add to the skip counts");
    S::Compared c;
    c.checked = 4;
    c.differ = 1;
    S::CountCompare(counts, c);
    Check(counts.compared_draws == 1 && counts.differ_draws == 1 && counts.differ_words == 1, "differences counted");
    counts.frames = 1;
    char line[2048];
    S::FormatLine(line, sizeof line, S::Mode::Compare, counts);
    const std::string text(line);
    Check(text.find("Decode skip census (LANTERN_DECODE_SKIP=2") == 0, "the line names its switch");
    Check(text.find("1 differ in 1 draws") != std::string::npos, "the compare part is printed at =2");
    S::FormatLine(line, sizeof line, S::Mode::Off, counts);
    Check(std::string(line).find("compared") == std::string::npos, "=0 prints no compare part");
    char tiny[24];
    const std::size_t used = S::FormatLine(tiny, sizeof tiny, S::Mode::Compare, counts);
    Check(used < sizeof tiny && tiny[used] == '\0', "the line stays inside its buffer");
}

void TestSuspect() {
    S::Counts c;
    c.tokens = S::kSuspectTokens;
    Check(S::InstrumentSuspect(S::Mode::Off, c), "many tokens and none eligible is suspect");
    c.eligible = 10;
    c.judged_tokens = 10;
    Check(!S::InstrumentSuspect(S::Mode::Off, c), "eligible draws at =0 are not suspect");
    Check(S::InstrumentSuspect(S::Mode::Compare, c), "eligible draws never compared at =2 are suspect");
    c.compared_draws = 10;
    c.skippable_packets = 5;
    Check(S::InstrumentSuspect(S::Mode::Compare, c), "skippable packets with no checked words are suspect");
    c.checked_words = 50;
    Check(!S::InstrumentSuspect(S::Mode::Compare, c), "checked words clear the suspicion");
    S::Counts quiet;
    quiet.tokens = S::kSuspectTokens;
    quiet.eligible = 1;
    Check(S::InstrumentSuspect(S::Mode::Off, quiet), "many tokens and none judged is suspect");
    Check(S::ModeOf(0) == S::Mode::Off && S::ModeOf(1) == S::Mode::Use && S::ModeOf(2) == S::Mode::Compare, "switch values map to modes");
}

void TestSampling() {
    u32 judged = 0;
    for (u64 i = 0; i < 64; ++i) judged += S::ShouldJudge(S::Mode::Off, i);
    Check(judged == 64 / S::kSampleEvery, "=0 judges one token in eight");
    judged = 0;
    for (u64 i = 0; i < 64; ++i) judged += S::ShouldJudge(S::Mode::Compare, i);
    Check(judged == 64, "=2 judges every token");
}

int RunSuite() {
    g_failed = 0;
    TestStaticClasses();
    TestCover();
    TestPackets();
    TestJudge();
    TestCompare();
    TestEligibility();
    TestCounts();
    TestSuspect();
    TestSampling();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_DECODE_SKIP_MUTANTS
    using S::Mutant;
    int survivors = 0;
    for (int m = 0; m < static_cast<int>(Mutant::kCount); ++m) {
        S::selected_mutant = static_cast<Mutant>(m);
        const int found = RunSuite();
        if (m == static_cast<int>(Mutant::None)) {
            if (found) {
                std::printf("decode skip mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("decode skip mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("decode skip mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("decode skip mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("decode skip: %d failures\n", g_failed);
        return 1;
    }
    std::printf("decode skip: all tests passed\n");
    return 0;
#endif
}
