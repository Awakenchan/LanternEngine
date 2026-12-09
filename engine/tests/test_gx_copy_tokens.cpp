// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/gx_copy_tokens.h"
#include "gpu/shim/engine/gx_dispatch_tokens.h"
#include "gpu/shim/engine/gx_tokens.h"
#include "gpu/shim/bbport_native_calls.h"

#include <array>
#include <cstdio>
#include <memory>
#include <string>
#include <chrono>
#include <thread>
#include <vector>

namespace {
namespace C = BbEngine::GxCopyTokens;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

int g_failed = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAILED: %s\n", what);
        ++g_failed;
    }
}

static_assert(C::kTokenHeader == BbEngine::GxTokens::kTokenHeader && C::kTokenWords == BbEngine::GxTokens::kTokenWords);
static_assert(C::kMagic != BbEngine::GxTokens::kTokenMagic && C::kMagic != BbEngine::GxTokens::kBodyMagic);
static_assert(C::kDispatchMagic == BbEngine::GxDispatchTokens::kMagic);
static_assert((C::kMagic & BbNativeCalls::TagMask) != BbNativeCalls::TagMagic);

constexpr u32 kValue[C::kValueWords] = {0x3f800000, 0, 0x3f000000, 0xdeadbeef};

void TestToken() {
    const u64 id = 0x0000000500000007ull;
    const auto t = C::Token(id);
    Check(C::IsToken(t), "a copy token is recognised");
    const auto d = BbEngine::GxDispatchTokens::Token(id);
    Check(!C::IsToken(d), "a dispatch token is not a copy token");
    Check(C::IdOf(t) == id, "a copy token carries the whole 64-bit id");
    Check(!C::IsToken(std::span<const u32>(t.data(), 3)), "12 bytes do not hold a token");
    std::atomic<u64> shared{0};
    C::IdBlock block;
    Check(C::NextId(block, shared) != 0, "token id 0 is never handed out");
}

void TestRoom() {
    Check(C::Room(0x1000, 0x1010), "exactly a token's room is enough");
    Check(!C::Room(0x1000, 0x100c), "three dwords are not");
    Check(!C::Room(0, 0x1000) && !C::Room(0x1010, 0x1000), "no buffer or a cursor past the end is no room");
}

void TestCopy() {
    C::Record r = C::Copy(0x2000, 0x1000, 0x103, 0x77);
    Check(r.kind == C::Kind::Copy && r.dst == 0x2000 && r.src == 0x1000 && r.caller == 0x77, "a copy keeps its destination and source");
    Check(r.bytes == 0x100, "a copy moves whole dwords only");
    Check(r.groups == 1, "64 dwords are one workgroup");
    r = C::Copy(0x2000, 0x1000, 0x104, 0);
    Check(r.groups == 2, "65 dwords are two workgroups");
    r = C::Copy(0x2000, 0x1000, 0x400000000ull + 8, 0);
    Check(r.bytes == 8, "the dword count is the shader's 32-bit element count");
    r = C::Copy(0x2000, 0x1000, 0x1000, 0);
    Check(r.groups == 16 && r.bytes == 0x1000, "4096 bytes are 16 workgroups");
}

void TestFill() {
    C::Record r = C::Fill(0x10000, 0x100000040ull, 0x21, kValue, 0x55);
    Check(r.kind == C::Kind::Fill && r.dst == 0x10040, "a fill starts at the resource memory plus the 32-bit offset");
    Check(r.bytes == 0x30, "a fill covers whole 16-byte records");
    Check(r.groups == 1, "three records are one workgroup");
    Check(r.value[0] == kValue[0] && r.value[3] == kValue[3], "a fill keeps its 16-byte value");
    r = C::Fill(0x10000, 0, 1024 * 16 + 1, kValue, 0);
    Check(r.groups == 17, "1025 records are 17 workgroups");
    r = C::Fill(0x10000, 0, 64 * 16, kValue, 0);
    Check(r.groups == 1, "64 records are one workgroup");
}

C::Partner CopyPartner(const C::Record& r) {
    C::Partner p;
    p.ran = true;
    p.dims = {r.groups, 1, 1};
    p.Add(r.src, r.bytes, false);
    p.Add(r.dst, r.bytes, true);
    return p;
}

C::Partner FillPartner(const C::Record& r) {
    C::Partner p;
    p.ran = true;
    p.dims = {r.groups, 1, 1};
    p.Add(r.dst, r.bytes, true);
    p.Add(0x9000, C::kValueBytes, false);
    p.buffers[1].head_known = true;
    p.buffers[1].head = r.value;
    return p;
}

void TestJudgeCopy() {
    const C::Record r = C::Copy(0x2000, 0x1000, 0x1000, 0);
    C::Partner p = CopyPartner(r);
    Check(!C::Judge(r, p).Any(), "a copy pass with its buffers and groups is the same");
    p = CopyPartner(r);
    p.dims[1] = 2;
    Check(C::Judge(r, p).bad[C::Dims], "a second row of workgroups is a difference");
    p = CopyPartner(r);
    p.dims[0] = 15;
    Check(C::Judge(r, p).bad[C::Dims], "another workgroup count is a difference");
    p = CopyPartner(r);
    p.buffers[1].written = false;
    Check(C::Judge(r, p).bad[C::Destination], "a destination the pass only reads is a difference");
    p = CopyPartner(r);
    p.buffers[1].size = 0x800;
    Check(C::Judge(r, p).bad[C::Destination], "a destination of another size is a difference");
    p = CopyPartner(r);
    p.buffers[0].base = 0x1004;
    const C::Verdict v = C::Judge(r, p);
    Check(v.bad[C::Source] && !v.bad[C::Destination], "another source is a difference of the source only");
    p = CopyPartner(r);
    p.ran = false;
    const C::Verdict n = C::Judge(r, p);
    Check(n.bad[C::Ran] && !n.bad[C::Dims], "a pass whose dispatch did not run is that difference alone");
    p = CopyPartner(r);
    p.Add(0x5000, 16, false);
    Check(!C::Judge(r, p).Any(), "other buffers of the pass do not matter");
}

void TestJudgeFill() {
    const C::Record r = C::Fill(0x10000, 0x40, 0x100, kValue, 0);
    C::Partner p = FillPartner(r);
    Check(!C::Judge(r, p).Any(), "a fill pass with its buffer, value and groups is the same");
    p = FillPartner(r);
    p.buffers[1].head[2] ^= 1;
    Check(C::Judge(r, p).bad[C::Value], "another fill value is a difference");
    p = FillPartner(r);
    p.buffers[1].head_known = false;
    Check(C::Judge(r, p).bad[C::Value], "a value never read is not the same");
    p = FillPartner(r);
    p.buffers[1].size = 32;
    Check(C::Judge(r, p).bad[C::Value], "only a 16-byte constant holds the value");
    p = FillPartner(r);
    Check(!C::Judge(r, p).bad[C::Source], "a fill has no source");
    p = FillPartner(r);
    p.buffers[0].base = 0x10000;
    Check(C::Judge(r, p).bad[C::Destination], "a fill without its offset is a difference");
}

void TestRing() {
    auto ring = std::make_unique<C::Slot[]>(C::kRingSlots);
    const C::Record r = C::Copy(1, 2, 64, 9);
    C::Slot& s = ring[C::SlotIndex(5)];
    C::Record out;
    Check(C::Take(s, 5, out) == C::Lookup::Missing, "a free slot has no record");
    Check(C::Claim(s), "a free slot is claimed");
    Check(C::Take(s, 5, out) == C::Lookup::Writing, "a slot being written is not taken");
    C::Publish(s, 5, r);
    Check(!C::Claim(s), "a ready slot is not claimed again");
    Check(C::Take(s, 5 + C::kRingSlots, out) == C::Lookup::Held, "a slot holding another id is held");
    Check(C::Take(s, 5, out) == C::Lookup::Taken && out.caller == 9, "the slot's own id takes its record");
    Check(C::Take(s, 5, out) == C::Lookup::Missing, "a taken slot is free again");
}

void TestFlow() {
    C::Pending pending;
    C::Counts c;
    const C::Record r = C::Copy(0x2000, 0x1000, 0x100, 0);
    const C::Partner same = CopyPartner(r);
    Check(C::OnDispatch(pending, c, same) == C::Proof::Unjudged, "a dispatch without a token is not judged");
    C::OnToken(pending, c, C::Lookup::Taken, r);
    Check(C::OnDispatch(pending, c, same) == C::Proof::Same && c.same == 1 && c.compared[0] == 1, "a token's pass is compared once");
    Check(!pending.open, "the judged token is closed");
    Check(C::OnDispatch(pending, c, same) == C::Proof::Unjudged, "the next dispatch has no token left");
    C::OnToken(pending, c, C::Lookup::Taken, r);
    C::OnToken(pending, c, C::Lookup::Taken, r);
    Check(c.orphan == 1, "a token followed by another token is an orphan");
    C::Partner bad = same;
    bad.dims[0] = 7;
    Check(C::OnDispatch(pending, c, bad) == C::Proof::Differs && c.differ == 1 && c.fields[C::Dims] == 1,
          "a differing pass counts a difference and its field");
    C::OnToken(pending, c, C::Lookup::Held, r);
    Check(!pending.open && c.lookups[std::size_t(C::Lookup::Held)] == 1, "a held lookup opens nothing");
    const C::Record f = C::Fill(0x10000, 0, 0x40, kValue, 0);
    C::OnToken(pending, c, C::Lookup::Taken, f);
    Check(C::OnDispatch(pending, c, FillPartner(f)) == C::Proof::Same && c.compared[1] == 1, "a fill is counted as a fill");
    char line[1536];
    C::FormatLine(line, sizeof line, C::Mode::Compare, c, 10.0);
    const std::string text(line);
    Check(text.find("LANTERN_GX_COPY_TOKENS=2") != std::string::npos && text.find("differ 1") != std::string::npos &&
              text.find("orphan 1") != std::string::npos && text.find("fills 1") != std::string::npos,
          "the report names the switch, the differences, the orphans and the fills");
    C::Verdict v;
    v.bad[C::Value] = true;
    C::FormatDiffer(line, sizeof line, f, FillPartner(f), v);
    Check(std::string(line).find("the fill value") != std::string::npos, "a difference line names its field");
}

void TestTwoThreads() {
    constexpr u64 kCount = 20000;
    auto ring = std::make_unique<C::Slot[]>(C::kRingSlots);
    std::atomic<u64> published{0};
    std::atomic<bool> stuck{false};
    std::thread writer([&] {
        for (u64 id = 1; id <= kCount; ++id) {
            C::Slot& s = ring[C::SlotIndex(id)];
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!C::Claim(s)) {
                if (std::chrono::steady_clock::now() > deadline) {
                    stuck.store(true, std::memory_order_release);
                    return;
                }
                std::this_thread::yield();
            }
            C::Publish(s, id, C::Copy(0, 0, 4, id));
            published.store(id, std::memory_order_release);
        }
    });
    u64 taken = 0, wrong = 0;
    for (u64 id = 1; id <= kCount; ++id) {
        while (published.load(std::memory_order_acquire) < id && !stuck.load(std::memory_order_acquire)) std::this_thread::yield();
        if (published.load(std::memory_order_acquire) < id) break;
        C::Record out;
        C::Lookup l;
        while ((l = C::Take(ring[C::SlotIndex(id)], id, out)) == C::Lookup::Writing) std::this_thread::yield();
        if (l == C::Lookup::Taken) {
            ++taken;
            wrong += out.caller != id;
        }
    }
    writer.join();
    Check(taken == kCount && wrong == 0, "two threads: every record is taken once, by its own id");
}

int RunSuite() {
    g_failed = 0;
    TestToken();
    TestRoom();
    TestCopy();
    TestFill();
    TestJudgeCopy();
    TestJudgeFill();
    TestRing();
    TestFlow();
    TestTwoThreads();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_GX_COPY_TOKENS_MUTANTS
    using C::Mutant;
    int survivors = 0;
    for (int m = 0; m < static_cast<int>(Mutant::kCount); ++m) {
        C::selected_mutant = static_cast<Mutant>(m);
        const int found = RunSuite();
        if (m == static_cast<int>(Mutant::None)) {
            if (found) {
                std::printf("gx copy tokens mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("gx copy tokens mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("gx copy tokens mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("gx copy tokens mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("gx copy tokens: %d failures\n", g_failed);
        return 1;
    }
    std::printf("gx copy tokens: all tests passed\n");
    return 0;
#endif
}
