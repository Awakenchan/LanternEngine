// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/gx_body.h"
#include "gpu/shim/bbport_native_calls.h"
#include "video_core/amdgpu/pm4_opcodes.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {
namespace B = BbEngine::GxBody;
namespace S = BbEngine::GxDecodeSkip;
namespace W = BbEngine::GxWhole;
namespace N = BbNativeCalls;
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

static_assert(static_cast<u32>(Op::Nop) == S::kOpNop && static_cast<u32>(Op::IndexBase) == S::kOpIndexBase);
static_assert(static_cast<u32>(Op::NumInstances) == S::kOpNumInstances && static_cast<u32>(Op::IndexType) == S::kOpIndexType);

u32 Type3(u32 opcode, u32 payload) {
    return 0xC0000000u | ((payload - 1) << 16) | (opcode << 8);
}

void PutContext(std::vector<u32>& s, u32 offset, std::initializer_list<u32> values) {
    s.push_back(Type3(S::kOpSetContextReg, u32(values.size()) + 1));
    s.push_back(offset);
    s.insert(s.end(), values);
}

void PutSh(std::vector<u32>& s, u32 offset, std::initializer_list<u32> values) {
    s.push_back(Type3(S::kOpSetShReg, u32(values.size()) + 1));
    s.push_back(offset);
    s.insert(s.end(), values);
}

void PutBind(std::vector<u32>& s, u32 offset, std::initializer_list<u32> values) {
    s.push_back(0xC0001000u | ((u32(values.size()) + 2 - 1) << 16));
    s.push_back(S::kBindTag);
    s.push_back((offset << 16) | u32(values.size()));
    s.insert(s.end(), values);
}

void PutIndexBase(std::vector<u32>& s, u64 address) {
    s.push_back(Type3(S::kOpIndexBase, 2));
    s.push_back(static_cast<u32>(address));
    s.push_back(static_cast<u32>(address >> 32));
}

void PutRecord(std::vector<u32>& s, u32 kind, u32 count, u32 stamp) {
    N::DrawRecord r;
    r.kind = kind;
    r.index_count = count;
    r.index_offset = kind == N::DrawIndexOffset ? 6 : 0;
    r.index_addr = kind == N::DrawIndex ? 0x10ab000000ull : 0;
    r.flags = N::CarriesInstances | N::CarriesBaseVertex;
    r.instances = 2;
    r.base_vertex = 9;
    u32 out[16] = {};
    const u32 n = N::EncodeRecordNop(r, out);
    if (stamp) N::SealRecordNop(out, stamp);
    s.insert(s.end(), out, out + n);
}

void PutToken(std::vector<u32>& s, u64 id, u32 key) {
    const auto token = B::Token(id, key);
    s.insert(s.end(), token.begin(), token.end());
}

struct Replayed {
    std::vector<u32> regs = std::vector<u32>(S::kWords, 0);
    std::vector<N::DrawRecord> draws;
    bool ok = true;
};

Replayed Replay(const std::vector<u32>& stream) {
    Replayed out;
    std::size_t at = 0;
    while (at < stream.size()) {
        const u32 header = stream[at];
        if ((header >> 30) != 3) {
            out.ok = false;
            return out;
        }
        const u32 payload = S::PayloadWords(header);
        if (at + 1 + payload > stream.size()) {
            out.ok = false;
            return out;
        }
        const u32* p = stream.data() + at;
        const u32 opcode = S::Opcode(header);
        if (const u32 base = S::SetBase(opcode)) {
            for (u32 i = 0; i + 1 < payload; ++i) out.regs[base + (p[1] & 0xffff) + i] = p[2 + i];
        } else if (opcode == S::kOpNop) {
            N::DrawRecord r;
            if (N::DecodeRecordNop(p, r)) out.draws.push_back(r);
        } else if (opcode == S::kOpIndexBase) {
            out.regs[B::kIndexBaseLow] = p[1];
            out.regs[B::kIndexBaseHigh] = p[2];
        }
        at += payload + 1;
    }
    return out;
}

bool SameDraws(const std::vector<N::DrawRecord>& a, const std::vector<N::DrawRecord>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].kind != b[i].kind || a[i].index_count != b[i].index_count || a[i].index_addr != b[i].index_addr ||
            a[i].index_offset != b[i].index_offset || a[i].instances != b[i].instances || a[i].base_vertex != b[i].base_vertex)
            return false;
    }
    return true;
}

void BuildDraw(std::vector<u32>& s, int draw, bool tokens, u32 stamp) {
    if (tokens) PutToken(s, u64(draw) + 1, stamp);
    PutContext(s, 0x200, {0x70u + u32(draw)});
    PutContext(s, 0x318, {0x1000u + u32(draw), 0x2000u, 0x3000u});
    PutBind(s, 0x0c, {0xaa00u + u32(draw), 0xbb00u});
    PutSh(s, 0x48, {0x5000u + u32(draw), 0x7u});
    PutIndexBase(s, 0x10ab000000ull + u64(draw) * 0x100);
    PutRecord(s, draw % 2 ? N::DrawIndex : N::DrawIndexOffset, 30u + u32(draw), stamp);
}

void TestToken() {
    const auto token = B::Token(0x123456789ull, 0xfeed);
    Check(token.size() == B::kTokenWords, "a token is 4 dwords");
    Check((token[0] >> 30) == 3 && S::Opcode(token[0]) == S::kOpNop, "a token is a type-3 NOP");
    Check(S::PayloadWords(token[0]) + 1 == B::kTokenWords, "a token's header spans exactly its 4 dwords");
    N::DrawRecord r;
    Check(!N::DecodeRecordNop(token.data(), r), "a token is not a record NOP, so stage A reads no draw from it");
    Check(B::IsToken(std::span<const u32>(token.data(), token.size())), "a token is recognised");
    const B::Decoded d = B::Decode(std::span<const u32>(token.data(), token.size()));
    Check(d.id == 0x23456789u && d.key == 0xfeed, "a token carries its id and key");
    Check(S::KindOf(std::span<const u32>(token.data(), token.size()), false) == S::Kind::Neutral, "the decode census sees a token as neutral");
    const std::array<u32, 4> bind = {0xC0021000u, S::kBindTag, 0, 0};
    Check(!B::IsToken(std::span<const u32>(bind.data(), bind.size())), "a bind NOP is not a token");
}

void TestStreamUnchanged() {
    std::vector<u32> plain, tokened;
    for (int draw = 0; draw < 6; ++draw) {
        BuildDraw(plain, draw, false, 0x40u + u32(draw));
        BuildDraw(tokened, draw, true, 0x40u + u32(draw));
    }
    const Replayed a = Replay(plain), b = Replay(tokened);
    Check(a.ok && b.ok, "both streams replay to their end");
    Check(a.regs == b.regs, "a stream with tokens decodes to the same register state as one without");
    Check(SameDraws(a.draws, b.draws) && a.draws.size() == 6, "a stream with tokens decodes to the same draws as one without");
}

void TestRoom() {
    Check(B::Room(0x1000, 0x1010), "16 bytes hold a token");
    Check(!B::Room(0x1000, 0x100c), "12 bytes do not hold a token");
    Check(!B::Room(0, 0x100), "no cursor, no token");
    Check(!B::Room(0x2000, 0x1000), "a cursor past the end holds no token");
}

void TestIds() {
    std::atomic<u64> shared{0};
    B::IdBlock a, b;
    std::set<u64> seen;
    bool unique = true, nonzero = true;
    for (int i = 0; i < 200; ++i) {
        const u64 x = B::NextId(a, shared), y = B::NextId(b, shared);
        unique &= seen.insert(x).second && seen.insert(y).second;
        nonzero &= x != 0 && y != 0;
    }
    Check(unique, "two threads' token ids never repeat");
    Check(nonzero, "token id 0 is never handed out");
    Check(shared.load() % B::kIdBlock == 0, "ids are taken from the shared counter in blocks of 64");
}

void TestWalk() {
    std::vector<u32> s;
    PutContext(s, 0x200, {0x11});
    PutBind(s, 0x0c, {0x22, 0x33});
    s.push_back(Type3(S::kOpContextControl, 2));
    s.push_back(0x80000000u);
    s.push_back(0);
    PutIndexBase(s, 0x00ab12345678ull);
    s.push_back(Type3(S::kOpNumInstances, 1));
    s.push_back(4);
    s.push_back(Type3(S::kOpIndexType, 1));
    s.push_back(1);
    s.push_back(Type3(S::kOpIndexBufferSize, 1));
    s.push_back(99);
    auto body = std::make_unique<B::Body>();
    Check(B::WalkBody(std::span<const u32>(s), *body) == B::Walked::Ok, "a body of register, bind and index packets walks");
    std::vector<std::pair<u32, u32>> got;
    for (u32 i = 0; i < body->count; ++i) got.push_back({body->writes[i].word, body->writes[i].value});
    const std::vector<std::pair<u32, u32>> want = {{S::kContext + 0x200, 0x11}, {S::kSh + 0x0c, 0x22}, {S::kSh + 0x0d, 0x33},
                                                   {B::kIndexBaseLow, 0x12345678}, {B::kIndexBaseHigh, 0xab},
                                                   {B::kNumInstances, 4}, {B::kIndexType, 1}, {B::kNumIndices, 99}};
    Check(got == want, "every word the body writes is found, at its register");
    std::vector<u32> stop = s;
    stop.push_back(Type3(0x46, 2));
    stop.push_back(0);
    stop.push_back(0);
    Check(B::WalkBody(std::span<const u32>(stop), *body) == B::Walked::Stop && body->stop_opcode == 0x46, "an event packet stops the walk");
    std::vector<u32> ragged = s;
    ragged.push_back(Type3(S::kOpSetContextReg, 4));
    ragged.push_back(0);
    Check(B::WalkBody(std::span<const u32>(ragged), *body) == B::Walked::Ragged, "a cut packet is ragged");
    std::vector<u32> nested = s;
    PutToken(nested, 5, 0);
    Check(B::WalkBody(std::span<const u32>(nested), *body) == B::Walked::NestedToken, "a token inside a body is refused");
    std::vector<u32> big;
    big.push_back(Type3(S::kOpSetContextReg, B::kMaxWrites + 2));
    big.push_back(0);
    big.resize(big.size() + B::kMaxWrites + 1, 0);
    Check(B::WalkBody(std::span<const u32>(big), *body) == B::Walked::Overflow, "a body past the write list overflows");
}

B::Judgement JudgeOne(std::initializer_list<B::Write> writes, std::initializer_list<W::Value> values, bool bindings) {
    static auto cover = std::make_unique<S::Cover>();
    std::vector<W::Value> v(values);
    cover->Build(std::span<const W::Value>(v));
    auto body = std::make_unique<B::Body>();
    for (const B::Write& w : writes) B::Add(*body, w.word, w.value);
    return B::JudgeBody(*body, *cover, bindings);
}

void TestJudge() {
    const u32 depth = S::kContext + 0x200, blend = S::kContext + 0x1e0, kept = S::kContext + 0x202, ps_user = S::kSh + 0x00c;
    const u32 indx_offset = S::kContext + 0x102;
    const B::Judgement same = JudgeOne({{depth, 0x77}}, {{W::DbDepthControl, depth, 0x77, ~0u}}, true);
    Check(same.covered && !same.differs && same.words[0] == 1, "a word the record sets whole to the same value is covered");
    const B::Judgement differ = JudgeOne({{depth, 0x78}}, {{W::DbDepthControl, depth, 0x77, ~0u}}, true);
    Check(differ.differs && !differ.covered && differ.first.word == depth && differ.first.record == 0x77 && differ.first.body == 0x78,
          "a word the record sets whole to another value differs");
    const B::Judgement part = JudgeOne({{blend, 0x5}}, {{W::CbBlendControl, blend, 0x5, 0xffff}}, true);
    Check(!part.covered && part.words[2] == 1, "a word the record sets only in part is not covered");
    const B::Judgement user = JudgeOne({{ps_user, 1}}, {}, true);
    Check(user.covered && user.words[3] == 1, "user data is covered when the bindings come from the record");
    const B::Judgement lost = JudgeOne({{ps_user, 1}}, {}, false);
    Check(!lost.covered, "user data is not covered without the record's bindings");
    const B::Judgement carried = JudgeOne({{indx_offset, 3}}, {}, true);
    Check(carried.covered && carried.words[4] == 1, "a word the record NOP carries is covered");
    const B::Judgement keep = JudgeOne({{kept, 0xcc}}, {}, true);
    Check(!keep.covered && keep.first_uncovered == kept, "a kept word the body writes is not covered");
    const B::Judgement other = JudgeOne({{S::kContext + 0x2fa, 1}}, {}, true);
    Check(!other.covered, "a context word outside the record is not covered");
}

void TestOrder() {
    B::Order o;
    Check(B::OnToken(o, {1, 0x10}) == B::Paired::None, "a first token pairs with nothing");
    Check(B::OnRecord(o, true, 0x10) == B::Paired::Matched, "a token meets its own record");
    Check(B::OnRecord(o, true, 0x11) == B::Paired::Untokened, "a record without a token is untokened");
    B::OnToken(o, {2, 0x12});
    Check(B::OnRecord(o, true, 0x13) == B::Paired::Mismatched, "a token meeting another draw's record mismatches");
    B::OnToken(o, {3, 0x14});
    Check(B::OnRecord(o, false, 0) == B::Paired::Mismatched, "a token meeting an unstamped record mismatches");
    B::OnToken(o, {4, 0});
    Check(B::OnRecord(o, true, 0x99) == B::Paired::Refused, "a refused token (key 0) is not checked");
    B::OnToken(o, {5, 0x15});
    Check(B::OnToken(o, {6, 0x16}) == B::Paired::Orphan, "a keyed token followed by a token is an orphan");
    B::OnToken(o, {7, 0});
    Check(B::OnToken(o, {8, 0x17}) == B::Paired::None, "a refused token followed by a token is no orphan");
    Check(B::OnEnd(o) == B::Paired::Orphan, "a keyed token left at the submission end is an orphan");
    Check(B::OnEnd(o) == B::Paired::None && !o.pending, "the submission end clears the pending token");
    Check(B::OnRecord(o, true, 0x17) == B::Paired::Untokened, "after the end a record has no token");
}

void TestCountsAndLine() {
    B::Counts c;
    c.draws = 10;
    c.tokens = 9;
    c.refused[0] = 7;
    c.refused[static_cast<u32>(B::Refusal::NoRoom)] = 1;
    c.covered = 6;
    c.uncovered = 1;
    c.differ_draws = 1;
    c.words[0] = 40;
    c.matched = 6;
    c.mismatched = 0;
    c.orphan = 1;
    Check(B::Checked(c) == 13, "checked counts judged draws and paired records");
    Check(B::Differ(c) == 2, "differ counts value differences, mismatches and orphans");
    char line[1536];
    B::FormatLine(line, sizeof line, B::Mode::Shadow, c, 10.0);
    const std::string s(line);
    Check(s.find("GX body shadow (LANTERN_GX_BODY=2, 10 s): 10 draws, 9 tokens written; judged 7: covered 6") == 0, "the line opens with the draws");
    Check(s.find("refused: no room for a token 1") != std::string::npos, "the line lists refusals by reason");
    Check(s.find("stage A: tokens 0, matched 6, mismatched 0, orphan 1") != std::string::npos, "the line lists stage A's pairing");
    Check(B::ModeOf(0) == B::Mode::Off && B::ModeOf(1) == B::Mode::Body && B::ModeOf(2) == B::Mode::Shadow, "the switch's three values");
}

void TestRecordFor() {
    using M = B::Method;
    const B::Args draw{30, 7, 0, 0, 0};
    const N::DrawRecord d = B::RecordFor(M::Draw, draw);
    Check(d.kind == N::DrawAuto && d.index_count == 30 && d.base_vertex == 7 && d.instances == 1 && d.index_offset == 0,
          "a draw takes its start as the index offset, one instance");
    const N::DrawRecord i = B::RecordFor(M::Indexed, {36, 12, 900, 0, 0});
    Check(i.kind == N::DrawIndexOffset && i.index_count == 36 && i.index_offset == 12 && i.base_vertex == 900 && i.instances == 1,
          "an indexed draw takes its start index and base vertex");
    const N::DrawRecord n = B::RecordFor(M::Instanced, {6, 40, 3, 0, 0});
    Check(n.kind == N::DrawAuto && n.instances == 40 && n.base_vertex == 3, "an instanced draw takes its instances, then its start");
    const N::DrawRecord x = B::RecordFor(M::IndexedInstanced, {24, 5, 8, 100, 1});
    Check(x.kind == N::DrawIndexOffset && x.instances == 5 && x.index_offset == 8 && x.base_vertex == 100,
          "an indexed instanced draw takes instances, start index and base vertex");
    Check(x.predicate == 1 && d.predicate == 0, "the command buffer's predicate bit is kept");
    Check(d.flags == (N::CarriesBaseVertex | N::CarriesInstances), "the record carries base vertex and instances");
}

B::EntryFacts Good() {
    B::EntryFacts f;
    f.on = f.whole_feed = f.records_used = f.captured = f.bindings_covered = f.vertex_shader = f.plain_stages = true;
    f.count = 3;
    return f;
}

void TestGate() {
    Check(B::GateOf(Good()) == B::Gate::Take, "a plain covered draw passes the gate");
    B::EntryFacts f = Good();
    f.on = false;
    Check(B::GateOf(f) == B::Gate::NotOn, "off stays off");
    f = Good(); f.whole_feed = false;
    Check(B::GateOf(f) == B::Gate::WholeNotFeed, "GX whole must be at =1");
    f = Good(); f.records_used = false;
    Check(B::GateOf(f) == B::Gate::RecordsNotUsed, "records must be used");
    f = Good(); f.taken_off = true;
    Check(B::GateOf(f) == B::Gate::TakenOff, "a taken-off GX whole keeps the flushes");
    f = Good(); f.trace = true;
    Check(B::GateOf(f) == B::Gate::Trace, "trace keeps the flushes");
    f = Good(); f.captured = false;
    Check(B::GateOf(f) == B::Gate::NotCaptured, "an uncaptured draw keeps the flushes");
    f = Good(); f.bindings_covered = false;
    Check(B::GateOf(f) == B::Gate::BindingsLost, "lost bindings keep the flushes");
    f = Good(); f.vertex_shader = false;
    Check(B::GateOf(f) == B::Gate::NoVertexShader, "no vertex shader keeps the flushes");
    f = Good(); f.plain_stages = false;
    Check(B::GateOf(f) == B::Gate::OtherStages, "hull, domain or geometry stages keep the flushes");
    f = Good(); f.count = 0;
    Check(B::GateOf(f) == B::Gate::ZeroCount, "no vertices keeps the flushes");
    f = Good(); f.indexed = true;
    Check(B::GateOf(f) == B::Gate::IndexUnknown, "an indexed draw without an index buffer keeps the flushes");
    f.index_known = true;
    Check(B::GateOf(f) == B::Gate::Take, "an indexed draw with its index buffer passes");
    f = Good(); f.clear_may_run = true;
    Check(B::GateOf(f) == B::Gate::ClearMayRun, "a deferred clear keeps the flushes");
    Check(B::PlainStages(0) && B::PlainStages(0x200) && !B::PlainStages(0x45) && !B::PlainStages(0xad), "plain vertex and pixel stages");
}

void TestClear() {
    Check(!B::Replaced(0, 5) && !B::Replaced(~0ull, 5) && !B::Replaced(5, 5) && B::Replaced(4, 5), "a replaced target is another real one");
    B::OutputView v;
    v.color_targets = 2;
    v.recorded_color = {0x100, 0x200};
    v.bound_color = {0x100, 0x300};
    v.color_flags = {0xff, 0};
    Check(!B::ClearMayRun(v), "a kept target with clear flags runs no clear");
    v.color_flags[1] = 0x80;
    Check(B::ClearMayRun(v), "a replaced target with a pending clear may run it");
    v.color_flags[1] = 0x10;
    Check(!B::ClearMayRun(v), "a replaced target with no clear flag runs none");
    v.recorded_depth = 0x400;
    v.bound_depth = 0x500;
    v.depth_flags = 0x8;
    Check(B::ClearMayRun(v), "a replaced depth target with a pending clear may run it");
    v.color_targets = 1;
    v.depth_flags = 0;
    v.color_flags[1] = 0x80;
    Check(!B::ClearMayRun(v), "targets past the count are not read");
}

enum class FakeAction { Register, Take, TakeAndCompare, Compare };

void TestStageB() {
    Check(B::StageBAction(FakeAction::TakeAndCompare, true, false) == FakeAction::Take, "a skipped body's draw is never compared with registers");
    Check(B::StageBAction(FakeAction::Register, true, false) == FakeAction::Take, "a skipped body's draw takes the record even after a take-off");
    Check(B::StageBAction(FakeAction::TakeAndCompare, false, false) == FakeAction::TakeAndCompare, "other draws keep their sampled compare");
    Check(B::StageBAction(FakeAction::Register, true, true) == FakeAction::Register, "with GX whole off nothing changes");
    B::BodyCounts c;
    c.entries = 5;
    c.gates[0] = 3;
    c.gates[static_cast<u32>(B::Gate::ClearMayRun)] = 2;
    char line[512];
    B::FormatBodyLine(line, sizeof line, B::Mode::Body, c, 10.0);
    Check(std::string(line) == "GX body gate (LANTERN_GX_BODY=1, 10 s): 5 draws, flushes skipped 3; ran their flushes: a deferred clear may run 2",
          "the gate line");
}

void TestSkippedTokens() {
    const auto plain = B::Token(3, 0x20), skipped = B::Token(4, 0x21, true);
    Check(B::IsToken(std::span<const u32>(skipped.data(), skipped.size())), "a skipped-body token is a token");
    N::DrawRecord r;
    Check(!N::DecodeRecordNop(skipped.data(), r), "a skipped-body token is not a record NOP");
    Check(B::Decode(std::span<const u32>(skipped.data(), skipped.size())).skipped, "a skipped-body token says so");
    Check(!B::Decode(std::span<const u32>(plain.data(), plain.size())).skipped, "a shadow token is not a skipped-body token");
    B::Order o;
    B::OnToken(o, B::Decode(std::span<const u32>(skipped.data(), skipped.size())));
    Check(B::RecordAfterSkipped(o), "the record after a skipped-body token belongs to a skipped draw");
    Check(B::DropDraw(B::RecordAfterSkipped(o), false, true), "a skipped draw whose take missed is dropped, never drawn from registers");
    Check(!B::DropDraw(B::RecordAfterSkipped(o), true, true), "a skipped draw whose take held and whose state is carried is drawn");
    Check(B::DropDraw(B::RecordAfterSkipped(o), true, false), "a skipped draw whose state stage B cannot carry is dropped");
    Check(B::TakesRecord(true, B::RecordAfterSkipped(o)), "a skipped draw takes its record whatever primitive type the stale registers hold");
    Check(!B::TakesRecord(true, false) && B::TakesRecord(false, false), "other rect lists keep the register path");
    B::OnRecord(o, true, 0x21);
    B::OnToken(o, B::Decode(std::span<const u32>(plain.data(), plain.size())));
    Check(!B::RecordAfterSkipped(o), "the record after a shadow token is not a skipped draw");
    Check(!B::DropDraw(false, false, false), "a draw that ran its flushes is never dropped");
    Check(B::WholeCheckOf(true, true) == B::WholeCheck::Skip, "a skipped draw's record is not compared with stale registers");
    Check(B::WholeCheckOf(true, false) == B::WholeCheck::Compare, "a captured draw that ran its flushes is compared");
    Check(B::WholeCheckOf(false, true) == B::WholeCheck::Kept && B::WholeCheckOf(false, false) == B::WholeCheck::Kept,
          "an uncaptured draw only checks the kept registers");
    Check(B::EntryTakenOff(false, true), "a stage B take-off stops the skipping");
    Check(B::EntryTakenOff(true, false), "a stage A disable stops the skipping");
    Check(!B::EntryTakenOff(false, false), "with nothing taken off the skipping goes on");
    B::EntryFacts f = Good();
    f.taken_off = B::EntryTakenOff(false, true);
    Check(B::GateOf(f) == B::Gate::TakenOff, "the next draw after a take-off runs its flushes");
    B::Counts c;
    c.take_misses = 1;
    Check(B::Differ(c) == 1, "a take that would miss counts as a difference");
    c.take_misses = 0;
    c.dropped = 2;
    Check(B::Differ(c) == 2, "a dropped draw counts as a difference");
    char line[1536];
    B::FormatLine(line, sizeof line, B::Mode::Shadow, c, 1.0);
    Check(std::string(line).find("record takes that would miss 0, skipped draws dropped for a missed take 2") != std::string::npos, "the line reports misses and drops");
}

int RunSuite() {
    g_failed = 0;
    TestToken();
    TestStreamUnchanged();
    TestRoom();
    TestIds();
    TestWalk();
    TestJudge();
    TestOrder();
    TestCountsAndLine();
    TestRecordFor();
    TestGate();
    TestClear();
    TestStageB();
    TestSkippedTokens();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_GX_BODY_MUTANTS
    using B::Mutant;
    int survivors = 0;
    for (int m = 0; m < static_cast<int>(Mutant::kCount); ++m) {
        B::selected_mutant = static_cast<Mutant>(m);
        const int found = RunSuite();
        if (m == static_cast<int>(Mutant::None)) {
            if (found) {
                std::printf("gx body mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("gx body mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("gx body mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("gx body mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("gx body: %d failures\n", g_failed);
        return 1;
    }
    std::printf("gx body: all tests passed\n");
    return 0;
#endif
}
