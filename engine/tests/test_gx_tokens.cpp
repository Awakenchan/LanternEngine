// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/gx_tokens.h"
#include "gpu/shim/engine/gx_body.h"
#include "gpu/shim/engine/gx_decode_skip.h"

#include <cstdio>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {
namespace T = BbEngine::GxTokens;
namespace S = BbEngine::GxDecodeSkip;
namespace N = BbNativeCalls;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

int g_failed = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAILED: %s\n", what);
        ++g_failed;
    }
}

static_assert(T::kBodyMagic == BbEngine::GxBody::kTokenMagic);
static_assert(T::kTokenHeader == BbEngine::GxBody::kTokenHeader && T::kTokenWords == BbEngine::GxBody::kTokenWords);
static_assert((T::kTokenMagic & N::TagMask) != N::TagMagic);

N::DrawRecord Draw(u32 kind, u32 count) {
    N::DrawRecord r;
    r.kind = kind;
    r.index_count = count;
    r.index_offset = kind == N::DrawIndexOffset ? 6 : 0;
    r.index_addr = kind == N::DrawIndex ? 0x10ab000000ull : 0;
    r.flags = N::CarriesInstances | N::CarriesBaseVertex;
    r.instances = 2;
    r.base_vertex = 9;
    return r;
}

T::Packed Packed(u64 record, u64 sequence, const N::DrawRecord& draw) {
    T::Packed p;
    p.record = record;
    p.sequence = sequence;
    p.draw = draw;
    return p;
}

void TestToken() {
    const u64 id = 0x1234'5678'9abc'def0ull;
    const auto token = T::Token(id);
    const std::span<const u32> words(token.data(), token.size());
    Check((token[0] >> 30) == 3 && S::Opcode(token[0]) == S::kOpNop, "a token is a type-3 NOP");
    Check(S::PayloadWords(token[0]) + 1 == T::kTokenWords, "a token's header spans exactly its 4 dwords");
    Check(T::IsToken(words), "a token is recognised");
    Check(T::IdOf(words) == id, "a token carries the whole 64-bit id");
    Check(!BbEngine::GxBody::IsToken(words), "a ring token is not a GX body token");
    const auto body = BbEngine::GxBody::Token(7, 9);
    Check(!T::IsToken(std::span<const u32>(body.data(), body.size())), "a GX body token is not a ring token");
    N::DrawRecord r;
    Check(!N::DecodeRecordNop(token.data(), r), "a token is not a record NOP, so stage A reads no draw from it");
    Check(S::KindOf(words, false) == S::Kind::Neutral, "the decode census sees a token as neutral");
}

void TestStreamUnchanged() {
    std::vector<u32> plain, tokened;
    for (u32 draw = 0; draw < 6; ++draw) {
        u32 out[16] = {};
        const u32 n = N::EncodeRecordNop(Draw(draw % 2 ? N::DrawIndex : N::DrawIndexOffset, 30 + draw), out);
        const auto token = T::Token(u64(draw) << 33 | (draw + 1));
        tokened.insert(tokened.end(), token.begin(), token.end());
        tokened.insert(tokened.end(), out, out + n);
        plain.insert(plain.end(), out, out + n);
    }
    const auto replay = [](const std::vector<u32>& s, u32& tokens) {
        std::vector<N::DrawRecord> draws;
        tokens = 0;
        for (std::size_t at = 0; at < s.size();) {
            const u32 payload = S::PayloadWords(s[at]);
            N::DrawRecord r;
            if (N::DecodeRecordNop(s.data() + at, r)) draws.push_back(r);
            if (T::IsToken(std::span<const u32>(s.data() + at, payload + 1))) ++tokens;
            at += payload + 1;
        }
        return draws;
    };
    u32 plain_tokens = 0, tokens = 0;
    const auto a = replay(plain, plain_tokens), b = replay(tokened, tokens);
    bool same = a.size() == b.size() && a.size() == 6;
    for (std::size_t i = 0; same && i < a.size(); ++i) same = T::SameDraw(a[i], b[i]);
    Check(same, "a stream with tokens decodes to the same draws as one without");
    Check(tokens == 6 && plain_tokens == 0, "every token in the stream is found, and none in a plain one");
}

void TestRoom() {
    Check(T::Room(0x1000, 0x1010), "16 bytes hold a token");
    Check(!T::Room(0x1000, 0x100c), "12 bytes do not hold a token");
    Check(!T::Room(0, 0x100), "no cursor, no token");
    Check(!T::Room(0x2000, 0x1000), "a cursor past the end holds no token");
}

void TestIds() {
    std::atomic<u64> shared{0};
    T::IdBlock a, b;
    std::set<u64> seen;
    bool unique = true, nonzero = true;
    for (int i = 0; i < 200; ++i) {
        const u64 x = T::NextId(a, shared), y = T::NextId(b, shared);
        unique &= seen.insert(x).second && seen.insert(y).second;
        nonzero &= x != 0 && y != 0;
    }
    Check(unique, "two threads' token ids never repeat");
    Check(nonzero, "token id 0 is never handed out");
    Check(shared.load() % T::kIdBlock == 0, "ids are taken from the shared counter in blocks of 64");
}

void TestRing() {
    auto ring = std::make_unique<T::Slot[]>(T::kRingSlots);
    const u64 id = 0x5'0000'0123ull;
    T::Slot& slot = ring[T::SlotIndex(id)];
    T::Packed out;
    Check(T::Take(slot, id, out) == T::Lookup::Missing, "a free slot gives no record");
    Check(T::Claim(slot), "a free slot is claimed");
    Check(T::Take(slot, id, out) == T::Lookup::Writing, "a slot being written is not taken");
    T::Publish(slot, id, Packed(0xaa, 41, Draw(N::DrawIndex, 12)));
    Check(!T::Claim(slot), "a ready slot is not claimed again");
    Check(slot.state.load() == T::kReady && slot.id == id, "a refused claim leaves the ready slot as it was");
    Check(T::SlotIndex(id + T::kRingSlots) == T::SlotIndex(id), "ids a ring apart share a slot");
    Check(T::Take(slot, id + T::kRingSlots, out) == T::Lookup::Held, "a token a ring later meets the older draw's record as held");
    Check(T::Take(slot, id ^ (u64(1) << 40), out) == T::Lookup::Held, "the take compares all 64 bits of the id");
    Check(slot.state.load() == T::kReady, "a held slot stays ready for its own token");
    Check(T::Take(slot, id, out) == T::Lookup::Taken && out.record == 0xaa && out.sequence == 41 && out.draw.index_count == 12,
          "its own token takes the packed record");
    Check(slot.state.load() == T::kFree, "a taken slot is free again");
    Check(T::Take(slot, id, out) == T::Lookup::Missing, "a record is taken once");
    Check(T::Claim(slot), "a freed slot is claimed by the next draw");
}

void TestRingThreads() {
    auto ring = std::make_unique<T::Slot[]>(T::kRingSlots);
    std::atomic<u64> shared{1};
    constexpr int kWriters = 4, kPerWriter = 3000;
    std::vector<std::vector<u64>> ids(kWriters);
    std::vector<std::thread> writers;
    for (int w = 0; w < kWriters; ++w) {
        writers.emplace_back([&, w] {
            T::IdBlock block;
            for (int i = 0; i < kPerWriter; ++i) {
                const u64 id = T::NextId(block, shared);
                T::Slot& slot = ring[T::SlotIndex(id)];
                if (!T::Claim(slot)) continue;
                T::Publish(slot, id, Packed(id * 3, id, Draw(N::DrawAuto, u32(id))));
                ids[w].push_back(id);
            }
        });
    }
    for (auto& t : writers) t.join();
    u64 taken = 0, wanted = 0;
    bool intact = true;
    for (const auto& list : ids) {
        for (const u64 id : list) {
            ++wanted;
            T::Packed out;
            if (T::Take(ring[T::SlotIndex(id)], id, out) != T::Lookup::Taken) continue;
            ++taken;
            intact &= out.record == id * 3 && out.sequence == id && out.draw.index_count == u32(id);
        }
    }
    Check(wanted == u64(kWriters) * kPerWriter, "four writers under one ring's size publish every record");
    Check(taken == wanted, "every published record is taken by its own id");
    Check(intact, "each taken record is the one its writer published");
}

void TestJudge() {
    const N::DrawRecord drawn = Draw(N::DrawIndexOffset, 30);
    T::Pending p;
    p.open = true;
    p.lookup = T::Lookup::Taken;
    p.packed = Packed(0x77, 5, drawn);
    Check(T::Judge(p, {true, 0x77, 5}, drawn) == T::Verdict::Same, "the same record and sequence are the same");
    Check(T::Judge(p, {true, 0x78, 5}, drawn) == T::Verdict::Differs, "another record differs");
    Check(T::Judge(p, {true, 0x77, 6}, drawn) == T::Verdict::Differs, "another sequence differs");
    Check(T::Judge(p, {true, 0x77, 5}, Draw(N::DrawIndexOffset, 31)) == T::Verdict::Differs, "another draw's geometry differs");
    Check(T::Judge(p, {true, 0, 0}, drawn) == T::Verdict::TokenOnly, "a record the address lookup lost is the token's alone");
    Check(T::Judge(p, {true, 0, 0}, Draw(N::DrawIndexOffset, 31)) == T::Verdict::Differs, "a token-only record must still match its draw");
    Check(T::Judge(p, {false, 0x77, 5}, drawn) == T::Verdict::NotAsked, "a record not asked for is not judged");
    T::Pending none;
    Check(T::Judge(none, {true, 0x77, 5}, drawn) == T::Verdict::Untokened, "a record without a token is counted");
    T::Pending held = p;
    held.lookup = T::Lookup::Held;
    Check(T::Judge(held, {true, 0x77, 5}, drawn) == T::Verdict::Fallback, "a held slot is a fallback draw");
    T::Pending missing = p;
    missing.lookup = T::Lookup::Missing;
    Check(T::Judge(missing, {true, 0x77, 5}, drawn) == T::Verdict::Missed, "a token without a record where the lookup took one is a miss");
    Check(T::Judge(missing, {true, 0, 0}, drawn) == T::Verdict::Neither, "neither having a record is not a miss");
    Check(T::ProofOf(T::Verdict::Same) == T::Proof::Same, "same counts as checked and same");
    Check(T::ProofOf(T::Verdict::Differs) == T::Proof::Differs, "a difference counts as one");
    Check(T::ProofOf(T::Verdict::Missed) == T::Proof::Differs, "a miss counts as a difference");
    Check(T::ProofOf(T::Verdict::Fallback) == T::Proof::Unjudged, "a held slot's fallback is not a difference");
    Check(T::ProofOf(T::Verdict::TokenOnly) == T::Proof::Unjudged && T::ProofOf(T::Verdict::NotAsked) == T::Proof::Unjudged,
          "token-only and unasked records are counted apart");
}

void TestOrder() {
    T::Pending p;
    T::Counts c;
    const N::DrawRecord drawn = Draw(N::DrawAuto, 3);
    T::OnToken(p, c, T::Lookup::Taken, Packed(1, 1, drawn));
    T::OnToken(p, c, T::Lookup::Taken, Packed(2, 2, drawn));
    Check(c.orphan == 1 && c.seen == 2, "a token followed by another token is an orphan");
    Check(T::OnRecord(p, c, {true, 2, 2}, drawn) == T::Proof::Same, "the record meets the token just before it");
    Check(!p.open, "a judged record closes its token");
    T::OnToken(p, c, T::Lookup::Missing, {});
    T::OnRecord(p, c, {false, 0, 0}, drawn);
    Check(p.open, "a record not asked for leaves its token for the next record");
    T::OnEnd(p, c);
    Check(!p.open && c.abandoned == 1, "a submission's end drops a token left open");
    Check(c.lookups[std::size_t(T::Lookup::Taken)] == 2 && c.lookups[std::size_t(T::Lookup::Missing)] == 1, "lookups are counted by result");
    Check(T::HardErrors(c) == 1, "a token without a record is a hard error");
    Check(c.verdicts[std::size_t(T::Verdict::Same)] == 1 && c.verdicts[std::size_t(T::Verdict::NotAsked)] == 1, "verdicts are counted");
}

void TestLine() {
    T::Counts c;
    c.draws = 10;
    c.tokens = 9;
    c.published = 8;
    c.held = 1;
    c.seen = 9;
    c.lookups[std::size_t(T::Lookup::Taken)] = 8;
    c.verdicts[std::size_t(T::Verdict::Same)] = 8;
    char line[1536];
    T::FormatLine(line, sizeof line, T::Mode::Compare, c, 10.0);
    const std::string s(line);
    Check(s.find("GX tokens (LANTERN_GX_TOKENS=2, 10 s): 10 draws, 9 tokens written, 8 records put in the ring, 1 held slots") == 0,
          "the line starts with the writer's counts");
    Check(s.find("taken 8") != std::string::npos && s.find("hard errors 0") != std::string::npos, "the line gives takes and hard errors");
    Check(s.find("same record 8") != std::string::npos, "the line gives the comparison");
    Check(T::ModeOf(0) == T::Mode::Off && T::ModeOf(1) == T::Mode::On && T::ModeOf(2) == T::Mode::Compare, "the switch's three values");
}

int RunSuite() {
    g_failed = 0;
    TestToken();
    TestStreamUnchanged();
    TestRoom();
    TestIds();
    TestRing();
    TestRingThreads();
    TestJudge();
    TestOrder();
    TestLine();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_GX_TOKENS_MUTANTS
    using T::Mutant;
    int survivors = 0;
    for (int m = 0; m < static_cast<int>(Mutant::kCount); ++m) {
        T::selected_mutant = static_cast<Mutant>(m);
        const int found = RunSuite();
        if (m == static_cast<int>(Mutant::None)) {
            if (found) {
                std::printf("gx tokens mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("gx tokens mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("gx tokens mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("gx tokens mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("gx tokens: %d failures\n", g_failed);
        return 1;
    }
    std::printf("gx tokens: all tests passed\n");
    return 0;
#endif
}
