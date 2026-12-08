// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/gx_skip.h"
#include "gpu/shim/engine/gx_body.h"

#include <cstdio>
#include <initializer_list>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {
namespace K = BbEngine::GxSkip;
namespace T = BbEngine::GxTokens;
namespace W = BbEngine::GxWhole;
namespace S = BbEngine::GxDecodeSkip;
namespace N = BbNativeCalls;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using Values = std::array<W::Value, W::kMaxValues>;

int g_failed = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAILED: %s\n", what);
        ++g_failed;
    }
}

static_assert(K::kTokenMagic != T::kTokenMagic && K::kTokenMagic != BbEngine::GxBody::kTokenMagic);
static_assert((K::kTokenMagic & N::TagMask) != N::TagMagic && K::kTokenMagic != S::kBindTag);

constexpr u32 kTargetMask = W::kContext + 0x08e, kStencilControl = W::kContext + 0x10b, kPrimitive = W::kUconfig + 0x242;
constexpr u32 kRenderControl = W::kContext + 0x000, kIndexOffset = W::kContext + 0x102, kVsUser = W::kSh + 0x04c;
constexpr u32 kScissor0 = W::kContext + 0x094, kLooseContext = W::kContext + 0x2fa, kVsProgram = W::kSh + 0x048;

std::vector<u32> Packet(u32 opcode, std::initializer_list<u32> payload) {
    std::vector<u32> p;
    p.push_back((3u << 30) | ((u32(payload.size()) - 1) << 16) | (opcode << 8));
    p.insert(p.end(), payload);
    return p;
}

N::DrawRecord Draw(u32 count) {
    BbEngine::GxBody::Args args;
    args.count = count;
    args.a = 7;
    return BbEngine::GxBody::RecordFor(BbEngine::GxBody::Method::Draw, args);
}

K::Call MakeCall() {
    K::Call call{};
    call.draw = Draw(36);
    call.render.blend[0] = 0xf;
    call.render.raster[0] = 0x10000;
    call.render.raster[1] = 0x4;
    call.render.depth_stencil[0] = 0x2;
    call.render.depth_stencil[1] = 0x55;
    call.render.viewports = 1;
    call.render.viewport[2] = 1920.0f;
    call.render.viewport[3] = 1080.0f;
    call.render.viewport[5] = 1.0f;
    call.render.color_valid = 1;
    for (u32 w = 0; w < 11; ++w) call.render.targets[0][w] = 0x100 + w;
    call.whole.captured = 1;
    call.whole.topology = 4;
    call.whole.vs_bound = 1;
    for (u32 i = 0; i < 7; ++i) call.whole.vs_registers[i] = 0x2000 + i;
    call.whole.depth_clear = 1.0f;
    Values scratch{};
    K::Seal(call, std::span<W::Value, W::kMaxValues>(scratch));
    return call;
}

std::vector<u32> FileFor(const K::Call& call) {
    std::vector<u32> file(W::kRegisterWords, 0);
    Values values{};
    const u32 n = K::Produce(call, std::span<W::Value, W::kMaxValues>(values));
    for (u32 i = 0; i < n; ++i) {
        const W::Value& v = values[i];
        file[v.reg] = (file[v.reg] & ~v.mask) | (v.value & v.mask);
    }
    file[K::kIndexOffsetWord] = call.draw.base_vertex;
    file[K::kNumInstancesWord] = call.draw.instances;
    return file;
}

void TestToken() {
    const u64 id = 0xfedc'ba98'7654'3210ull;
    const auto token = K::Token(id);
    const std::span<const u32> words(token.data(), token.size());
    Check(K::IsToken(words), "a skip token is recognised");
    Check(!T::IsToken(words), "a skip token is not a T2 token");
    Check(K::IdOf(words) == id, "a skip token carries the whole 64-bit id");
    Check(S::Opcode(token[0]) == S::kOpNop && S::PayloadWords(token[0]) + 1 == K::kTokenWords, "a skip token is one 4-dword NOP");
    const auto t2 = T::Token(id);
    Check(!K::IsToken(std::span<const u32>(t2.data(), t2.size())), "a T2 token is not a skip token");
    Check(K::ModeOf(0) == K::Mode::Off && K::ModeOf(1) == K::Mode::On && K::ModeOf(2) == K::Mode::Shadow, "the switch's three values");
}

K::EntryFacts Takeable() {
    K::EntryFacts f;
    f.captured = true;
    f.vertex_shader = true;
    f.plain_stages = true;
    f.count = 3;
    f.topology = 4;
    return f;
}

void TestGate() {
    Check(K::GateOf(Takeable()) == K::Gate::Take, "a plain draw is taken");
    K::EntryFacts f = Takeable();
    f.trace = true;
    Check(K::GateOf(f) == K::Gate::Trace, "trace on refuses");
    f = Takeable();
    f.captured = false;
    Check(K::GateOf(f) == K::Gate::NotCaptured, "no capture refuses");
    f = Takeable();
    f.vertex_shader = false;
    Check(K::GateOf(f) == K::Gate::NoVertexShader, "no vertex shader refuses");
    f = Takeable();
    f.plain_stages = false;
    Check(K::GateOf(f) == K::Gate::OtherStages, "hull or geometry refuses");
    f = Takeable();
    f.count = 0;
    Check(K::GateOf(f) == K::Gate::ZeroCount, "no vertices refuses");
    f = Takeable();
    f.topology = 0x2a;
    Check(K::GateOf(f) == K::Gate::Topology, "a topology above 0x29 refuses");
    f.topology = 0x29;
    Check(K::GateOf(f) == K::Gate::Take, "topology 0x29 is taken");
    f = Takeable();
    f.indexed = true;
    Check(K::GateOf(f) == K::Gate::IndexUnknown, "an indexed draw without a known index buffer refuses");
    f.index_known = true;
    Check(K::GateOf(f) == K::Gate::Take, "an indexed draw with a known index buffer is taken");
}

void TestHash() {
    const K::Call call = MakeCall();
    Values values{};
    const u32 n = K::Produce(call, std::span<W::Value, W::kMaxValues>(values));
    const std::span<const W::Value> list(values.data(), n);
    Check(n == call.values && n > 40, "the call produces its values");
    Check(K::HashValues(list) == call.hash, "the seal hashes the produced values");
    std::vector<u32> file = FileFor(call);
    Check(K::HashFile(file, list) == call.hash, "a register file holding the values hashes the same");
    Values changed = values;
    changed[n - 1].value ^= (changed[n - 1].mask & 1) ? 1u : changed[n - 1].mask;
    Check(K::HashValues(std::span<const W::Value>(changed.data(), n)) != call.hash, "the last value is hashed");
    W::Value outside[1] = {{W::VgtPrimitiveType, kPrimitive, 0x4, 0x3f}};
    std::vector<u32> loose(W::kRegisterWords, 0);
    loose[kPrimitive] = 0x44;
    Check(K::HashFile(loose, outside) == K::HashValues(outside), "bits outside a value's mask are not hashed from the file");
    W::Value garbage[1] = {{W::VgtPrimitiveType, kPrimitive, 0x84, 0x3f}};
    Check(K::HashValues(garbage) == K::HashValues(outside), "bits outside a value's mask are not hashed from the values");
    W::Value moved[1] = {{W::VgtPrimitiveType, kPrimitive + 1, 0x4, 0x3f}};
    Check(K::HashValues(moved) != K::HashValues(outside), "the register index is hashed");
    BbEngine::GxBindings::State state{};
    state.render = call.render;
    state.whole = call.whole;
    Values record{};
    const u32 m = W::RegistersFromRecord(state, false, std::span<W::Value, W::kMaxValues>(record));
    Check(m == n && K::HashValues(std::span<const W::Value>(record.data(), m)) == call.hash, "parts and record produce the same values");
}

void TestRing() {
    auto ring = std::make_unique<K::Slot[]>(K::kRingSlots);
    const K::Call call = MakeCall();
    const u64 id = (u64(5) << 32) | 77;
    K::Slot& slot = ring[K::SlotIndex(id)];
    K::Call out{};
    Check(K::Take(slot, id, out) == K::Lookup::Missing, "a free slot is missing");
    Check(K::Claim(slot), "a free slot is claimed");
    Check(!K::Claim(slot), "a claimed slot is not claimed twice");
    Check(K::Take(slot, id, out) == K::Lookup::Writing, "a slot being written is not taken");
    K::Publish(slot, id, call);
    Check(K::Take(slot, (u64(6) << 32) | 77, out) == K::Lookup::Held, "an id differing in its high word does not take the slot");
    Check(K::Take(slot, id, out) == K::Lookup::Taken && out.hash == call.hash && out.draw.index_count == 36, "the whole id takes the call");
    Check(slot.state.load() == K::kFree, "a take frees the slot");
    Check(K::Take(slot, id, out) == K::Lookup::Missing, "a slot is taken once");
}

void TestRingThreads() {
    auto ring = std::make_unique<K::Slot[]>(K::kRingSlots);
    std::atomic<u64> shared{1};
    constexpr int kThreads = 4, kEach = 2000;
    std::vector<std::vector<u64>> ids(kThreads);
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            T::IdBlock block;
            K::Call call{};
            for (int i = 0; i < kEach; ++i) {
                const u64 id = T::NextId(block, shared);
                call.hash = id * 3;
                K::Slot& slot = ring[K::SlotIndex(id)];
                if (K::Claim(slot)) {
                    K::Publish(slot, id, call);
                    ids[t].push_back(id);
                }
            }
        });
    }
    for (auto& t : threads) t.join();
    u64 taken = 0, wrong = 0;
    for (const auto& list : ids) {
        for (u64 id : list) {
            K::Call out{};
            if (K::Take(ring[K::SlotIndex(id)], id, out) == K::Lookup::Taken) {
                ++taken;
                wrong += out.hash != id * 3;
            }
        }
    }
    Check(taken == u64(kThreads) * kEach && wrong == 0, "every published call is taken once by its own id");
}

void TestWrites() {
    std::vector<std::pair<u32, u32>> got;
    const auto collect = [&](u32 reg, u32 value) { got.emplace_back(reg, value); };
    K::ForEachWrite(Packet(S::kOpSetContextReg, {0x08e, 0xf, 0x10}), 16, collect);
    Check(got.size() == 2 && got[0] == std::pair<u32, u32>(kTargetMask, 0xf) && got[1].first == kTargetMask + 1, "context writes");
    got.clear();
    K::ForEachWrite(Packet(S::kOpSetShReg, {0x04c, 1, 2}), 16, collect);
    Check(got.size() == 2 && got[0].first == kVsUser, "SH writes");
    got.clear();
    K::ForEachWrite(Packet(S::kOpSetShReg, {0x200, 1}), 16, collect);
    Check(got.empty(), "the compute program range is not written to the graphics file");
    K::ForEachWrite(Packet(S::kOpSetUconfigReg, {0x242, 4}), 16, collect);
    Check(got.size() == 1 && got[0].first == kPrimitive, "uconfig writes");
    got.clear();
    K::ForEachWrite(Packet(S::kOpNop, {S::kBindTag, (0x04cu << 16) | 2, 5, 6, (0x00cu << 16) | 1, 9}), 16, collect);
    Check(got.size() == 3 && got[2] == std::pair<u32, u32>(W::kSh + 0x00c, 9), "a bind NOP writes every range");
    got.clear();
    K::ForEachWrite(Packet(S::kOpIndexBase, {0x1000, 0x2}), 16, collect);
    Check(got.size() == 2 && got[0] == std::pair<u32, u32>(K::kIndexBaseWord, 0x1000) && got[1] == std::pair<u32, u32>(K::kIndexBaseWord + 1, 2),
          "an index base packet writes both words");
    got.clear();
    K::ForEachWrite(Packet(S::kOpIndexType, {1}), 16, collect);
    K::ForEachWrite(Packet(S::kOpNumInstances, {3}), 16, collect);
    K::ForEachWrite(Packet(S::kOpIndexBufferSize, {12}), 16, collect);
    Check(got.size() == 3 && got[0].first == K::kIndexTypeWord && got[1].first == K::kNumInstancesWord && got[2].first == K::kNumIndicesWord,
          "index type, instances and buffer size packets");
    Check(K::ForEachWrite(Packet(K::kOpClearState, {0}), 16, collect) == K::Packet::ClearState, "clear state");
    Check(K::ForEachWrite(Packet(0x2d, {3, 2}), 16, collect) == K::Packet::Draw, "a draw packet");
    Check(K::ForEachWrite(Packet(0x46, {0}), 16, collect) == K::Packet::Other, "other packets");
    Check(K::ForEachWrite(Packet(S::kOpNop, {0x1234}), 16, collect) == K::Packet::Other, "a plain NOP");
}

struct Fixture {
    K::Call call = MakeCall();
    std::vector<u32> file = FileFor(call);
    Values scratch{};
    std::unique_ptr<S::Cover> cover = std::make_unique<S::Cover>();
    K::Window w;
    K::Counts c;
    W::Counts compare;

    Fixture() {
        K::OnToken(w, c, K::Lookup::Taken, call, std::span<W::Value, W::kMaxValues>(scratch), *cover);
    }
    void Feed(const std::vector<u32>& packet) {
        K::NotePacket(w, *cover, packet, file, 16);
        K::ForEachWrite(packet, 16, [&](u32 reg, u32 value) { file[reg] = value; });
    }
    K::Judged Judge(const N::DrawRecord& drawn) {
        return K::Judge(w, file, std::span<const W::Value>(scratch.data(), w.values), drawn, compare);
    }
};

void TestClasses() {
    {
        Fixture f;
        Check(f.w.intact, "a call taken whole is intact");
        f.Feed(Packet(S::kOpSetContextReg, {0x08e, 0xf}));
        Check(f.w.produced_words == 0 && f.w.lost_words == 0, "a write of the value already held is not a change");
        f.file[kTargetMask] = 0;
        f.Feed(Packet(S::kOpSetContextReg, {0x08e, 0xf}));
        Check(f.w.produced_words == 1, "a change to a produced register is produced");
        f.file[kPrimitive] = 0;
        f.Feed(Packet(S::kOpSetUconfigReg, {0x242, 0x4}));
        Check(f.w.produced_words == 2, "a change inside a value's mask is produced");
        f.Feed(Packet(S::kOpSetUconfigReg, {0x242, 0x44}));
        Check(f.w.lost_words == 1 && f.w.first_loss.word == kPrimitive && f.w.first_loss.klass == S::Word::Masked,
              "a change outside a value's mask is lost");
    }
    {
        Fixture f;
        f.Feed(Packet(S::kOpSetContextReg, {0x102, 9}));
        f.Feed(Packet(S::kOpNumInstances, {2}));
        Check(f.w.token_words == 2 && f.w.lost_words == 0, "token fields are carried by the token");
        f.Feed(Packet(S::kOpNop, {S::kBindTag, (0x04cu << 16) | 2, 5, 6}));
        Check(f.w.user_words == 2 && f.w.lost_words == 0, "user data is counted apart");
        f.Feed(Packet(S::kOpSetContextReg, {0x000, 0x40}));
        Check(f.w.lost_words == 1 && f.w.first_loss.klass == S::Word::Kept && f.w.first_loss.word == kRenderControl,
              "a kept field written by the method is lost");
        f.Feed(Packet(S::kOpSetContextReg, {0x094, 0x80000000u}));
        Check(f.w.lost_words == 2 && f.w.changed[u32(S::Word::Unset)] == 1, "a record field the call left unset is lost");
        f.Feed(Packet(S::kOpSetContextReg, {0x2fa, 1}));
        Check(f.w.lost_words == 3 && f.w.changed[u32(S::Word::Context)] == 1, "another context register is lost");
        Check(f.file[kIndexOffset] == 9 && f.file[kVsUser] == 5 && f.file[kScissor0] == 0x80000000u && f.file[kLooseContext] == 1, "the fixture applies writes");
    }
}

void TestJudge() {
    {
        Fixture f;
        const K::Judged j = f.Judge(f.call.draw);
        Check(j.verdict == K::Verdict::Same && j.hash_same, "a method that produced the call's values is the same");
        Check(K::OnDraw(f.w, f.c, j) == K::Proof::Same && !f.w.open, "same is noted and closes the window");
    }
    {
        Fixture f;
        Check(f.Judge(Draw(35)).verdict == K::Verdict::DrawDiffers, "another draw differs");
        N::DrawRecord bare = f.call.draw;
        bare.flags = 0;
        bare.base_vertex = 0;
        bare.instances = 0;
        Check(f.Judge(bare).verdict == K::Verdict::Same, "base vertex and instances are read from the registers the draw left");
        f.file[K::kIndexOffsetWord] = 8;
        Check(f.Judge(f.call.draw).verdict == K::Verdict::DrawDiffers, "another base vertex differs");
        f.file[K::kIndexOffsetWord] = 7;
        f.file[K::kNumInstancesWord] = 2;
        Check(f.Judge(f.call.draw).verdict == K::Verdict::DrawDiffers, "another instance count differs");
    }
    {
        Fixture f;
        f.file[kVsProgram] ^= 1;
        const K::Judged j = f.Judge(f.call.draw);
        Check(j.verdict == K::Verdict::ValuesDiffer && j.read_differ == 1 && j.first.reg == kVsProgram, "a read value that differs");
    }
    {
        Fixture f;
        f.file[kStencilControl] ^= 1;
        const K::Judged j = f.Judge(f.call.draw);
        Check(!j.hash_same && j.read_differ == 0 && j.unused_differ == 1 && j.verdict == K::Verdict::Same,
              "a difference in a value the draw does not read is not a difference");
    }
    {
        Fixture f;
        f.Feed(Packet(S::kOpSetContextReg, {0x000, 0x40}));
        Check(f.Judge(f.call.draw).verdict == K::Verdict::Lost, "a loss is judged");
    }
    {
        Fixture f;
        f.Feed(Packet(0x2d, {3, 2}));
        Check(f.Judge(f.call.draw).verdict == K::Verdict::Lost, "a draw inside the method is a loss");
    }
    {
        K::Call call = MakeCall();
        call.clear_due = 1;
        Values scratch{};
        std::unique_ptr<S::Cover> cover = std::make_unique<S::Cover>();
        K::Window w;
        K::Counts c;
        W::Counts compare;
        std::vector<u32> file = FileFor(call);
        Values tmp{};
        K::Call sealed = call;
        K::Seal(sealed, std::span<W::Value, W::kMaxValues>(tmp));
        K::OnToken(w, c, K::Lookup::Taken, sealed, std::span<W::Value, W::kMaxValues>(scratch), *cover);
        K::NotePacket(w, *cover, Packet(S::kOpSetContextReg, {0x000, 0x40}), file, 16);
        const K::Judged j = K::Judge(w, file, std::span<const W::Value>(scratch.data(), w.values), call.draw, compare);
        Check(j.verdict == K::Verdict::ClearDue && K::ProofOf(j.verdict) == K::Proof::Same,
              "a draw with a deferred clear due judges its values, not its losses");
    }
    {
        K::Call call = MakeCall();
        call.hash ^= 1;
        Values scratch{};
        std::unique_ptr<S::Cover> cover = std::make_unique<S::Cover>();
        K::Window w;
        K::Counts c;
        W::Counts compare;
        K::OnToken(w, c, K::Lookup::Taken, call, std::span<W::Value, W::kMaxValues>(scratch), *cover);
        Check(!w.intact, "a call whose values do not hash to its seal is broken");
        std::vector<u32> file = FileFor(call);
        const K::Judged j = K::Judge(w, file, std::span<const W::Value>(scratch.data(), w.values), call.draw, compare);
        Check(j.verdict == K::Verdict::Broken && K::ProofOf(j.verdict) == K::Proof::Differs, "a broken call counts as a difference");
        K::OnDraw(w, c, j);
        Check(K::HardErrors(c) == 1, "a broken call is a hard error");
    }
    {
        Fixture f;
        f.w.lookup = K::Lookup::Held;
        const K::Judged j = f.Judge(f.call.draw);
        Check(j.verdict == K::Verdict::NotTaken && K::OnDraw(f.w, f.c, j) == K::Proof::Unjudged, "a held slot is not judged");
    }
}

void TestOrder() {
    Fixture f;
    const K::Call call = f.call;
    K::OnToken(f.w, f.c, K::Lookup::Taken, call, std::span<W::Value, W::kMaxValues>(f.scratch), *f.cover);
    Check(f.c.orphan == 1 && f.c.seen == 2, "a token followed by another token is an orphan");
    K::OnEnd(f.w, f.c);
    Check(!f.w.open && f.c.abandoned == 1, "a submission's end drops a window left open");
    K::OnToken(f.w, f.c, K::Lookup::Missing, call, std::span<W::Value, W::kMaxValues>(f.scratch), *f.cover);
    Check(K::HardErrors(f.c) == 1, "a token without a call is a hard error");
    f.Feed(Packet(S::kOpSetContextReg, {0x000, 0x40}));
    Check(f.w.lost_words == 0, "an untaken window classes nothing");
}

void TestLine() {
    K::Counts c;
    c.draws = 10;
    c.tokens = 9;
    c.published = 9;
    c.gates[u32(K::Gate::OtherStages)] = 1;
    c.seen = 9;
    c.lookups[std::size_t(K::Lookup::Taken)] = 9;
    c.verdicts[std::size_t(K::Verdict::Same)] = 8;
    c.verdicts[std::size_t(K::Verdict::Lost)] = 1;
    c.changed[u32(S::Word::Kept)] = 1;
    c.lost_draws_by[u32(S::Word::Kept)] = 1;
    char line[3072];
    const std::size_t used = K::FormatLine(line, sizeof line, K::Mode::Shadow, c, 10.0);
    const std::string s(line);
    Check(used < sizeof line - 1, "the line fits");
    Check(s.find("GX skip (LANTERN_GX_SKIP=2, 10 s): 10 draws, 9 tokens") == 0, "the line starts with the writer's counts");
    Check(s.find("hull, domain or geometry stage 1") != std::string::npos, "the line gives refusals");
    Check(s.find("same 8") != std::string::npos && s.find("the method wrote what the skip loses 1") != std::string::npos, "the line gives verdicts");
    Check(s.find("kept (outside the record) 1") != std::string::npos, "the line gives the classes of lost words");
}

int RunSuite() {
    g_failed = 0;
    TestToken();
    TestGate();
    TestHash();
    TestRing();
    TestRingThreads();
    TestWrites();
    TestClasses();
    TestJudge();
    TestOrder();
    TestLine();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_GX_SKIP_MUTANTS
    using K::Mutant;
    int survivors = 0;
    for (int m = 0; m < static_cast<int>(Mutant::kCount); ++m) {
        K::selected_mutant = static_cast<Mutant>(m);
        const int found = RunSuite();
        if (m == static_cast<int>(Mutant::None)) {
            if (found) {
                std::printf("gx skip mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("gx skip mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("gx skip mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("gx skip mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("gx skip: %d failures\n", g_failed);
        return 1;
    }
    std::printf("gx skip: all tests passed\n");
    return 0;
#endif
}
