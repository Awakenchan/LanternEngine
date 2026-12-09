// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "gpu/shim/engine/gx_index_handle.h"

namespace {
namespace H = BbEngine::GxIndexHandle;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
int g_failed = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_INDEX_HANDLE_MUTANTS
        std::printf("FAILED: %s\n", what);
#else
        (void)what;
#endif
    }
}

constexpr u64 kStreamLimit = 0x4000;
constexpr u64 kArenaBase = 0x100000;

struct ModelSeal {
    H::Seal seal;
    bool live = true;
};

struct ModelCache {
    int arena = 0, stream = 0, other_arena = 0;
    u64 structure = 7;
    u64 layout_shift = 0;
    u64 old_path_shift = 0;
    u64 arena_bytes = 1ull << 40;
    u64 uploads = 0;
    u64 stream_at = 0;
    bool allowed = true;
    bool persistent_whole = true;
    bool old_path_other_arena = false;
    u64 persistent_calls = 0, obtains = 0, bounds = 0, finds = 0;
    std::vector<ModelSeal> seals;
    std::set<u64> dirty;
    std::map<u64, u64> unseen;

    u32 AddSeal(u64 base, u64 bytes) {
        const u32 id = u32(seals.size() + 1);
        seals.push_back({{id, 1, base, bytes}, true});
        return id;
    }
    void Refresh(u32 id) {
        ++seals[id - 1].seal.generation;
    }
    void Retire(u32 id) {
        seals[id - 1].live = false;
        ++seals[id - 1].seal.generation;
    }
    bool Allowed() const {
        return allowed;
    }
    u64 Structure() const {
        return structure;
    }
    bool Valid(u32 id, u32 generation) const {
        return id && id <= seals.size() && seals[id - 1].live && seals[id - 1].seal.generation == generation;
    }
    bool Find(u64 address, u64 size, H::Seal& out) {
        ++finds;
        if (!size) return false;
        for (const ModelSeal& s : seals) {
            if (s.live && address >= s.seal.base && address - s.seal.base < s.seal.bytes) {
                out = s.seal;
                return true;
            }
        }
        return false;
    }
    u64 Mapped(u64 address) const {
        return address - kArenaBase + layout_shift;
    }
    std::pair<const void*, u64> ObtainPersistent(u64 base, u64) {
        ++persistent_calls;
        if (!persistent_whole) return {&stream, 0};
        return {&arena, Mapped(base)};
    }
    std::pair<const void*, u64> Obtain(u64 address, u64 size) {
        ++obtains;
        if (size <= kStreamLimit) {
            stream_at += 256;
            return {&stream, stream_at};
        }
        if (dirty.count(address)) {
            ++uploads;
            dirty.erase(address);
        }
        return {old_path_other_arena ? &other_arena : &arena, Mapped(address) + old_path_shift};
    }
    u64 Uploads() const {
        return uploads;
    }
    bool CpuWritten(u64 address, u64) const {
        return dirty.count(address) != 0;
    }
    u64 GuestHash(u64 address, u64 size) const {
        const auto it = unseen.find(address);
        return (address * 0x9E3779B97F4A7C15ull) ^ (size << 1) ^ (it == unseen.end() ? 0 : it->second);
    }
    bool Persistent(const void* buffer) const {
        return buffer == &arena || buffer == &other_arena;
    }
    u64 Room(const void*, u64 offset) const {
        return offset < arena_bytes ? arena_bytes - offset : 0;
    }
    void NoteBound(u64, u64) {
        ++bounds;
    }
};

struct Rig {
    ModelCache cache;
    H::Entry entries[H::kSlots]{};
    H::Tally tally;

    H::Outcome Draw(H::Mode mode, u64 address, u64 size) {
        return H::Resolve(mode, entries[H::SlotOf(address)], tally, cache, address, size);
    }
};

void TestOff() {
    Rig rig;
    rig.cache.AddSeal(0x200000, 0x10000);
    const H::Outcome got = rig.Draw(H::Off, 0x200100, 0x100);
    Expect(got.use == H::Use::Fallback && !got.buffer, "off falls back");
    Expect(rig.cache.finds == 0 && rig.cache.obtains == 0 && rig.cache.persistent_calls == 0, "off asks nothing");
    Expect(rig.Draw(H::On, 0x200100, 0).use == H::Use::Fallback, "an empty range falls back");
}

void TestFirstUseAndReuse() {
    Rig rig;
    rig.cache.AddSeal(0x200000, 0x10000);
    H::Outcome got = rig.Draw(H::On, 0x200100, 0x200);
    Expect(got.use == H::Use::Resolve && got.why == H::Unseen, "first sight resolves the seal");
    Expect(rig.cache.persistent_calls == 1, "the whole seal is obtained once, never stream-copied");
    Expect(got.buffer == &rig.cache.arena && got.offset == rig.cache.Mapped(0x200100), "bound at the range inside the seal");
    Expect(got.checked && !got.differ, "a first use is checked against the address path");
    Expect(rig.cache.bounds == 1, "the bind is noted for residency");
    const u64 obtains = rig.cache.obtains;
    got = rig.Draw(H::On, 0x200800, 0x40);
    Expect(got.use == H::Use::Reuse && rig.cache.persistent_calls == 1, "another range of the same seal reuses the handle");
    Expect(got.buffer == &rig.cache.arena && got.offset == rig.cache.Mapped(0x200800), "its offset is the range's place in the seal");
    Expect(rig.cache.obtains == obtains && rig.cache.finds == 1, "a reuse neither obtains nor searches the registry");
    Expect(rig.cache.bounds == 2, "a reuse is noted for residency too");
    Expect(rig.tally.counts.c[H::Reused] == 1 && rig.tally.counts.c[H::Resolved] == 1, "counted");
}

void TestRefusalsAndFallbacks() {
    Rig rig;
    rig.cache.AddSeal(0x200000, 0x10000);
    rig.cache.allowed = false;
    H::Outcome got = rig.Draw(H::On, 0x200100, 0x100);
    Expect(got.use == H::Use::Fallback && got.why == H::Refused, "a refused memo falls back");
    rig.cache.allowed = true;
    got = rig.Draw(H::On, 0x300000, 0x100);
    Expect(got.use == H::Use::Fallback && got.why == H::NoSeal, "outside every seal falls back");
    got = rig.Draw(H::On, 0x20ff00, 0x200);
    Expect(got.use == H::Use::Fallback && got.why == H::PastEnd, "a range past the sealed end falls back");
    rig.Draw(H::On, 0x200100, 0x100);
    got = rig.Draw(H::On, 0x20ff00, 0x200);
    Expect(got.use == H::Use::Fallback && got.why == H::PastEnd, "a kept handle is not used past the seal's end");
    rig.Draw(H::On, 0x200100, 0x100);
    got = rig.Draw(H::On, 0x210000, 0x100);
    Expect(got.use == H::Use::Fallback && got.why == H::NoSeal, "the byte after a kept seal is not bound by it");

    Rig large;
    large.cache.AddSeal(0x1000000000ull, 0x100000000ull);
    got = large.Draw(H::On, 0x1000000100ull, 0x100);
    Expect(got.use == H::Use::Fallback && got.why == H::TooLarge, "a seal over 4 GiB falls back");

    Rig streamed;
    streamed.cache.AddSeal(0x200000, 0x100);
    streamed.cache.persistent_whole = false;
    got = streamed.Draw(H::On, 0x200000, 0x40);
    Expect(got.use == H::Use::Fallback && got.why == H::NotPersistent, "a seal the cache cannot keep falls back");
    got = streamed.Draw(H::On, 0x200000, 0x40);
    Expect(got.use == H::Use::Fallback && streamed.cache.persistent_calls == 2, "and is not kept");
}

void TestInvalidation() {
    Rig rig;
    const u32 id = rig.cache.AddSeal(0x200000, 0x10000);
    rig.Draw(H::On, 0x200100, 0x100);
    rig.cache.Refresh(id);
    rig.cache.layout_shift = 0x5000;
    H::Outcome got = rig.Draw(H::On, 0x200100, 0x100);
    Expect(got.use == H::Use::Resolve && got.why == H::Moved, "a refreshed seal is resolved again");
    Expect(got.offset == rig.cache.Mapped(0x200100), "at its new place");
    rig.cache.structure = 8;
    rig.cache.layout_shift = 0x9000;
    got = rig.Draw(H::On, 0x200100, 0x100);
    Expect(got.use == H::Use::Resolve && got.why == H::BuffersMoved, "a buffer layout change resolves again");
    Expect(got.offset == rig.cache.Mapped(0x200100), "at the moved place");
    rig.cache.Retire(id);
    got = rig.Draw(H::On, 0x200100, 0x100);
    Expect(got.use == H::Use::Fallback && got.why == H::NoSeal, "a retired seal falls back to the address path");
}

void TestCompare() {
    Rig rig;
    rig.cache.AddSeal(0x200000, 0x100000);
    rig.Draw(H::Compare, 0x200000, 0x8000);
    H::Outcome got = rig.Draw(H::Compare, 0x200000, 0x8000);
    Expect(got.use == H::Use::Reuse && got.checked && !got.differ, "compare checks every reuse");

    rig.cache.old_path_shift = 0x100;
    got = rig.Draw(H::Compare, 0x200000, 0x8000);
    Expect(got.differ && got.difference.check.offset && !got.difference.check.buffer, "an offset difference is found");
    Expect(got.offset == rig.cache.Mapped(0x200000) + 0x100, "and the address path is bound for that draw");
    rig.cache.old_path_shift = 0;

    rig.Draw(H::Compare, 0x200000, 0x8000);
    rig.cache.old_path_other_arena = true;
    got = rig.Draw(H::Compare, 0x200000, 0x8000);
    Expect(got.differ && got.difference.check.buffer, "a buffer difference is found");
    rig.cache.old_path_other_arena = false;

    rig.Draw(H::Compare, 0x200000, 0x8000);
    rig.cache.dirty.insert(0x200000);
    const u64 obtains = rig.cache.obtains;
    got = rig.Draw(H::Compare, 0x200000, 0x100);
    Expect(got.use == H::Use::Fallback && got.why == H::CpuWritten && !got.checked && !got.buffer,
           "guest bytes CPU-written since the seal take the address path, which copies them");
    Expect(rig.cache.obtains == obtains, "the fallback leaves the copy to the address path");
    got = rig.Draw(H::Compare, 0x200000, 0x8000);
    Expect(got.use == H::Use::Fallback && got.why == H::CpuWritten, "a larger range over the written bytes falls back too");
    rig.cache.dirty.clear();
    got = rig.Draw(H::Compare, 0x200000, 0x8000);
    Expect(got.use == H::Use::Reuse && got.checked && !got.differ, "once clean the kept handle is used again");

    rig.Draw(H::Compare, 0x200000, 0x8000);
    rig.cache.arena_bytes = rig.cache.Mapped(0x200000) + 0x10;
    got = rig.Draw(H::Compare, 0x200000, 0x8000);
    Expect(got.differ && got.difference.check.bytes, "a handle without room for the range differs in bytes");
    rig.cache.arena_bytes = 1ull << 40;

    Expect(rig.tally.counts.c[H::Differ] == 3 && rig.tally.counts.c[H::DifferOffset] == 1 &&
               rig.tally.counts.c[H::DifferBuffer] == 1 && rig.tally.counts.c[H::DifferContents] == 0 &&
               rig.tally.counts.c[H::DifferBytes] == 1 && rig.tally.counts.c[H::Why(H::CpuWritten)] == 2,
           "every difference counted by field");

    rig.Draw(H::Compare, 0x200000, 0x100);
    const u64 resolved = rig.tally.counts.c[H::Resolved];
    rig.cache.old_path_shift = 0x40;
    rig.Draw(H::Compare, 0x210000, 0x8000);
    rig.cache.old_path_shift = 0;
    const u64 calls = rig.cache.persistent_calls;
    got = rig.Draw(H::Compare, 0x210000, 0x8000);
    Expect(got.use == H::Use::Resolve && rig.cache.persistent_calls == calls + 1 && rig.tally.counts.c[H::Resolved] == resolved + 2,
           "a handle that differed is dropped and resolved again");
}

void TestGuestBytes() {
    Rig rig;
    rig.cache.AddSeal(0x200000, 0x10000);
    H::Outcome got = rig.Draw(H::Compare, 0x200100, 0x100);
    Expect(got.checked && !got.differ, "a first use records the guest bytes' hash");
    got = rig.Draw(H::Compare, 0x200100, 0x100);
    Expect(got.checked && !got.differ, "unchanged guest bytes are no difference");
    got = rig.Draw(H::Compare, 0x200100, 0x80);
    Expect(got.checked && !got.differ, "another range of the same entry only records its hash");
    rig.cache.unseen[0x200100] = 5;
    got = rig.Draw(H::Compare, 0x200100, 0x100);
    Expect(got.checked && !got.differ, "a range seen at another size first records its hash");
    rig.cache.unseen[0x200100] = 6;
    got = rig.Draw(H::Compare, 0x200100, 0x100);
    Expect(got.differ && got.difference.check.guest && !got.difference.check.contents,
           "guest bytes that changed with no CPU-write mark differ");
    Expect(rig.tally.counts.c[H::DifferGuest] == 1, "counted as guest bytes changed unseen");
    char line[1024];
    H::FormatDifference(line, sizeof(line), H::Compare, got.difference);
    Expect(std::string(line).find("guest bytes changed with no CPU-write mark") != std::string::npos, "named in the difference line");
    rig.Draw(H::Compare, 0x200100, 0x100);
    rig.cache.dirty.insert(0x200100);
    rig.cache.unseen[0x200100] = 7;
    got = rig.Draw(H::Compare, 0x200100, 0x100);
    Expect(got.use == H::Use::Fallback && got.why == H::CpuWritten, "marked bytes still take the address path");
}

void TestStreamedOldPath() {
    Rig rig;
    rig.cache.AddSeal(0x200000, 0x10000);
    rig.Draw(H::Compare, 0x200100, 0x100);
    const H::Outcome got = rig.Draw(H::Compare, 0x200100, 0x100);
    Expect(got.checked && !got.differ, "a stream-copied old path is not a buffer or offset difference");
    Expect(got.buffer == &rig.cache.arena, "and the handle stays bound");
}

void TestContrastContents() {
    const int buffer = 0;
    H::OldPath stale;
    stale.stale = true;
    Expect(H::Contrast(&buffer, 0, 0x1000, 0x100, stale).contents, "stale guest bytes on the address path are a contents difference");
    H::OldPath uploaded;
    uploaded.uploaded = true;
    Expect(H::Contrast(&buffer, 0, 0x1000, 0x100, uploaded).contents, "an upload by the address path is a contents difference");
    Expect(!H::Differs(H::Contrast(&buffer, 0, 0x1000, 0x100, H::OldPath{})), "a clean streamed address path is no difference");
}

void TestSampling() {
    Rig rig;
    rig.cache.AddSeal(0x200000, 0x10000);
    rig.Draw(H::On, 0x200100, 0x100);
    u64 checked = 0;
    for (u32 i = 0; i < 640; ++i) checked += rig.Draw(H::On, 0x200100, 0x100).checked;
    Expect(checked == 10, "mode 1 checks one reuse in 64");
    Expect(rig.tally.counts.c[H::Checked] == 11, "plus the first use");
}

void TestDifferenceRecord() {
    H::Totals totals;
    H::Difference d;
    d.address = 0x1234;
    H::RecordFirst(totals, d);
    d.address = 0x5678;
    H::RecordFirst(totals, d);
    H::Difference out;
    Expect(H::TakeFirst(totals, out) && out.address == 0x1234, "the first difference is kept");
    Expect(!H::TakeFirst(totals, out), "and shown once");
}

void TestLines() {
    Rig rig;
    rig.cache.AddSeal(0x200000, 0x10000);
    for (u32 i = 0; i < 10; ++i) rig.Draw(H::On, 0x200100, 0x100);
    H::Totals totals;
    H::Publish(rig.tally, totals);
    H::Counts last;
    const H::Counts w = H::Take(totals, last);
    char line[1024];
    H::Format(line, sizeof(line), H::On, w, 3, 1.0);
    const std::string text = line;
    Expect(text.find("index ranges 10/s, by handle 10/s (100.0%; 9/s reused, 1/s resolved)") != std::string::npos, "the line counts");
    Expect(text.find("refreshed by GPU writes or moves so far 3") != std::string::npos, "and the refreshes");
    Expect(H::Suspect(H::On, w) == nullptr, "a working step is not suspect");
    H::Counts none;
    none.c[H::Ranges] = 5;
    none.c[H::Why(H::NoSeal)] = 5;
    Expect(H::Suspect(H::On, none) != nullptr && std::string(H::Suspect(H::On, none)).find("live seal") != std::string::npos,
           "no live seal at all is suspect");
    H::Difference d;
    d.check.offset = true;
    H::FormatDifference(line, sizeof(line), H::On, d);
    Expect(std::string(line).find("differ in offset; the step is off") != std::string::npos, "the difference line");
}

void TestOracle(u32 seed) {
    std::mt19937_64 random(seed);
    Rig rig;
    std::vector<u32> ids;
    for (u32 i = 0; i < 24; ++i) ids.push_back(rig.cache.AddSeal(0x200000 + u64(i) * 0x30000, 0x8000 + (random() % 0x20000)));
    for (u32 step = 0; step < 20000; ++step) {
        const u32 roll = u32(random() % 100);
        if (roll < 3) rig.cache.Refresh(ids[random() % ids.size()]);
        if (roll == 3) {
            ++rig.cache.structure;
            rig.cache.layout_shift = (random() % 64) * 0x1000;
        }
        if (roll == 4) rig.cache.Retire(ids[random() % ids.size()]);
        if (roll == 5) {
            const u32 at = u32(random() % ids.size());
            if (!rig.cache.seals[at].live) {
                rig.cache.seals[at].live = true;
                ++rig.cache.seals[at].seal.generation;
            }
        }
        const H::Seal& s = rig.cache.seals[random() % ids.size()].seal;
        const u64 address = s.base + (random() % (s.bytes + 0x400));
        const u64 size = 2 + (random() % 0x6000);
        if (roll >= 6 && roll < 12) rig.cache.dirty.insert(address);
        const bool written = rig.cache.CpuWritten(address, size);
        const H::Outcome got = rig.Draw(H::On, address, size);
        H::Seal truth;
        const bool sealed = rig.cache.Find(address, size, truth) && BbEngine::GxSealed::Holds(truth.base, truth.bytes, address, size);
        if (got.use == H::Use::Fallback) {
            Expect(!sealed || got.why == H::Refused || (written && got.why == H::CpuWritten),
                   "the oracle: only unsealed or CPU-written ranges fall back");
            if (written) rig.cache.dirty.erase(address);
            continue;
        }
        Expect(!written, "the oracle: CPU-written guest bytes are never bound by handle");
        Expect(sealed, "the oracle: a handle is bound only inside a live seal");
        Expect(got.buffer == &rig.cache.arena && got.offset == rig.cache.Mapped(address), "the oracle: every handle bind is current");
        Expect(!got.differ, "the oracle: no check differs");
    }
}

int RunSuite() {
    g_failed = 0;
    TestOff();
    TestFirstUseAndReuse();
    TestRefusalsAndFallbacks();
    TestInvalidation();
    TestCompare();
    TestGuestBytes();
    TestStreamedOldPath();
    TestContrastContents();
    TestSampling();
    TestDifferenceRecord();
    TestLines();
    TestOracle(1);
    TestOracle(2);
    return g_failed;
}
}

int main() {
#ifdef LANTERN_INDEX_HANDLE_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= H::kMutants; ++m) {
        H::g_mutant = m;
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("index-handle mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m && !found) {
            std::printf("index-handle mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) return 1;
    std::printf("index-handle mutants: all %d caught\n", H::kMutants);
    return 0;
#else
    if (RunSuite()) {
        std::printf("index-handle: %d checks failed\n", g_failed);
        return 1;
    }
    std::printf("index-handle: all tests passed\n");
    return 0;
#endif
}
