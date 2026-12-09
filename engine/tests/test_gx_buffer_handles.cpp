// SPDX-License-Identifier: GPL-3.0-or-later
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "gpu/shim/engine/gx_buffer_handles.h"
#include "gpu/shim/engine/gx_sealed.h"

namespace {
namespace H = BbEngine::GxBufferHandles;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
int g_failed = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_BUFFER_HANDLES_MUTANTS
        std::printf("FAILED: %s\n", what);
#else
        (void)what;
#endif
    }
}

constexpr u64 kArenaBase = 0x100000;
const int kArena = 0;

struct ModelSeal {
    u32 generation = 1;
    bool live = true;
    u64 base = 0, bytes = 0;
};

u64 Fnv(const std::vector<std::uint8_t>& data, u64 base, u64 bytes) {
    u64 h = 0xcbf29ce484222325ull;
    for (u64 i = 0; i < bytes; ++i) {
        const u64 at = base - kArenaBase + i;
        h = (h ^ (at < data.size() ? data[at] : 0)) * 0x100000001b3ull;
    }
    return h;
}

struct ModelCache {
    std::map<u32, ModelSeal> seals;
    std::vector<std::uint8_t> memory = std::vector<std::uint8_t>(1 << 20, 0x5a);
    u64 structure = 7;
    bool allowed = true;
    bool persistent = true;
    u64 describes = 0, obtains = 0, hashes = 0;

    u32 AddSeal(u32 id, u64 base, u64 bytes, u32 generation = 1) {
        seals[id] = {generation, true, base, bytes};
        return id;
    }
    bool Allowed() const { return allowed; }
    u64 Structure() const { return structure; }
    bool Valid(u32 id, u32 generation) const {
        const auto at = seals.find(id);
        return at != seals.end() && at->second.live && at->second.generation == generation;
    }
    bool Describe(u32 id, u32 generation, u64& base, u64& bytes) {
        ++describes;
        if (!Valid(id, generation)) return false;
        base = seals[id].base;
        bytes = seals[id].bytes;
        return true;
    }
    std::pair<const void*, u64> ObtainPersistent(u64 base, u64) {
        ++obtains;
        return {&kArena, base - kArenaBase + structure * 0x10};
    }
    bool Persistent(const void* buffer) const { return persistent && buffer == &kArena; }
    u64 Hash(u64 base, u64 bytes) {
        ++hashes;
        return Fnv(memory, base, bytes);
    }
};

H::Outcome Bind(H::Mode mode, H::Table& table, H::Tally& tally, ModelCache& cache, u32 id, u32 generation, u64 address, u64 size,
                bool vertex = true) {
    return H::Resolve(mode, table, tally, cache, vertex, id ? H::Record(id, generation) : 0, address, size);
}

void TestWords() {
    const auto live = [](u32 generation, bool is_live) {
        return [=](u32, u32* out) {
            *out = generation;
            return is_live;
        };
    };
    Expect(H::Capture(H::Word(5, 9), live(9, true)) == H::Record(5, 9), "a live seal's word is captured with its generation");
    Expect(H::RecordId(H::Record(5, 9)) == 5 && H::RecordGeneration(H::Record(5, 9)) == 9, "a record keeps id and generation");
    Expect(H::Capture(H::Word(5, 9) & 0x0fffffffu, live(9, true)) == 0, "a word without the tag is no handle");
    Expect(H::Capture(0x50000005u | (9u << H::kIdBits), live(9, true)) == 0, "another tag is no handle");
    Expect(H::Capture(H::Word(0, 9), live(9, true)) == 0, "id 0 is no handle");
    Expect(H::Capture(H::Word(5, 9), live(9, false)) == 0, "a retired seal is no handle");
    Expect(H::Capture(H::Word(5, 9), live(10, true)) == 0, "a seal sealed again since is no handle");
    Expect(H::Capture(H::Word(5, 9), live(9 + 1024, true)) == H::Record(5, 9 + 1024),
           "the full generation comes from the seal, not the word");
    Expect(H::Word(H::kIdMask, 3) >> H::kIdBits == (H::kTag >> H::kIdBits | 3), "the id stays below the generation bits");
}

void TestHolds() {
    Expect(H::Holds(0x1000, 0x100, 0x1000, 0x100), "the whole seal");
    Expect(H::Holds(0x1000, 0x100, 0x1080, 0x80), "the seal's tail");
    Expect(!H::Holds(0x1000, 0x100, 0x1080, 0x84), "past the end");
    Expect(!H::Holds(0x1000, 0x100, 0x1008, 0xfc), "past the end by four from an offset");
    Expect(!H::Holds(0x1000, 0x100, 0xff0, 0x10), "before the start");
    Expect(!H::Holds(0x1000, 0x100, 0x1100, 1), "at the end");
}

void TestFirstSightAndReuse() {
    ModelCache cache;
    H::Table table;
    H::Tally tally;
    cache.AddSeal(3, kArenaBase + 0x1000, 0x400);
    H::Outcome got = Bind(H::On, table, tally, cache, 3, 1, kArenaBase + 0x1100, 0x40);
    Expect(got.use == H::Use::Resolve && got.why == H::Unseen, "first sight resolves");
    Expect(got.buffer == &kArena && got.offset == 0x1100 + 7 * 0x10, "first sight binds the seal's place plus the range offset");
    Expect(cache.describes == 1 && cache.obtains == 1 && cache.hashes == 1, "first sight describes, obtains and hashes once");
    got = Bind(H::On, table, tally, cache, 3, 1, kArenaBase + 0x1200, 0x40);
    Expect(got.use == H::Use::Reuse && got.offset == 0x1200 + 7 * 0x10, "a reuse binds by id at the range's offset");
    Expect(cache.describes == 1 && cache.obtains == 1, "a reuse asks nothing of the registry or the cache");
    Expect(got.checked && !got.differ, "the first reuse is hashed and agrees");
    got = Bind(H::On, table, tally, cache, 3, 1, kArenaBase + 0x1200, 0x40);
    Expect(got.use == H::Use::Reuse && !got.checked, "later reuses are sampled");
    Expect(tally.counts.c[H::Resolved] == 1 && tally.counts.c[H::Reused] == 2, "resolves and reuses are counted");
}

void TestFallbacks() {
    ModelCache cache;
    H::Table table;
    H::Tally tally;
    cache.AddSeal(3, kArenaBase + 0x1000, 0x400);
    Expect(Bind(H::On, table, tally, cache, 0, 0, kArenaBase + 0x1000, 0x40).why == H::NoHandle, "no handle in the record");
    Expect(H::Resolve(H::On, table, tally, cache, true, H::Record(H::kIdCapacity, 1), kArenaBase, 4).why == H::NoHandle,
           "an id past the table is no handle");
    Expect(Bind(H::Off, table, tally, cache, 3, 1, kArenaBase + 0x1000, 0x40).use == H::Use::Fallback && tally.counts.c[H::Binds] == 2,
           "off binds nothing and counts nothing");
    cache.allowed = false;
    Expect(Bind(H::On, table, tally, cache, 3, 1, kArenaBase + 0x1000, 0x40).why == H::Refused, "memo refused");
    cache.allowed = true;
    Expect(Bind(H::On, table, tally, cache, 3, 1, kArenaBase + 0x1000, 0x40).use == H::Use::Resolve, "then resolves");
    Expect(Bind(H::On, table, tally, cache, 3, 1, kArenaBase + 0x1300, 0x200).why == H::PastEnd, "a range past the seal");
    cache.seals[3].live = false;
    Expect(Bind(H::On, table, tally, cache, 3, 1, kArenaBase + 0x1000, 0x40).why == H::Retired, "a retired seal falls back");
    cache.AddSeal(4, kArenaBase + 0x2000, 0x1'0000'0000ull);
    Expect(Bind(H::On, table, tally, cache, 4, 1, kArenaBase + 0x2000, 0x40).why == H::TooLarge, "a seal over 4 GiB");
    cache.AddSeal(5, kArenaBase + 0x3000, 0x100);
    cache.persistent = false;
    Expect(Bind(H::On, table, tally, cache, 5, 1, kArenaBase + 0x3000, 0x40).why == H::NotPersistent, "a stream copy is not bound");
    cache.persistent = true;
    Expect(Bind(H::On, table, tally, cache, 5, 1, kArenaBase + 0x3000, 0x40).use == H::Use::Resolve, "persistent again resolves");
}

void TestGenerationAndMoves() {
    ModelCache cache;
    H::Table table;
    H::Tally tally;
    cache.AddSeal(3, kArenaBase + 0x1000, 0x400);
    Bind(H::On, table, tally, cache, 3, 1, kArenaBase + 0x1000, 0x40);
    cache.AddSeal(3, kArenaBase + 0x8000, 0x400, 2);
    H::Outcome got = Bind(H::On, table, tally, cache, 3, 2, kArenaBase + 0x8040, 0x40);
    Expect(got.use == H::Use::Resolve && got.why == H::Unseen && got.offset == 0x8040 + 7 * 0x10,
           "the id sealed again is seen afresh at its new place");
    Expect(Bind(H::On, table, tally, cache, 3, 1, kArenaBase + 0x1000, 0x40).why == H::Retired, "the old generation falls back");
    got = Bind(H::On, table, tally, cache, 3, 2, kArenaBase + 0x8040, 0x40);
    Expect(got.use == H::Use::Reuse && got.offset == 0x8040 + 7 * 0x10, "the new generation is kept beside an old record");
    cache.structure = 9;
    const u64 hashes = cache.hashes;
    got = Bind(H::On, table, tally, cache, 3, 2, kArenaBase + 0x8040, 0x40);
    Expect(got.use == H::Use::Resolve && got.why == H::BuffersMoved && got.offset == 0x8040 + 9 * 0x10,
           "moved buffers are obtained again");
    Expect(cache.hashes == hashes && cache.describes == 3, "a move keeps the first-sight hash and describes the seal again");
    got = Bind(H::On, table, tally, cache, 3, 2, kArenaBase + 0x8040, 0x40);
    Expect(got.use == H::Use::Reuse && got.offset == 0x8040 + 9 * 0x10, "then reuses at the new place");
}

void TestBytesChanged() {
    ModelCache cache;
    H::Table table;
    H::Tally tally;
    cache.AddSeal(3, kArenaBase + 0x1000, 0x400);
    Bind(H::Compare, table, tally, cache, 3, 1, kArenaBase + 0x1000, 0x40);
    Expect(Bind(H::Compare, table, tally, cache, 3, 1, kArenaBase + 0x1000, 0x40).use == H::Use::Reuse, "unchanged bytes reuse");
    cache.memory[0x1200] ^= 1;
    H::Outcome got = Bind(H::Compare, table, tally, cache, 3, 1, kArenaBase + 0x1000, 0x40);
    Expect(got.differ && got.use == H::Use::Fallback && got.why == H::BytesChanged, "a byte changed under a live seal differs");
    Expect(got.difference.id == 3 && got.difference.generation == 1 && got.difference.hash_then != got.difference.hash_now &&
               got.difference.base == kArenaBase + 0x1000 && got.difference.bytes == 0x400,
           "the difference names the seal and both hashes");
    Expect(tally.counts.c[H::Differ] == 1 && tally.counts.c[H::Why(H::BytesChanged)] == 1, "the difference is counted");
    got = Bind(H::Compare, table, tally, cache, 3, 1, kArenaBase + 0x1000, 0x40);
    Expect(got.use == H::Use::Resolve && got.why == H::Unseen, "the entry is seen afresh after a difference");
    cache.memory[0x1fff] ^= 1;
    got = Bind(H::Compare, table, tally, cache, 3, 1, kArenaBase + 0x1000, 0x40);
    Expect(!got.differ, "bytes outside the seal do not matter");
}

void TestSampling(H::Mode mode, u64 reuses, u64 expected) {
    ModelCache cache;
    H::Table table;
    H::Tally tally;
    cache.AddSeal(3, kArenaBase + 0x1000, 0x40);
    Bind(mode, table, tally, cache, 3, 1, kArenaBase + 0x1000, 0x40);
    for (u64 i = 0; i < reuses; ++i) Bind(mode, table, tally, cache, 3, 1, kArenaBase + 0x1000, 0x40);
    Expect(tally.counts.c[H::Checked] == expected, mode == H::On ? "on: the first reuse and one in 64" : "compare: every reuse");
}

void TestCounts() {
    ModelCache cache;
    H::Table table;
    H::Tally tally;
    cache.AddSeal(3, kArenaBase + 0x1000, 0x40);
    Bind(H::On, table, tally, cache, 3, 1, kArenaBase + 0x1000, 0x40, true);
    Bind(H::On, table, tally, cache, 3, 1, kArenaBase + 0x1000, 0x40, false);
    Bind(H::On, table, tally, cache, 3, 1, kArenaBase + 0x1000, 0x40, false);
    Expect(tally.counts.c[H::VertexBinds] == 1 && tally.counts.c[H::IndexBinds] == 2, "vertex and index binds are told apart");
    Expect(tally.counts.c[H::Binds] == 3 && tally.counts.c[H::Fallbacks] == 0, "binds counted, none by address");
}

void TestLines() {
    H::Counts w;
    Expect(H::Suspect(H::On, w) == nullptr, "nothing to say without binds");
    w.c[H::Binds] = 10;
    w.c[H::Why(H::NoHandle)] = 10;
    w.c[H::Fallbacks] = 10;
    const char* why = H::Suspect(H::On, w);
    Expect(why && std::string(why).find("records") != std::string::npos, "no handle at all points at the records");
    w.c[H::Why(H::NoHandle)] = 2;
    w.c[H::Reused] = 8;
    w.c[H::Checked] = 4;
    w.c[H::Differ] = 4;
    why = H::Suspect(H::Compare, w);
    Expect(why && std::string(why).find("every check") != std::string::npos, "every check differing is suspect");
    w.c[H::Differ] = 0;
    Expect(H::Suspect(H::Compare, w) == nullptr, "a healthy window is not suspect");
    char line[1536];
    H::Format(line, sizeof line, H::On, w, 2.0);
    Expect(std::string(line).find("LANTERN_GX_BUFFER_HANDLES=1") != std::string::npos, "the line names the switch");
    Expect(std::string(line).find("by handle 4/s (80.0%") != std::string::npos, "the line gives the share by handle");
    H::Difference d{3, 1, 0x1000, 0x40, 0x1000, 0x400, 0x1111, 0x2222, true};
    H::FormatDifference(line, sizeof line, H::On, d);
    Expect(std::string(line).find("0000000000001111") != std::string::npos &&
               std::string(line).find("0000000000002222") != std::string::npos &&
               std::string(line).find("LANTERN_GX_BUFFER_HANDLES=0") != std::string::npos,
           "the difference line has both hashes and the switch to turn it off");
}

void TestTotals() {
    H::Totals totals;
    H::Tally tally;
    tally.counts.c[H::Binds] = 5;
    H::Publish(tally, totals);
    H::Counts last;
    Expect(H::Take(totals, last).c[H::Binds] == 5 && H::Take(totals, last).c[H::Binds] == 0, "take gives the change since the last");
    H::Difference d{7, 2, 0, 0, 0, 0, 1, 2, false};
    H::RecordFirst(totals, d);
    H::Difference other{8, 2, 0, 0, 0, 0, 1, 2, false};
    H::RecordFirst(totals, other);
    H::Difference out;
    Expect(H::TakeFirst(totals, out) && out.id == 7, "the first difference is kept");
    Expect(!H::TakeFirst(totals, out), "and shown once");
}

void TestPublishThreads() {
    H::Totals totals;
    std::atomic<bool> done{false};
    std::thread writer([&] {
        H::Tally tally;
        for (int i = 0; i < 200000; ++i) {
            ++tally.counts.c[H::Binds];
            if (tally.Due()) H::Publish(tally, totals);
        }
        H::Publish(tally, totals);
        done.store(true, std::memory_order_release);
    });
    H::Counts last;
    u64 seen = 0;
    bool monotonic = true;
    while (!done.load(std::memory_order_acquire)) {
        const u64 now = totals.counts[H::Binds].load(std::memory_order_relaxed);
        monotonic = monotonic && now >= seen;
        seen = now;
    }
    writer.join();
    Expect(monotonic && H::Take(totals, last).c[H::Binds] == 200000, "published counts only grow and end exact");
}

void TestRegistryThreads() {
    BbEngine::GxSealed::Registry registry(64);
    std::atomic<u32> holder{0};
    std::atomic<bool> done{false};
    std::thread maker([&] {
        for (u32 i = 0; i < 20000; ++i) {
            const u64 base = 0x10000ull * (1 + i % 8);
            u32 generation = 0;
            const u32 id = registry.Seal(base, 0x1000, &generation);
            holder.store(id ? H::Word(id, generation) : 0, std::memory_order_release);
            registry.RetireRange(base, 0x1000, BbEngine::GxSealed::ByRelease);
        }
        done.store(true, std::memory_order_release);
    });
    u64 captured = 0, wrong = 0;
    while (!done.load(std::memory_order_acquire)) {
        const u64 record = H::Capture(holder.load(std::memory_order_acquire),
                                      [&](u32 id, u32* generation) { return registry.LiveGeneration(id, generation); });
        if (!record) continue;
        ++captured;
        u64 base = 0, bytes = 0;
        if (registry.Describe(H::RecordId(record), H::RecordGeneration(record), &base, &bytes) &&
            (bytes != 0x1000 || base % 0x10000 != 0 || base == 0))
            ++wrong;
    }
    maker.join();
    (void)captured;
    Expect(wrong == 0, "a captured handle describes the range it was sealed with");
    u32 generation = 0;
    const u32 id = registry.Seal(0x500000, 0x200, &generation);
    u64 base = 0, bytes = 0;
    Expect(id && registry.Describe(id, generation, &base, &bytes) && base == 0x500000 && bytes == 0x200,
           "seal gives the generation it published");
    Expect(!registry.Describe(id, generation + 1, &base, &bytes), "describe refuses another generation");
    u32 live_generation = 0;
    Expect(registry.LiveGeneration(id, &live_generation) && live_generation == generation, "live generation reads back");
    registry.RetireRange(0x500000, 0x200, BbEngine::GxSealed::ByRelease);
    Expect(!registry.LiveGeneration(id, &live_generation) && !registry.Describe(id, generation, &base, &bytes),
           "a retired seal is neither live nor described");
}

int RunSuite() {
    g_failed = 0;
    TestWords();
    TestHolds();
    TestFirstSightAndReuse();
    TestFallbacks();
    TestGenerationAndMoves();
    TestBytesChanged();
    TestSampling(H::On, 200, 4);
    TestSampling(H::Compare, 50, 50);
    TestCounts();
    TestLines();
    TestTotals();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_BUFFER_HANDLES_MUTANTS
    TestPublishThreads();
    TestRegistryThreads();
    if (g_failed) return 1;
    int survivors = 0;
    for (int m = 0; m <= H::kMutants; ++m) {
        H::g_mutant = m;
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("buffer-handles mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m && !found) {
            std::printf("buffer-handles mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) return 1;
    std::printf("buffer-handles mutants: all %d caught\n", H::kMutants);
    return 0;
#else
    RunSuite();
    TestPublishThreads();
    TestRegistryThreads();
    if (g_failed) {
        std::printf("buffer-handles: %d checks failed\n", g_failed);
        return 1;
    }
    std::printf("buffer-handles: all tests passed\n");
    return 0;
#endif
}
