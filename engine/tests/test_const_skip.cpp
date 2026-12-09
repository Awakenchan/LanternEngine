// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "gpu/shim/engine/const_skip.h"

namespace {
namespace S = BbEngine::ConstSkip;
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
int g_failed = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_CONST_SKIP_MUTANTS
        std::printf("FAILED: %s\n", what);
#else
        (void)what;
#endif
    }
}

struct ModelRing {
    std::vector<u8> bytes;
    u64 capacity = 0, alignment = 16, position = 0, last_at = 0;
    u64 holds = 0;
    mutable u64 live_calls = 0;
    std::vector<u64> held_at;
    const u8* guest = nullptr;

    explicit ModelRing(u64 capacity_) : bytes(capacity_), capacity(capacity_) {}

    bool Live(u64 at) const {
        ++live_calls;
        return at + capacity / 2 >= position;
    }
    void Hold(u64 at) {
        ++position;
        ++holds;
        held_at.push_back(at);
    }
    bool Copy(u64 address, u64 size, u64& offset) {
        u64 at = (position + alignment - 1) & ~(alignment - 1);
        if (at % capacity + size > capacity) at += capacity - at % capacity;
        position = at + size;
        last_at = at;
        offset = at % capacity;
        std::memcpy(bytes.data() + offset, guest + address, size);
        return true;
    }
    u64 LastAt() const {
        return last_at;
    }
    const u8* Data(u64 offset) const {
        return bytes.data() + offset;
    }
};

struct FullRing : ModelRing {
    using ModelRing::ModelRing;
    bool Copy(u64, u64, u64&) {
        return false;
    }
};

void TestJudge() {
    S::Memo memo;
    S::Remember(memo, 0x1000, 256, 7, 4096, 4096);
    const auto j = [&](S::Mode mode, u64 address, u64 size, bool versioned, u32 version, bool gpu, bool live) {
        return S::Judge(mode, memo, address, size, versioned, version, gpu, live);
    };
    Expect(j(S::On, 0x1000, 256, true, 7, false, true).use == S::Use::Reuse, "same address, size and version reuse");
    Expect(j(S::Compare, 0x1000, 256, true, 7, false, true).use == S::Use::CopyAndCheck,
           "compare mode copies and checks where 1 would reuse");
    const S::Verdict unversioned = j(S::On, 0x1000, 256, false, 7, false, true);
    Expect(unversioned.use == S::Use::Copy && unversioned.why == S::NotVersioned, "no GX version: copy");
    const S::Verdict gpu = j(S::On, 0x1000, 256, true, 7, true, true);
    Expect(gpu.use == S::Use::Copy && gpu.why == S::GpuWritten, "GPU-written: copy");
    const S::Verdict sized = j(S::On, 0x1000, 128, true, 7, false, true);
    Expect(sized.use == S::Use::Copy && sized.why == S::Unseen, "another size at the same address: copy");
    const S::Verdict moved = j(S::On, 0x1000, 256, true, 8, false, true);
    Expect(moved.use == S::Use::Copy && moved.why == S::VersionMoved, "a guest update since: copy");
    const S::Verdict gone = j(S::On, 0x1000, 256, true, 7, false, false);
    Expect(gone.use == S::Use::Copy && gone.why == S::SlotGone, "the ring slot past its lifetime: copy");
    const S::Verdict other = j(S::On, 0x2000, 256, true, 7, false, true);
    Expect(other.use == S::Use::Copy && other.why == S::Unseen, "another address: copy");
    Expect(j(S::Compare, 0x1000, 256, true, 7, true, true).use == S::Use::Copy, "compare mode: GPU-written copies unchecked");
}

void TestRemembers() {
    Expect(!S::Remembers({S::Use::Copy, S::NotVersioned}, false), "an unversioned copy leaves the memo");
    Expect(!S::Remembers({S::Use::Copy, S::GpuWritten}, false), "a GPU-written copy leaves the memo");
    Expect(S::Remembers({S::Use::Copy, S::Unseen}, false) && S::Remembers({S::Use::Copy, S::VersionMoved}, false) &&
               S::Remembers({S::Use::Copy, S::SlotGone}, false),
           "a versioned copy replaces the memo");
    Expect(!S::Remembers({S::Use::Reuse, S::kReasons}, false), "a reuse keeps the memo");
    Expect(!S::Remembers({S::Use::CopyAndCheck, S::kReasons}, false),
           "a check that agrees keeps the kept slot, as 1 would keep reusing it");
    Expect(S::Remembers({S::Use::CopyAndCheck, S::kReasons}, true), "a check that differs moves to the fresh copy");
    S::Memo memo;
    S::Remember(memo, 0xabc0, 96, 41, 1234, 1234);
    Expect(memo.address == 0xabc0 && memo.size == 96 && memo.version == 41 && memo.at == 1234 && memo.offset == 1234,
           "Remember stores every field");
}

void TestFirstDiffering() {
    u8 a[64], b[64];
    for (int i = 0; i < 64; ++i) a[i] = b[i] = u8(i * 7);
    Expect(S::FirstDiffering(a, b, 64) == 64, "equal bytes report the size");
    b[0] ^= 1;
    Expect(S::FirstDiffering(a, b, 64) == 0, "the first byte differing");
    b[0] ^= 1;
    b[37] ^= 0x80;
    Expect(S::FirstDiffering(a, b, 64) == 37, "a middle byte differing");
    b[37] ^= 0x80;
    b[63] ^= 2;
    Expect(S::FirstDiffering(a, b, 64) == 63, "the last byte differing");
}

void TestServeSequence() {
    std::vector<u8> guest(1 << 16);
    for (std::size_t i = 0; i < guest.size(); ++i) guest[i] = u8(i * 13 + 5);
    ModelRing ring(1 << 14);
    ring.guest = guest.data();
    S::Memo memo;
    S::Tally tally;
    S::Outcome first = S::Serve(S::On, memo, tally, ring, 0x100, 128, true, 3, false);
    Expect(first.served == S::Served::Copied && memo.address == 0x100 && memo.version == 3, "first sight copies and remembers");
    S::Outcome again = S::Serve(S::On, memo, tally, ring, 0x100, 128, true, 3, false);
    Expect(again.served == S::Served::Reused && again.offset == first.offset, "a repeat binds the kept slot");
    Expect(ring.holds == 1 && ring.held_at.back() == memo.at, "a reuse holds the kept slot for the new packet");
    Expect(tally.counts.c[S::Reused] == 1 && tally.counts.c[S::ReusedBytes] == 128 && tally.counts.c[S::Copied] == 1 &&
               tally.counts.c[S::CopiedBytes] == 128 && tally.counts.c[S::Seen] == 2 &&
               tally.counts.c[S::Why(S::Unseen)] == 1,
           "counts: one copy, one reuse");
    S::Outcome moved = S::Serve(S::On, memo, tally, ring, 0x100, 128, true, 4, false);
    Expect(moved.served == S::Served::Copied && moved.offset != first.offset && memo.version == 4,
           "a moved version copies and moves the memo");
    FullRing full(1 << 14);
    full.guest = guest.data();
    S::Memo empty;
    S::Tally full_tally;
    S::Outcome refused = S::Serve(S::On, empty, full_tally, full, 0x100, 128, true, 3, false);
    Expect(refused.served == S::Served::Full && empty.address == 0 && full_tally.counts.c[S::Seen] == 0,
           "a full ring leaves the binding to the general path, uncounted");
}

void TestUnversionedLeavesMemo() {
    std::vector<u8> guest(1 << 16);
    for (std::size_t i = 0; i < guest.size(); ++i) guest[i] = u8(i * 7 + 1);
    ModelRing ring(1 << 14);
    ring.guest = guest.data();
    S::Memo memo;
    S::Tally tally;
    S::Serve(S::On, memo, tally, ring, 0x100, 128, true, 3, false);
    const S::Memo kept = memo;
    const u64 calls = ring.live_calls;
    const S::Outcome plain = S::Serve(S::On, memo, tally, ring, 0x100, 128, false, 0, false);
    Expect(plain.served == S::Served::Copied && ring.live_calls == calls && memo.at == kept.at && memo.version == kept.version,
           "a binding without a GX version copies and never looks at the kept slot");
    const S::Outcome written = S::Serve(S::On, memo, tally, ring, 0x100, 128, true, 3, true);
    Expect(written.served == S::Served::Copied && ring.live_calls == calls, "a GPU-written binding copies without the kept slot");
    Expect(tally.counts.c[S::Why(S::NotVersioned)] == 1 && tally.counts.c[S::Why(S::GpuWritten)] == 1,
           "both misses are counted by reason");
    const S::Outcome hit = S::Serve(S::On, memo, tally, ring, 0x100, 128, true, 3, false);
    Expect(hit.served == S::Served::Reused && ring.live_calls == calls + 1, "a versioned repeat still reuses its kept slot");
}

void TestCompareSequence() {
    std::vector<u8> guest(1 << 16);
    for (std::size_t i = 0; i < guest.size(); ++i) guest[i] = u8(i * 3 + 1);
    ModelRing ring(1 << 14);
    ring.guest = guest.data();
    S::Memo memo;
    S::Tally tally;
    const S::Outcome first = S::Serve(S::Compare, memo, tally, ring, 0x200, 64, true, 9, false);
    const u64 kept_at = memo.at;
    const S::Outcome same = S::Serve(S::Compare, memo, tally, ring, 0x200, 64, true, 9, false);
    Expect(same.served == S::Served::Copied && same.checked && !same.differ && same.offset != first.offset,
           "compare mode copies anyway and the check agrees");
    Expect(memo.at == kept_at && ring.holds == 0, "an agreeing check keeps the old slot, no hold");
    guest[0x200 + 17] ^= 0x5a;
    const S::Outcome stale = S::Serve(S::Compare, memo, tally, ring, 0x200, 64, true, 9, false);
    Expect(stale.checked && stale.differ && stale.difference.byte == 17 && stale.difference.address == 0x200 &&
               stale.difference.fresh_byte == guest[0x200 + 17] && stale.difference.kept_byte != guest[0x200 + 17],
           "a write without a version bump shows as a difference at its byte");
    Expect(memo.at != kept_at, "after a difference the memo moves to the fresh copy");
    Expect(tally.counts.c[S::Checked] == 2 && tally.counts.c[S::Differ] == 1 && tally.counts.c[S::Reused] == 0,
           "compare counts: two checks, one differs, nothing reused");
}

void TestOracle(S::Mode mode, unsigned seed) {
    std::mt19937 rng(seed);
    constexpr u64 kGuest = 1 << 15;
    std::vector<u8> guest(kGuest);
    for (auto& b : guest) b = u8(rng());
    std::vector<u32> version(kGuest / 16);
    std::vector<bool> gpu(kGuest / 16);
    ModelRing ring(1 << 16);
    ring.guest = guest.data();
    std::vector<S::Memo> memos(S::kMemos);
    S::Tally tally;
    u64 reused = 0, stale_reuse = 0, checked_stale = 0, differ = 0, unchecked_stale = 0;
    for (int step = 0; step < 60000; ++step) {
        const u64 address = (rng() % (kGuest / 16 - 64)) * 16 % 2048;
        const u64 size = 16 * (1 + rng() % (step % 3 == 0 ? 8 : 2));
        const u32 roll = rng() % 100;
        if (roll < 6) {
            for (u64 i = 0; i < size; ++i) guest[address + i] = u8(rng());
            for (u64 g = address / 16; g <= (address + size - 1) / 16; ++g) ++version[g];
        } else if (roll < 7) {
            const u64 at = address + rng() % size;
            guest[at] ^= u8(1 + rng() % 255);
            gpu[at / 16] = true;
        }
        bool gpu_written = false;
        for (u64 g = address / 16; g <= (address + size - 1) / 16; ++g) gpu_written = gpu_written || gpu[g];
        u32 v = 0;
        for (u64 g = address / 16; g <= (address + size - 1) / 16; ++g) v += version[g];
        const bool versioned = rng() % 50 != 0;
        S::Memo& memo = memos[S::SlotOf(address, size)];
        const S::Memo before = memo;
        const S::Outcome out = S::Serve(mode, memo, tally, ring, address, size, versioned, v, gpu_written);
        const bool agrees = std::memcmp(ring.Data(out.offset), guest.data() + address, size) == 0;
        if (out.served == S::Served::Reused) {
            ++reused;
            stale_reuse += !agrees;
        }
        if (out.checked) {
            const bool kept_agrees = std::memcmp(ring.Data(before.offset), guest.data() + address, size) == 0;
            checked_stale += !kept_agrees;
            differ += out.differ;
            unchecked_stale += out.differ == kept_agrees;
        }
    }
    if (mode == S::On) {
        Expect(reused > 2000, "the random stream reuses often");
        Expect(stale_reuse == 0, "no reuse ever binds bytes that differ from guest memory");
    }
    if (mode == S::Compare) {
        Expect(reused == 0 && tally.counts.c[S::Checked] > 2000, "compare mode never reuses and checks often");
        Expect(unchecked_stale == 0, "every check reports exactly whether the kept slot differs");
        Expect(differ == checked_stale, "differ counts every stale kept slot");
    }
}

void TestStaleWithoutVersion() {
    std::vector<u8> guest(4096, 0x11);
    ModelRing ring(1 << 12);
    ring.guest = guest.data();
    S::Memo memo;
    S::Tally tally;
    S::Serve(S::Compare, memo, tally, ring, 0, 256, true, 1, false);
    guest[255] = 0x22;
    S::Serve(S::Compare, memo, tally, ring, 0, 256, true, 1, false);
    Expect(tally.counts.c[S::Differ] == 1, "compare mode catches a write the version missed");
}

void TestSlotLifetime() {
    std::vector<u8> guest(1 << 16);
    for (std::size_t i = 0; i < guest.size(); ++i) guest[i] = u8(i);
    ModelRing ring(1 << 12);
    ring.guest = guest.data();
    S::Memo memo;
    S::Tally tally;
    S::Serve(S::On, memo, tally, ring, 0x40, 64, true, 1, false);
    for (u64 a = 0x1000; ring.position < memo.at + ring.capacity / 2 + 1; a += 64) {
        S::Memo other;
        S::Serve(S::On, other, tally, ring, a, 64, true, 1, false);
    }
    const S::Outcome late = S::Serve(S::On, memo, tally, ring, 0x40, 64, true, 1, false);
    Expect(late.served == S::Served::Copied && tally.counts.c[S::Why(S::SlotGone)] == 1,
           "a slot older than half the ring is copied again");
}

void TestCountsAndLines() {
    S::Tally t;
    t.Note({S::Use::Reuse, S::kReasons}, 100);
    t.Note({S::Use::Copy, S::VersionMoved}, 40);
    t.Note({S::Use::CopyAndCheck, S::kReasons}, 10);
    t.NoteCheck(true);
    t.NoteCheck(false);
    Expect(t.counts.c[S::Seen] == 3 && t.counts.c[S::Reused] == 1 && t.counts.c[S::ReusedBytes] == 100 &&
               t.counts.c[S::Copied] == 2 && t.counts.c[S::CopiedBytes] == 50 &&
               t.counts.c[S::Why(S::VersionMoved)] == 1 && t.counts.c[S::Checked] == 2 && t.counts.c[S::Differ] == 1,
           "tally counts each verdict and check once");
    S::Totals totals;
    S::Publish(t, totals);
    S::Counts last;
    const S::Counts w = S::Take(totals, last);
    Expect(w.c[S::Seen] == 3 && w.c[S::Differ] == 1, "published counts reach the window");
    Expect(S::Take(totals, last).c[S::Seen] == 0, "a second window starts from zero");
    char line[1024];
    S::Format(line, sizeof line, S::Compare, w, 1);
    const std::string text(line);
    Expect(text.find("Constant skip (2, copy and compare every reuse)") == 0 && text.find("checked 2, differ 1") != std::string::npos &&
               text.find("version moved 1") != std::string::npos,
           "the log line names the mode, the reasons and the differ count");
    S::Counts none;
    none.c[S::Seen] = 5;
    none.c[S::Why(S::NotVersioned)] = 5;
    const char* why = S::Suspect(S::On, none);
    Expect(why && std::string(why).find("GX version") != std::string::npos, "suspect: no binding carries a version");
    S::Counts all_differ;
    all_differ.c[S::Seen] = 5;
    all_differ.c[S::Checked] = 3;
    all_differ.c[S::Differ] = 3;
    Expect(S::Suspect(S::Compare, all_differ) != nullptr, "suspect: every check differs");
    S::Counts fine = all_differ;
    fine.c[S::Differ] = 0;
    Expect(S::Suspect(S::Compare, fine) == nullptr, "no suspect when checks agree");
    S::Difference d{0x1234, 64, 99, 5, 3, 1, 2};
    S::RecordFirst(totals, d);
    S::Difference second{0x9999, 64, 99, 5, 3, 1, 2};
    S::RecordFirst(totals, second);
    S::Difference got;
    Expect(S::TakeFirst(totals, got) && got.address == 0x1234 && !S::TakeFirst(totals, got),
           "the first difference is kept and shown once");
}

int RunSuite() {
    g_failed = 0;
    TestJudge();
    TestRemembers();
    TestFirstDiffering();
    TestServeSequence();
    TestUnversionedLeavesMemo();
    TestCompareSequence();
    TestOracle(S::On, 1);
    TestOracle(S::On, 2);
    TestOracle(S::Compare, 3);
    TestStaleWithoutVersion();
    TestSlotLifetime();
    TestCountsAndLines();
    return g_failed;
}

#ifndef LANTERN_CONST_SKIP_MUTANTS
struct BenchRing {
    std::vector<u8> bytes;
    u64 capacity, position = 0, last_at = 0;
    const u8* guest = nullptr;
    explicit BenchRing(u64 c) : bytes(c), capacity(c) {}
    bool Live(u64 at) const {
        return at + capacity / 2 >= position;
    }
    void Hold(u64) {
        ++position;
    }
    bool Copy(u64 address, u64 size, u64& offset) {
        u64 at = (position + 63) & ~u64(63);
        if (at % capacity + size > capacity) at += capacity - at % capacity;
        position = at + size;
        last_at = at;
        offset = at % capacity;
        std::memcpy(bytes.data() + offset, guest + address, size);
        return true;
    }
    u64 LastAt() const {
        return last_at;
    }
    const u8* Data(u64 offset) const {
        return bytes.data() + offset;
    }
};

struct Binding {
    u64 address, size;
    u32 version;
};

std::vector<std::vector<Binding>> MakeStream(int frames, int per_frame, int repeat_pct, u64 arena, std::mt19937& rng) {
    std::vector<std::vector<Binding>> stream(frames);
    u64 cursor = 0;
    u32 next_version = 1;
    for (auto& frame : stream) {
        frame.reserve(per_frame);
        for (int i = 0; i < per_frame; ++i) {
            if (!frame.empty() && int(rng() % 100) < repeat_pct) {
                frame.push_back(frame[rng() % frame.size()]);
                continue;
            }
            const u32 r = rng() % 100;
            const u64 size = r < 40 ? 64 + 16 * (rng() % 13) : r < 80 ? 256 + 16 * (rng() % 33) : 768 + 16 * (rng() % 49);
            if (cursor + size > arena) cursor = 0;
            frame.push_back({cursor, size, next_version++});
            cursor = (cursor + size + 255) & ~u64(255);
        }
    }
    return stream;
}

int Bench() {
    constexpr int kFrames = 300, kPerFrame = 6900, kPerDraw = 4, kRepeat = 75;
    constexpr u64 kArena = 160ull << 20;
    std::mt19937 rng(17);
    std::vector<u8> guest(kArena + 4096);
    for (std::size_t i = 0; i < guest.size(); i += 8) std::memset(guest.data() + i, int(rng()), 8);
    const auto stream = MakeStream(kFrames, kPerFrame, kRepeat, kArena, rng);
    u64 all_bytes = 0;
    for (const auto& f : stream)
        for (const Binding& b : f) all_bytes += b.size;
    const double frames = kFrames, draws = double(kFrames) * kPerFrame / kPerDraw;
    std::printf("const-skip bench: %d frames, %d bindings/frame, %d bindings/draw, %d%% repeats in the frame, mean %.0f B\n",
                kFrames, kPerFrame, kPerDraw, kRepeat, double(all_bytes) / (frames * kPerFrame));
    u64 sink = 0;
    for (int pass = 0; pass < 2; ++pass) {
        for (int mode = 0; mode < 3; ++mode) {
            BenchRing ring(32ull << 20);
            ring.guest = guest.data();
            std::vector<S::Memo> memos(S::kMemos);
            S::Tally tally;
            u64 copied = 0;
            const auto start = std::chrono::steady_clock::now();
            for (const auto& f : stream) {
                for (const Binding& b : f) {
                    if (mode == 0) {
                        u64 offset;
                        ring.Copy(b.address, b.size, offset);
                        sink += offset;
                        copied += b.size;
                        continue;
                    }
                    S::Memo& memo = memos[S::SlotOf(b.address, b.size)];
                    const S::Outcome out = S::Serve(mode == 1 ? S::On : S::Compare, memo, tally, ring, b.address, b.size,
                                                    true, b.version, false);
                    sink += out.offset;
                    if (out.served == S::Served::Copied) copied += b.size;
                }
            }
            const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
            if (pass == 1)
                std::printf("const-skip bench: %-26s %.3f us/draw, %.0f us/frame, copied %.1f KiB/frame, reused %.1f%%\n",
                            mode == 0 ? "off (copy every binding)" : mode == 1 ? "1 (skip unchanged)" : "2 (copy and compare)",
                            us / draws, us / frames, double(copied) / (1024.0 * frames),
                            mode == 1 ? 100.0 * double(tally.counts.c[S::Reused]) / double(tally.counts.c[S::Seen]) : 0.0);
        }
    }
    return sink == 0xdeadbeef ? 1 : 0;
}
#endif
}

int main(int argc, char** argv) {
#ifdef LANTERN_CONST_SKIP_MUTANTS
    (void)argc;
    (void)argv;
    int survivors = 0;
    for (int m = 0; m <= S::kMutants; ++m) {
        S::g_mutant = m;
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("const-skip mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m && !found) {
            std::printf("const-skip mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) return 1;
    std::printf("const-skip mutants: all %d caught\n", S::kMutants);
    return 0;
#else
    if (argc > 1 && std::strcmp(argv[1], "--bench") == 0) return Bench();
    if (RunSuite()) {
        std::printf("const-skip: %d checks failed\n", g_failed);
        return 1;
    }
    std::printf("const-skip: all tests passed\n");
    return 0;
#endif
}
