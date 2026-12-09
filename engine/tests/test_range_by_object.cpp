// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "gpu/shim/engine/range_by_object.h"

namespace {
namespace R = BbEngine::RangeByObject;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
int g_failed = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_RANGE_BY_OBJECT_MUTANTS
        std::printf("FAILED: %s\n", what);
#else
        (void)what;
#endif
    }
}

constexpr u64 kStreamLimit = 64;

struct ModelCache {
    int arena = 0, stream = 0;
    u64 structure = 7;
    u64 layout_shift = 0;
    u64 uploads = 0;
    u64 stream_at = 0;
    bool allowed = true;
    u64 obtains = 0, structure_reads = 0, bounds = 0;
    std::set<u64> dirty, hidden, in_place, gpu_modified;

    bool Allowed() const {
        return allowed;
    }
    u64 Structure() {
        ++structure_reads;
        return structure;
    }
    u64 Uploads() const {
        return uploads;
    }
    bool CopiedWhenBound(u64 base, u64 size) const {
        return size <= kStreamLimit && !gpu_modified.count(base);
    }
    std::pair<const void*, u64> Answer(u64 base, u64 size) const {
        if (CopiedWhenBound(base, size)) return {&stream, stream_at};
        return {&arena, base - 0x10000 + layout_shift};
    }
    std::pair<const void*, u64> Obtain(u64 base, u64 size) {
        ++obtains;
        if (CopiedWhenBound(base, size)) {
            stream_at += 256;
            return {&stream, stream_at};
        }
        if (in_place.count(base)) return Answer(base, size);
        const bool was_dirty = dirty.erase(base) != 0;
        if (hidden.erase(base) || was_dirty) ++uploads;
        return Answer(base, size);
    }
    bool CpuWritten(u64 base, u64) const {
        return dirty.count(base) != 0;
    }
    bool InPlace(u64 base, u64) const {
        return in_place.count(base) != 0;
    }
    bool Persistent(const void* buffer) const {
        return buffer != &stream;
    }
    void NoteBound(u64, u64) {
        ++bounds;
    }
    void MoveBuffers() {
        ++structure;
        layout_shift += 0x400;
    }
};

R::Outcome Bind(R::Mode mode, R::Entry& entry, R::Tally& tally, ModelCache& cache, u64 key, u64 base, u64 size) {
    return R::Resolve(mode, entry, tally, cache, key, base, size);
}

void TestJudge() {
    R::Entry kept{0x55, 0x20000, 4096, 7, &g_failed, 0x10000};
    const auto j = [&](R::Mode mode, u64 key, u64 base, u64 size, u64 structure, bool allowed) {
        return R::Judge(mode, kept, key, base, size, structure, allowed, [] { return false; });
    };
    Expect(j(R::Off, 0x55, 0x20000, 4096, 7, true).use == R::Use::Fallback, "mode 0: today's path");
    const R::Verdict hit = j(R::On, 0x55, 0x20000, 4096, 7, true);
    Expect(hit.use == R::Use::Reuse && hit.why == R::kReasons, "same key, range and buffers: reuse");
    Expect(j(R::Compare, 0x55, 0x20000, 4096, 7, true).use == R::Use::ObtainAndCheck, "mode 2 obtains and checks a reuse");
    const R::Verdict keyless = j(R::On, 0, 0x20000, 4096, 7, true);
    Expect(keyless.use == R::Use::Fallback && keyless.why == R::NotVersioned, "a range without a GX version: today's path");
    const R::Verdict keyless_refused = j(R::On, 0, 0x20000, 4096, 7, false);
    Expect(keyless_refused.why == R::NotVersioned, "a keyless range counts as not versioned before the gate");
    const R::Verdict empty = j(R::On, 0x55, 0x20000, 0, 7, true);
    Expect(empty.use == R::Use::Fallback && empty.why == R::NotVersioned, "an empty range: today's path");
    const R::Verdict refused = j(R::On, 0x55, 0x20000, 4096, 7, false);
    Expect(refused.use == R::Use::Fallback && refused.why == R::Refused, "memo gate closed: today's path");
    const R::Verdict other_base = j(R::On, 0x55, 0x30000, 4096, 7, true);
    Expect(other_base.use == R::Use::Obtain && other_base.why == R::Unseen, "another base: obtain");
    const R::Verdict other_size = j(R::On, 0x55, 0x20000, 2048, 7, true);
    Expect(other_size.use == R::Use::Obtain && other_size.why == R::Unseen, "another size at the same base: obtain");
    const R::Verdict moved = j(R::On, 0x57, 0x20000, 4096, 7, true);
    Expect(moved.use == R::Use::Obtain && moved.why == R::VersionMoved, "a GX version moved: obtain");
    const R::Verdict relaid = j(R::On, 0x55, 0x20000, 4096, 8, true);
    Expect(relaid.use == R::Use::Obtain && relaid.why == R::BuffersMoved, "arenas or residency moved: obtain");
    const R::Verdict written = R::Judge(R::On, kept, 0x55, 0x20000, 4096, 7, true, [] { return true; });
    Expect(written.use == R::Use::Obtain && written.why == R::CpuWritten, "CPU-modified pages: obtain and upload");
    R::Entry in_place = kept;
    in_place.in_place = true;
    Expect(R::Judge(R::On, in_place, 0x55, 0x20000, 4096, 7, true, [] { return true; }).use == R::Use::Reuse,
           "a range in place needs no upload: CPU writes don't stop its reuse");
    R::Entry blank;
    const R::Verdict first = R::Judge(R::On, blank, 0x55, 0, 4096, 0, true, [] { return false; });
    Expect(first.use == R::Use::Obtain && first.why == R::Unseen, "an empty slot never reuses, even at base 0");
}

void TestCompare() {
    int a = 0, b = 0;
    const R::Entry kept{1, 0x1000, 512, 3, &a, 0x40};
    Expect(!R::Differs(R::Contrast(kept, &a, 0x40, 512, false)), "same answer: no difference");
    const R::Check buffer = R::Contrast(kept, &b, 0x40, 512, false);
    Expect(buffer.buffer && !buffer.offset && !buffer.size && !buffer.upload && R::Differs(buffer), "another buffer differs");
    const R::Check offset = R::Contrast(kept, &a, 0x80, 512, false);
    Expect(offset.offset && !offset.buffer && R::Differs(offset), "another offset differs");
    const R::Check size = R::Contrast(kept, &a, 0x40, 256, false);
    Expect(size.size && R::Differs(size), "another size differs");
    const R::Check upload = R::Contrast(kept, &a, 0x40, 512, true);
    Expect(upload.upload && !upload.buffer && !upload.offset && R::Differs(upload),
           "the address path uploading guest data differs: a kept range would have read stale data");
}

void TestRemember() {
    int a = 0;
    R::Entry entry;
    R::Remember(entry, 9, 0x2000, 300, 4, &a, 0x90, true, true);
    Expect(entry.key == 9 && entry.base == 0x2000 && entry.size == 300 && entry.structure == 4 && entry.buffer == &a &&
               entry.offset == 0x90 && entry.in_place,
           "Remember stores every field");
    R::Remember(entry, 9, 0x2000, 300, 4, &a, 0x90, false, false);
    Expect(entry.buffer == nullptr && entry.key == 0, "a stream copy clears the slot");
}

void TestSequence() {
    ModelCache cache;
    R::Entry entry;
    R::Tally tally;
    const R::Outcome first = Bind(R::On, entry, tally, cache, 0x11, 0x20000, 4096);
    Expect(first.use == R::Use::Obtain && cache.obtains == 1 && first.buffer == &cache.arena && first.offset == 0x10000,
           "first sight obtains");
    Expect(entry.buffer == &cache.arena && entry.key == 0x11, "a persistent answer is kept");
    const R::Outcome again = Bind(R::On, entry, tally, cache, 0x11, 0x20000, 4096);
    Expect(again.use == R::Use::Reuse && cache.obtains == 1 && again.buffer == &cache.arena && again.offset == 0x10000,
           "a repeat reuses without obtaining");
    Expect(cache.bounds == 1, "a reuse still notes the range as bound");
    const R::Outcome bumped = Bind(R::On, entry, tally, cache, 0x13, 0x20000, 4096);
    Expect(bumped.use == R::Use::Obtain && cache.obtains == 2 && entry.key == 0x13, "a new GX version obtains and replaces");
    cache.MoveBuffers();
    const R::Outcome relaid = Bind(R::On, entry, tally, cache, 0x13, 0x20000, 4096);
    Expect(relaid.use == R::Use::Obtain && relaid.offset == 0x10400 && cache.obtains == 3,
           "moved arenas obtain the new place");
    const R::Outcome after = Bind(R::On, entry, tally, cache, 0x13, 0x20000, 4096);
    Expect(after.use == R::Use::Reuse && after.offset == 0x10400, "then reuse the new place");
    R::Entry small;
    const R::Outcome streamed = Bind(R::On, small, tally, cache, 0x21, 0x50000, 32);
    Expect(streamed.use == R::Use::Obtain && streamed.buffer == &cache.stream && small.buffer == nullptr,
           "a stream copy is never kept");
    const R::Outcome streamed_again = Bind(R::On, small, tally, cache, 0x21, 0x50000, 32);
    Expect(streamed_again.use == R::Use::Obtain && streamed_again.offset != streamed.offset,
           "a stream copy is copied again every time");
    R::Entry keyless;
    const u64 before = cache.obtains;
    const R::Outcome fell = Bind(R::On, keyless, tally, cache, 0, 0x60000, 4096);
    Expect(fell.use == R::Use::Fallback && cache.obtains == before && keyless.buffer == nullptr,
           "a keyless range is left to today's path untouched");
    cache.allowed = false;
    const R::Outcome refused = Bind(R::On, entry, tally, cache, 0x13, 0x20000, 4096);
    Expect(refused.use == R::Use::Fallback && cache.obtains == before, "a closed memo gate is left to today's path");
    cache.allowed = true;
    Expect(tally.counts.c[R::Seen] == 9 && tally.counts.c[R::Reused] == 2 && tally.counts.c[R::Obtained] == 5 &&
               tally.counts.c[R::Cleared] == 2 && tally.counts.c[R::Why(R::Unseen)] == 3 &&
               tally.counts.c[R::Why(R::VersionMoved)] == 1 && tally.counts.c[R::Why(R::BuffersMoved)] == 1 &&
               tally.counts.c[R::Why(R::NotVersioned)] == 1 && tally.counts.c[R::Why(R::Refused)] == 1,
           "counts follow every verdict");
    R::Tally off_tally;
    R::Entry off_entry;
    const R::Outcome off = Bind(R::Off, off_entry, off_tally, cache, 0x13, 0x20000, 4096);
    Expect(off.use == R::Use::Fallback && off_tally.counts.c[R::Seen] == 0, "mode 0 touches nothing");
}

void TestCompareMode() {
    ModelCache cache;
    R::Entry entry;
    R::Tally tally;
    Bind(R::Compare, entry, tally, cache, 0x31, 0x20000, 4096);
    const R::Outcome same = Bind(R::Compare, entry, tally, cache, 0x31, 0x20000, 4096);
    Expect(same.use == R::Use::ObtainAndCheck && same.checked && !same.differ && cache.obtains == 2,
           "mode 2 obtains every reuse and finds it equal");
    cache.hidden.insert(0x20000);
    const R::Outcome stale = Bind(R::Compare, entry, tally, cache, 0x31, 0x20000, 4096);
    Expect(stale.checked && stale.differ && stale.difference.uploaded && stale.difference.base == 0x20000,
           "a write neither the GX version nor the tracker saw is caught as an upload");
    Expect(stale.buffer == &cache.arena && stale.offset == 0x10000, "mode 2 always binds the address path's answer");
    cache.layout_shift = 0x800;
    const R::Outcome shifted = Bind(R::Compare, entry, tally, cache, 0x31, 0x20000, 4096);
    Expect(shifted.differ && shifted.difference.kept_offset == 0x10000 && shifted.difference.fresh_offset == 0x10800,
           "an answer that moved under the same structure is caught as an offset");
    const R::Outcome healed = Bind(R::Compare, entry, tally, cache, 0x31, 0x20000, 4096);
    Expect(healed.checked && !healed.differ, "a difference replaces the kept answer");
    Expect(tally.counts.c[R::Checked] == 4 && tally.counts.c[R::Differ] == 2 && tally.counts.c[R::DifferUpload] == 1 &&
               tally.counts.c[R::DifferOffset] == 1 && tally.counts.c[R::DifferBuffer] == 0,
           "check counts by kind");
    R::Totals totals;
    R::RecordFirst(totals, stale.difference);
    R::RecordFirst(totals, shifted.difference);
    R::Difference shown;
    Expect(R::TakeFirst(totals, shown) && shown.uploaded && shown.base == 0x20000, "the first difference is kept");
    Expect(!R::TakeFirst(totals, shown), "the first difference is shown once");
}

void TestNoOldPathOnHits() {
    ModelCache cache;
    R::Entry entry;
    R::Tally tally;
    Bind(R::On, entry, tally, cache, 0x41, 0x20000, 4096);
    const u64 obtains = cache.obtains, uploads = cache.uploads;
    int reused = 0, checked = 0;
    for (int i = 0; i < 1000; ++i) {
        const R::Outcome got = Bind(R::On, entry, tally, cache, 0x41, 0x20000, 4096);
        reused += got.use == R::Use::Reuse && got.buffer == &cache.arena && got.offset == 0x10000;
        checked += got.checked;
    }
    Expect(reused == 1000 && checked == 0, "mode 1 serves every hit from the kept range, no check");
    Expect(cache.obtains == obtains && cache.uploads == uploads, "mode 1 hits never run the address path");
    Expect(tally.counts.c[R::Seen] == 1001 && tally.counts.c[R::Reused] == 1000 && tally.counts.c[R::Obtained] == 1,
           "the one miss is the only address path use, and it is counted");
    R::Entry compared;
    R::Tally compare_tally;
    Bind(R::Compare, compared, compare_tally, cache, 0x42, 0x30000, 4096);
    const u64 before = cache.obtains;
    for (int i = 0; i < 10; ++i) Bind(R::Compare, compared, compare_tally, cache, 0x42, 0x30000, 4096);
    Expect(cache.obtains == before + 10 && compare_tally.counts.c[R::Checked] == 10, "mode 2 still obtains and checks every hit");
}

void TestOracle(R::Mode mode, unsigned seed) {
    std::mt19937_64 random(seed);
    ModelCache cache;
    R::Tally tally;
    std::vector<R::Entry> entries(R::kSlots);
    constexpr int kRanges = 24;
    u64 versions[kRanges];
    for (int r = 0; r < kRanges; ++r) versions[r] = 1;
    const auto base_of = [](int r) { return 0x20000 + u64(r) * 0x3000; };
    const auto size_of = [](int r) { return r % 5 == 0 ? u64(48) : u64(512 + 64 * r); };
    for (int r = 1; r < kRanges; r += 4) cache.in_place.insert(base_of(r));
    bool wrong = false;
    for (int step = 0; step < 20000; ++step) {
        const u64 roll = random() % 100;
        const int r = int(random() % kRanges);
        if (roll < 3) {
            cache.MoveBuffers();
            continue;
        }
        if (roll < 8) {
            ++versions[r];
            cache.dirty.insert(base_of(r));
            continue;
        }
        if (roll < 12) {
            cache.dirty.insert(base_of(r));
            continue;
        }
        if (roll < 15) {
            if (!cache.gpu_modified.erase(base_of(r))) cache.gpu_modified.insert(base_of(r));
            continue;
        }
        const u64 key = r % 7 == 0 ? 0 : (u64(r) << 32 | versions[r]);
        const u64 base = base_of(r), size = size_of(r);
        R::Entry& entry = entries[R::SlotOf(base, size)];
        const auto expected = cache.Answer(base, size);
        const R::Outcome got = Bind(mode, entry, tally, cache, key, base, size);
        if (got.use == R::Use::Fallback) {
            wrong = wrong || key != 0;
            continue;
        }
        if (expected.first != &cache.stream && (got.buffer != expected.first || got.offset != expected.second)) wrong = true;
        if (expected.first == &cache.stream && got.buffer != &cache.stream) wrong = true;
        if (got.differ) wrong = true;
        if (cache.dirty.count(base) && !cache.in_place.count(base) && got.use == R::Use::Reuse) wrong = true;
    }
    Expect(!wrong, "versions plus the CPU-write check: every reuse equals the address path, no check differs, no dirty VRAM reused");
    Expect(tally.counts.c[R::Reused] + tally.counts.c[R::Checked] > 1000, "the oracle run reuses ranges");
    Expect(tally.counts.c[R::Why(R::NotVersioned)] > 0, "the oracle run sees keyless ranges");
    Expect(tally.counts.c[R::Why(R::CpuWritten)] > 0, "the oracle run sees CPU writes without a version");
}

void TestCpuWritten() {
    ModelCache cache;
    R::Entry entry;
    R::Tally tally;
    Bind(R::On, entry, tally, cache, 0x51, 0x20000, 4096);
    cache.dirty.insert(0x20000);
    const R::Outcome written = Bind(R::On, entry, tally, cache, 0x51, 0x20000, 4096);
    Expect(written.use == R::Use::Obtain && cache.uploads == 1 && cache.dirty.empty(),
           "a CPU write with no GX version obtains, and the address path uploads it");
    Expect(tally.counts.c[R::Why(R::CpuWritten)] == 1, "counted as cpu written");
    Expect(Bind(R::On, entry, tally, cache, 0x51, 0x20000, 4096).use == R::Use::Reuse, "clean again: reuse");
    R::Entry placed;
    cache.in_place.insert(0x40000);
    Bind(R::On, placed, tally, cache, 0x52, 0x40000, 4096);
    cache.dirty.insert(0x40000);
    Expect(placed.in_place && Bind(R::On, placed, tally, cache, 0x52, 0x40000, 4096).use == R::Use::Reuse,
           "a range in place keeps reusing through CPU writes");
}

void TestCopiedWhenBound() {
    ModelCache cache;
    R::Entry entry;
    R::Tally tally;
    cache.gpu_modified.insert(0x50000);
    cache.in_place.insert(0x50000);
    const R::Outcome first = Bind(R::On, entry, tally, cache, 0x61, 0x50000, 32);
    Expect(first.buffer == &cache.arena && entry.buffer == &cache.arena,
           "a small range the GPU wrote is bound where it lies and kept");
    Expect(Bind(R::On, entry, tally, cache, 0x61, 0x50000, 32).use == R::Use::Reuse, "and reused while the GPU's mark holds");
    cache.gpu_modified.clear();
    const R::Outcome copied = Bind(R::On, entry, tally, cache, 0x61, 0x50000, 32);
    Expect(copied.use == R::Use::Obtain && copied.buffer == &cache.stream,
           "once the mark is gone the address path copies it when bound, and so does the step");
    Expect(tally.counts.c[R::Why(R::CopiedWhenBound)] == 1 && entry.buffer == nullptr, "counted, and the slot is cleared");
    R::Entry checked;
    cache.gpu_modified.insert(0x58000);
    Bind(R::Compare, checked, tally, cache, 0x62, 0x58000, 32);
    cache.gpu_modified.clear();
    const R::Outcome compared = Bind(R::Compare, checked, tally, cache, 0x62, 0x58000, 32);
    Expect(compared.use == R::Use::Obtain && !compared.differ, "=2 takes the same rule before it compares");
    R::Entry large;
    Bind(R::On, large, tally, cache, 0x63, 0x60000, 4096);
    Expect(Bind(R::On, large, tally, cache, 0x63, 0x60000, 4096).use == R::Use::Reuse, "a range over the copy limit is not copied");
}

void TestSlots() {
    Expect(R::SlotOf(0x20000, 4096) < R::kSlots && R::SlotOf(~u64(0), ~u64(0)) < R::kSlots, "slots stay in the table");
    Expect(R::SlotOf(0x20000, 4096) == R::SlotOf(0x20000, 4096), "a range keeps its slot");
    int spread = 0;
    for (u64 i = 0; i < 64; ++i) spread += R::SlotOf(0x20000 + i * 0x1000, 4096) != R::SlotOf(0x20000, 4096);
    Expect(spread > 56, "nearby ranges spread over the slots");
}

void TestLines() {
    R::Counts w;
    w.c[R::Seen] = 1000;
    w.c[R::Reused] = 600;
    w.c[R::Obtained] = 300;
    w.c[R::Cleared] = 50;
    w.c[R::Why(R::NotVersioned)] = 100;
    w.c[R::Checked] = 9;
    w.c[R::Differ] = 1;
    w.c[R::DifferUpload] = 1;
    char line[1024];
    R::Format(line, sizeof line, R::On, w, 2.0);
    const std::string text = line;
    Expect(text.find("reused 300/s (60.0%)") != std::string::npos, "the line shows the reuse rate");
    Expect(text.find("old path for misses 200/s") != std::string::npos, "the line counts the misses the address path served");
    Expect(text.find("not versioned 100") != std::string::npos, "the line shows reasons");
    Expect(text.find("checked 9, differ 1 (buffer 0, offset 0, size 0, upload 1)") != std::string::npos,
           "the line shows checks by kind");
    R::Difference d{0x77, 0x20000, 4096, nullptr, nullptr, 0x10, 0x20, 4096, true};
    R::FormatDifference(line, sizeof line, d);
    const std::string first = line;
    Expect(first.find("LANTERN_RANGE_BY_OBJECT=0") != std::string::npos && first.find("uploaded") != std::string::npos,
           "the first difference names the switch and the upload");
    R::Counts none;
    none.c[R::Seen] = 10;
    none.c[R::Why(R::NotVersioned)] = 10;
    const char* why = R::Suspect(R::On, none);
    Expect(why != nullptr && std::strstr(why, "GX version") != nullptr, "every range keyless is suspect for that reason");
    R::Counts fine;
    fine.c[R::Seen] = 10;
    fine.c[R::Reused] = 5;
    fine.c[R::Why(R::NotVersioned)] = 2;
    Expect(R::Suspect(R::On, fine) == nullptr, "a healthy window is not suspect");
    R::Totals totals;
    R::Tally tally;
    tally.counts.c[R::Reused] = 4;
    R::Publish(tally, totals);
    R::Counts last;
    Expect(R::Take(totals, last).c[R::Reused] == 4 && R::Take(totals, last).c[R::Reused] == 0, "windows take deltas");
}

int RunSuite() {
    g_failed = 0;
    TestJudge();
    TestCompare();
    TestRemember();
    TestSequence();
    TestCompareMode();
    TestNoOldPathOnHits();
    TestCpuWritten();
    TestCopiedWhenBound();
    TestOracle(R::On, 1);
    TestOracle(R::On, 2);
    TestOracle(R::Compare, 3);
    TestSlots();
    TestLines();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_RANGE_BY_OBJECT_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= R::kMutants; ++m) {
        R::g_mutant = m;
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("range-by-object mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m && !found) {
            std::printf("range-by-object mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) return 1;
    std::printf("range-by-object mutants: all %d caught\n", R::kMutants);
    return 0;
#else
    if (RunSuite()) {
        std::printf("range-by-object: %d checks failed\n", g_failed);
        return 1;
    }
    std::printf("range-by-object: all tests passed\n");
    return 0;
#endif
}
