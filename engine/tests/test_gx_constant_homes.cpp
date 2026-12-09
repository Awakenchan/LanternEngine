// SPDX-License-Identifier: GPL-3.0-or-later
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "gpu/shim/engine/gx_constant_homes.h"

namespace {
namespace H = BbEngine::GxConstantHomes;
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
int g_failed = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_CONSTANT_HOMES_MUTANTS
        std::printf("FAILED: %s\n", what);
#else
        (void)what;
#endif
    }
}

constexpr u64 kBase = 0x200000;

struct Guest {
    std::vector<u8> bytes = std::vector<u8>(1 << 16);
    Guest() {
        for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = u8(i * 7 + 3);
    }
    u8* At(u64 address) { return bytes.data() + (address - kBase); }
    void Read(u64 from, u64 n, u8* to) { std::memcpy(to, At(from), n); }
};

u64 Fnv(const void* data, u64 n) {
    u64 h = 0xcbf29ce484222325ull;
    for (u64 i = 0; i < n; ++i) h = (h ^ static_cast<const u8*>(data)[i]) * 0x100000001b3ull;
    return h;
}

void TestHandles() {
    const u32 h = H::HandleOf(77, 5);
    Expect(H::IsHandle(h) && H::HandleIndex(h) == 77 && H::HandleGeneration(h) == 5, "handle round trip");
    Expect(!H::IsHandle(BbEngine::GxBufferHandles::Word(77, 5)), "a seal's 0xA word is not a home");
    Expect(!H::IsHandle(0), "zero is not a home");
    Expect(H::IsRingHome(H::RingOffset(h)) && H::RingHandle(H::RingOffset(h)) == h && !H::IsRingHome(0x1000), "ring offset carries the handle");
}

void TestRule() {
    Expect(H::Rule(0, 0, 4, 256) == H::kNoHomes, "default constant buffer is homed");
    Expect(H::Rule(2, 1, 4, 256) == H::kNoHomes, "dynamic with CPU write is homed");
    Expect(H::Rule(0, 0, 4 | 1, 256) == H::OtherBind, "constant and vertex is refused");
    Expect(H::Rule(0, 0, 1, 256) == H::NotConstant, "vertex buffer is not constant");
    Expect(H::Rule(1, 0, 4, 256) == H::NotConstant, "immutable usage is not a home");
    Expect(H::Rule(0, 1, 4, 256) == H::CpuAccess, "default with CPU access is refused");
    Expect(H::Rule(0, 0, 4, 0) == H::Size && H::Rule(0, 0, 4, 100 << 10) == H::Size, "empty or over 64 KiB is refused");
    Expect(H::Rule(0, 0, 4, 64 << 10) == H::kNoHomes, "64 KiB is homed");
}

void TestClasses() {
    bool fits = true;
    for (u64 bytes : {1ull, 255ull, 256ull, 257ull, 800ull, 4096ull, 4097ull, 9000ull, 20000ull, 65536ull}) {
        fits = fits && H::ClassBytes(H::ClassOf(bytes)) >= bytes;
    }
    Expect(fits, "every class holds its sizes");
    Expect(H::ClassBytes(0) == 256 && H::ClassOf(300) == 1 && H::ClassBytes(H::ClassOf(65536)) == 65536, "class sizes");
    H::Table table;
    const auto a = table.Make(1, kBase, 300, 0), b = table.Make(2, kBase + 0x1000, 300, 0);
    const H::Home* ea = table.Bindable(a.handle);
    const H::Home* eb = table.Bindable(b.handle);
    Expect(ea && eb && ea->block == eb->block && (eb->offset >= ea->offset + 300 || ea->offset >= eb->offset + 300),
           "two homes of one class do not share bytes");
    Expect(ea && ea->offset % 256 == 0 && eb && eb->offset % 256 == 0, "home offsets keep 256-byte alignment");
}

void TestBudget() {
    H::Table table(1024);
    const auto a = table.Make(1, kBase, 400, 0);
    const auto b = table.Make(2, kBase + 0x1000, 400, 0);
    const auto c = table.Make(3, kBase + 0x2000, 400, 0);
    Expect(a.handle && b.handle && !c.handle && c.why == H::Budget, "the budget refuses the third home");
    Expect(table.Held() == 1024 && table.Blocks() == 1, "held bytes and one block");
}

void TestSealWordOnRelease() {
    H::Table table;
    const auto a = table.Make(0x1000, kBase, 512, 10);
    const u32 seal = BbEngine::GxBufferHandles::Word(H::HandleIndex(a.handle), 0);
    Expect(a.handle && H::HandleIndex(seal) == H::HandleIndex(a.handle) && H::HandleGeneration(seal) == H::HandleGeneration(a.handle),
           "the seal word decodes to the home's index and generation");
    Expect(!table.EndHandle(seal, 0x1000, H::Gone, 10) && table.IsLive(a.handle) && table.Ends(H::Gone) == 0,
           "a release holding a seal word does not end a home");
    Expect(table.EndHandle(a.handle, 0x1000, H::Gone, 10), "the home's own word still ends it");
}

void TestLifetime() {
    H::Table table;
    const auto a = table.Make(0x1000, kBase, 512, 10);
    Expect(a.handle && table.IsLive(a.handle) && table.LiveCount() == 1, "made live");
    Expect(!table.EndHandle(a.handle, 0x2000, H::Gone, 10) && table.IsLive(a.handle), "another holder does not end it");
    Expect(table.EndHandle(a.handle, 0x1000, H::Gone, 10), "its holder ends it");
    u32 state = H::Free;
    Expect(table.Bindable(a.handle, &state) && state == H::Ended && !table.IsLive(a.handle), "an ended home stays bindable");
    Expect(table.Find(kBase, 16, nullptr) == H::Meet::None, "an ended home is out of the address index");
    const auto b = table.Make(0x3000, kBase + 0x8000, 512, 11);
    Expect(table.Bindable(a.handle) != nullptr && table.Reclaimed() == 0, "not taken back before its frames pass");
    const auto c = table.Make(0x4000, kBase + 0x9000, 512, 10 + H::kEndFrames);
    Expect(table.Reclaimed() == 1 && table.Bindable(a.handle) == nullptr, "taken back after its frames");
    Expect(c.handle && H::HandleIndex(c.handle) == H::HandleIndex(a.handle) && c.handle != a.handle,
           "a reused index carries a new generation");
    const H::Home* ec = table.Bindable(c.handle);
    Expect(ec && ec->memory == kBase + 0x9000, "the new home is its own");
    Expect(b.handle && table.Ends(H::Gone) == 1, "end counted");
    Expect(table.Bindable(H::HandleOf(100, 0)) == nullptr, "an index never made is not bindable");
}

void TestReplacedAndOver() {
    H::Table table;
    const auto a = table.Make(1, kBase, 1024, 0);
    const auto b = table.Make(2, kBase, 1024, 0);
    Expect(!table.IsLive(a.handle) && table.IsLive(b.handle) && table.Ends(H::Replaced) == 1, "a home over the same memory ends the old");
    const auto c = table.Make(3, kBase + 0x4000, 256, 0);
    Expect(table.EndOver(kBase + 0x4000 + 16, 8, H::CpuWrite, 0) == 1 && !table.IsLive(c.handle) && table.IsLive(b.handle),
           "a write ends only the homes it meets");
    Expect(table.EndOver(kBase + 0x10000, 64, H::Edge, 0) == 0, "a write elsewhere ends nothing");
}

void TestFind() {
    H::Table table;
    const auto a = table.Make(1, kBase, 256, 0);
    u32 found = 0;
    Expect(table.Find(kBase, 256, &found) == H::Meet::Inside && found == a.handle, "a whole copy-back is inside");
    Expect(table.Find(kBase + 128, 128, nullptr) == H::Meet::Inside, "a copy to the end is inside");
    Expect(table.Find(kBase + 128, 129, nullptr) == H::Meet::Straddle, "one byte past the end straddles");
    Expect(table.Find(kBase - 8, 16, nullptr) == H::Meet::Straddle, "from before the start straddles");
    Expect(table.Find(kBase + 256, 16, nullptr) == H::Meet::None, "past the home meets nothing");
}

void TestMirror() {
    Guest guest;
    const auto read = [&](u64 from, u64 n, u8* to) { guest.Read(from, n, to); };
    H::Mirror m;
    const u32 h = H::HandleOf(3, 1);
    std::vector<u8> source(64, 0xee);
    Expect(H::CopyInto(m, h, kBase, 256, kBase + 64, 64, source.data(), read) == H::CopyFillFirst, "a partial copy fills first");
    std::vector<u8> expect(guest.At(kBase), guest.At(kBase) + 256);
    std::memcpy(expect.data() + 64, source.data(), 64);
    Expect(m.filled && m.data == expect, "the mirror holds the guest bytes and the copy");
    H::Mirror whole;
    std::vector<u8> all(256, 0x11);
    Expect(H::CopyInto(whole, h, kBase, 256, kBase, 256, all.data(), read) == H::CopyIn && whole.data == all, "a whole copy needs no fill");
    H::Mirror filled;
    H::FillInto(filled, h, kBase, 256, kBase, 256, 0x04030201u, read);
    Expect(filled.data[0] == 1 && filled.data[1] == 2 && filled.data[2] == 3 && filled.data[3] == 4 && filled.data[5] == 2, "fill pattern");
}

void TestCheck() {
    Guest guest;
    const auto read = [&](u64 from, u64 n, u8* to) { guest.Read(from, n, to); };
    H::Mirror m;
    const u32 h = H::HandleOf(4, 1);
    H::Difference d;
    Expect(H::Check(m, h, kBase, 256, kBase, 64, guest.At(kBase), read, Fnv, &d) == H::CheckFilled, "first check fills");
    Expect(H::Check(m, h, kBase, 256, kBase, 64, guest.At(kBase), read, Fnv, &d) == H::CheckSame, "same bytes agree");
    Expect(H::Check(m, h, kBase, 256, kBase + 200, 100, guest.At(kBase + 200), read, Fnv, &d) == H::CheckPast, "past the end counted");
    Expect(H::Check(m, h, kBase, 256, kBase + 512, 4, guest.At(kBase + 512), read, Fnv, &d) == H::CheckNoHome, "outside the home");
    guest.At(kBase)[10] ^= 0xff;
    Expect(H::Check(m, h, kBase, 256, kBase, 64, guest.At(kBase), read, Fnv, &d) == H::CheckDiffer && d.handle == h && d.address == kBase &&
               d.size == 64 && d.hash_home != d.hash_today,
           "a write the home never heard of differs");
    Expect(H::Check(m, h, kBase, 256, kBase, 64, guest.At(kBase), read, Fnv, &d) == H::CheckSame, "the mirror is refilled after a difference");
    const u32 other = H::HandleOf(4, 2);
    Expect(H::Check(m, other, kBase, 256, kBase, 64, guest.At(kBase), read, Fnv, &d) == H::CheckFilled, "another generation refills");
    std::vector<u8> source(256, 0x22);
    H::CopyInto(m, other, kBase, 256, kBase, 256, source.data(), read);
    std::memcpy(guest.At(kBase), source.data(), 256);
    Expect(H::Check(m, other, kBase, 256, kBase, 256, guest.At(kBase), read, Fnv, &d) == H::CheckSame, "a copy-back seen keeps it the same");
}

void TestDecide() {
    H::Table table;
    const auto a = table.Make(1, kBase, 512, 0);
    H::Upload up;
    H::Decision d = H::Decide(table, up, a.handle, kBase, 512, 64, false);
    Expect(d.use == H::Use::Upload && d.why == H::BindUploaded && d.bytes == 512 && d.memory == kBase, "first bind uploads");
    H::Uploaded(up, d);
    d = H::Decide(table, up, a.handle, kBase, 256, 64, true);
    Expect(d.use == H::Use::Home && d.why == H::BindHome, "an uploaded home binds in a pass");
    table.NoteWritten(a.handle);
    d = H::Decide(table, up, a.handle, kBase, 256, 64, true);
    Expect(d.use == H::Use::Fallback && d.why == H::FallPending && d.queue, "a written home waits for the pass's end");
    d = H::Decide(table, up, a.handle, kBase, 256, 64, true);
    Expect(d.use == H::Use::Fallback && !d.queue, "queued once");
    d = H::Decide(table, up, a.handle, kBase, 256, 64, false);
    Expect(d.use == H::Use::Upload, "outside a pass it uploads");
    H::Uploaded(up, d);
    Expect(!up.queued && H::Decide(table, up, a.handle, kBase, 256, 64, true).use == H::Use::Home, "uploaded again, bound");
    Expect(H::Decide(table, up, a.handle, kBase + 256, 512, 64, false).why == H::FallRange, "past the home's bytes falls back");
    Expect(H::Decide(table, up, a.handle, kBase + 16, 16, 64, false).why == H::FallAlign, "an unaligned offset falls back");
    Expect(H::Decide(table, up, a.handle, kBase - 16, 16, 0, false).why == H::FallRange, "before the home falls back");
    table.NoteWritten(a.handle);
    table.EndHandle(a.handle, 1, H::Gone, 0);
    Expect(H::Decide(table, up, a.handle, kBase, 256, 64, false).why == H::FallEnded, "an ended home with a write unseen falls back");
    Expect(H::Decide(table, up, a.handle ^ (1u << H::kIndexBits), kBase, 256, 64, false).why == H::FallStale, "a stale generation falls back");
    H::Upload fresh;
    const auto b = table.Make(2, kBase + 0x2000, 512, 0);
    H::Upload copy = up;
    Expect(H::Decide(table, copy, b.handle, kBase + 0x2000, 64, 64, true).why == H::FallPending, "another handle on the slot starts over");
    (void)fresh;
}

void TestCounts() {
    H::Totals totals;
    H::Tally a, b;
    a.Note(H::CopyIn);
    a.Note(H::CopyIn);
    b.Note(H::BindHome);
    H::Publish(a, totals);
    H::Publish(b, totals);
    H::NoteMade(totals, H::kNoHomes);
    H::NoteMade(totals, H::Size);
    H::Window last;
    const H::Window w = H::Take(totals, last);
    Expect(w.events.c[H::CopyIn] == 2 && w.events.c[H::BindHome] == 1 && w.events.c[H::CopyFillFirst] == 0, "tallies add up");
    Expect(w.homed == 1 && w.no_home[H::Size] == 1, "made counted");
    const H::Window again = H::Take(totals, last);
    Expect(again.events.c[H::CopyIn] == 0 && again.homed == 0, "take returns the window only");
    char line[4096];
    H::Format(line, sizeof(line), H::Compare, w, 1.0);
    const std::string text(line);
    Expect(text.find("LANTERN_GX_CONSTANT_HOMES=2") != std::string::npos && text.find("copied in 2/s") != std::string::npos &&
               text.find("bound by home 1/s") != std::string::npos && text.find("empty or over 64 KiB 1") != std::string::npos,
           "line names the counts");
    H::Window refused;
    refused.no_home[H::NotConstant] = 5;
    Expect(H::Suspect(H::Compare, refused) != nullptr, "made with none homed is suspect");
    Expect(H::Suspect(H::Compare, w) == nullptr, "a normal window is not suspect");
    H::Window differ;
    differ.homed = 1;
    differ.events.c[H::CheckDiffer] = 3;
    Expect(H::Suspect(H::Compare, differ) != nullptr, "every comparison differing is suspect");
    H::Difference d{H::HandleOf(9, 2), kBase, 64, kBase, 256, 1, 2};
    H::RecordFirst(totals, d);
    H::RecordFirst(totals, H::Difference{});
    H::Difference out;
    Expect(H::TakeFirst(totals, out) && out.handle == d.handle && !H::TakeFirst(totals, out), "first difference once");
    H::FormatDifference(line, sizeof(line), out);
    Expect(std::string(line).find("home 9 generation 2") != std::string::npos, "difference line");
}

void TestThreads() {
    H::Table table;
    std::atomic<bool> go{false};
    std::atomic<u64> made{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            while (!go.load()) {
            }
            for (int i = 0; i < 2000; ++i) {
                const u64 holder = 0x100000ull * (t + 1) + u64(i) * 0x100;
                const auto m = table.Make(holder, holder, 256, u64(i));
                if (!m.handle) continue;
                made.fetch_add(1);
                if (!table.Bindable(m.handle)) Expect(false, "a home just made is bindable");
                table.EndHandle(m.handle, holder, H::Gone, u64(i));
            }
        });
    }
    go.store(true);
    for (auto& thread : threads) thread.join();
    Expect(made.load() == 8000 && table.LiveCount() == 0, "threads make and end every home");
}

int RunSuite() {
    g_failed = 0;
    TestHandles();
    TestRule();
    TestClasses();
    TestBudget();
    TestLifetime();
    TestReplacedAndOver();
    TestFind();
    TestMirror();
    TestSealWordOnRelease();
    TestCheck();
    TestDecide();
    TestCounts();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_CONSTANT_HOMES_MUTANTS
    TestThreads();
    if (g_failed) return 1;
    int survivors = 0;
    for (int m = 0; m <= H::kMutants; ++m) {
        H::g_mutant = m;
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("constant-homes mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m && !found) {
            std::printf("constant-homes mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) return 1;
    std::printf("constant-homes mutants: all %d caught\n", H::kMutants);
    return 0;
#else
    RunSuite();
    TestThreads();
    if (g_failed) {
        std::printf("constant-homes: %d checks failed\n", g_failed);
        return 1;
    }
    std::printf("constant-homes: all tests passed\n");
    return 0;
#endif
}
