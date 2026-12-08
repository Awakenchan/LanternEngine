// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#ifdef LANTERN_CONST_SKIP_MUTANTS
namespace BbEngine::ConstSkip {
inline int g_mutant = 0;
}
#define LANTERN_CONST_SKIP_PICK(n, wrong, right) (::BbEngine::ConstSkip::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_CONST_SKIP_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::ConstSkip {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr int kMutants = 17;

enum Mode : u8 { Off, On, Compare };

enum Reason : u8 { NotVersioned, GpuWritten, Unseen, VersionMoved, SlotGone, kReasons };
inline constexpr const char* kReasonNames[kReasons] = {"not versioned", "GPU-written", "first sight", "version moved",
                                                       "ring slot gone"};

enum class Use : u8 { Copy, Reuse, CopyAndCheck };

struct Verdict {
    Use use = Use::Copy;
    Reason why = kReasons;
};

struct Memo {
    u64 address = 0;
    u32 size = 0;
    u32 version = 0;
    u64 at = 0;
    u64 offset = 0;
};

inline constexpr u32 kMemoBits = 12;
inline constexpr u32 kMemos = 1u << kMemoBits;

inline u32 SlotOf(u64 address, u64 size) {
    const u64 key = (address >> 4) ^ (size << 40);
    return u32((key * 0x9E3779B97F4A7C15ull) >> (64 - kMemoBits));
}

inline Verdict Judge(Mode mode, const Memo& memo, u64 address, u64 size, bool versioned, u32 version, bool gpu_written,
                     bool slot_live) {
    if (!versioned) return {Use::Copy, NotVersioned};
    if (LANTERN_CONST_SKIP_PICK(1, false, gpu_written)) return {Use::Copy, GpuWritten};
    if (memo.address != address || LANTERN_CONST_SKIP_PICK(2, false, memo.size != size)) return {Use::Copy, Unseen};
    if (LANTERN_CONST_SKIP_PICK(3, false, memo.version != version)) return {Use::Copy, VersionMoved};
    if (LANTERN_CONST_SKIP_PICK(4, false, !slot_live)) return {Use::Copy, SlotGone};
    if (LANTERN_CONST_SKIP_PICK(5, mode == Compare, mode == On)) return {Use::Reuse, kReasons};
    if (LANTERN_CONST_SKIP_PICK(6, mode == On, mode == Compare)) return {Use::CopyAndCheck, kReasons};
    return {Use::Copy, kReasons};
}

inline bool Remembers(const Verdict& verdict, bool differ) {
    if (verdict.use == Use::Reuse) return false;
    if (verdict.use == Use::CopyAndCheck) return LANTERN_CONST_SKIP_PICK(7, false, differ);
    return LANTERN_CONST_SKIP_PICK(8, true, verdict.why != NotVersioned && verdict.why != GpuWritten && verdict.why != kReasons);
}

inline void Remember(Memo& memo, u64 address, u64 size, u32 version, u64 at, u64 offset) {
    memo.address = address;
    memo.size = static_cast<u32>(size);
    memo.version = LANTERN_CONST_SKIP_PICK(9, version + 1, version);
    memo.at = at;
    memo.offset = offset;
}

enum Counter : u8 {
    Seen,
    Reused,
    ReusedBytes,
    Copied,
    CopiedBytes,
    Checked,
    Differ,
    WhyFirst,
    kCounters = WhyFirst + kReasons
};

inline constexpr int Why(Reason why) {
    return int(WhyFirst) + int(why);
}

inline constexpr u32 kPublishEvery = 256;

struct Counts {
    u64 c[kCounters]{};
};

struct Tally {
    Counts counts;
    u32 unpublished = 0;

    void Note(const Verdict& verdict, u64 size) {
        ++counts.c[Seen];
        if (verdict.use == Use::Reuse) {
            ++counts.c[Reused];
            counts.c[ReusedBytes] += LANTERN_CONST_SKIP_PICK(11, 0, size);
            return;
        }
        ++counts.c[Copied];
        counts.c[CopiedBytes] += size;
        if (verdict.use == Use::Copy && verdict.why < kReasons) ++counts.c[Why(verdict.why)];
    }
    void NoteCheck(bool differ) {
        ++counts.c[Checked];
        if (LANTERN_CONST_SKIP_PICK(12, !differ, differ)) ++counts.c[Differ];
    }
    bool Due() {
        return ++unpublished >= kPublishEvery;
    }
};

struct Difference {
    u64 address = 0, size = 0, slot = 0, byte = 0;
    u32 version = 0;
    u8 fresh_byte = 0, kept_byte = 0;
};

struct Totals {
    std::atomic<u64> counts[kCounters]{};
    std::atomic<bool> difference_taken{false}, difference_ready{false}, difference_shown{false};
    Difference first;
};

inline void Publish(Tally& tally, Totals& totals) {
    for (int c = 0; c < kCounters; ++c) totals.counts[c].store(tally.counts.c[c], std::memory_order_relaxed);
    tally.unpublished = 0;
}

inline Counts Take(Totals& totals, Counts& last) {
    Counts now, delta;
    for (int c = 0; c < kCounters; ++c) {
        now.c[c] = totals.counts[c].load(std::memory_order_relaxed);
        delta.c[c] = now.c[c] - last.c[c];
    }
    last = now;
    return delta;
}

inline void RecordFirst(Totals& totals, const Difference& difference) {
    if (totals.difference_taken.exchange(true, std::memory_order_relaxed)) return;
    totals.first = difference;
    totals.difference_ready.store(true, std::memory_order_release);
}

inline bool TakeFirst(Totals& totals, Difference& out) {
    if (!totals.difference_ready.load(std::memory_order_acquire)) return false;
    if (totals.difference_shown.exchange(true, std::memory_order_relaxed)) return false;
    out = totals.first;
    return true;
}

inline u64 FirstDiffering(const u8* a, const u8* b, u64 size) {
    if (std::memcmp(a, b, size) == 0) return size;
    u64 at = 0;
    while (a[at] == b[at]) ++at;
    return LANTERN_CONST_SKIP_PICK(10, size, at);
}


enum class Served : u8 { Full, Copied, Reused };

struct Outcome {
    Served served = Served::Full;
    u64 offset = 0;
    bool checked = false, differ = false;
    Difference difference;
};

template <class Ring>
inline Outcome Serve(Mode mode, Memo& memo, Tally& tally, Ring& ring, u64 address, u64 size, bool versioned, u32 version,
                     bool gpu_written) {
    const bool slot_live = LANTERN_CONST_SKIP_PICK(17, true, versioned && !gpu_written) && memo.address == address &&
                           ring.Live(memo.at);
    const Verdict verdict = Judge(mode, memo, address, size, versioned, version, gpu_written, slot_live);
    Outcome out;
    if (verdict.use == Use::Reuse) {
        if (LANTERN_CONST_SKIP_PICK(15, false, true)) ring.Hold(memo.at);
        tally.Note(verdict, size);
        out.served = Served::Reused;
        out.offset = memo.offset;
        return out;
    }
    if (!ring.Copy(address, size, out.offset)) return out;
    out.served = Served::Copied;
    tally.Note(verdict, size);
    if (verdict.use == Use::CopyAndCheck) {
        const u8* fresh = ring.Data(out.offset);
        const u8* kept = LANTERN_CONST_SKIP_PICK(16, fresh, ring.Data(memo.offset));
        const u64 byte = FirstDiffering(fresh, kept, size);
        out.checked = true;
        out.differ = byte != size;
        tally.NoteCheck(out.differ);
        if (out.differ) out.difference = {address, size, memo.at, byte, version, fresh[byte], kept[byte]};
    }
    if (Remembers(verdict, out.differ)) Remember(memo, address, size, version, ring.LastAt(), out.offset);
    return out;
}

inline const char* Suspect(Mode mode, const Counts& w) {
    if (mode == Off || w.c[Seen] == 0) return nullptr;
    if (LANTERN_CONST_SKIP_PICK(13, false, w.c[Why(NotVersioned)] == w.c[Seen]))
        return "no binding carries a GX version (LANTERN_GX_RECORDS=2 or 3 gives them)";
    if (mode == On && w.c[Reused] == 0) return "versioned bindings, none reused";
    if (mode == Compare && w.c[Checked] == 0) return "versioned bindings, none checked";
    if (mode == Compare && LANTERN_CONST_SKIP_PICK(14, false, w.c[Differ] == w.c[Checked]))
        return "every check differs";
    return nullptr;
}

inline const char* ModeName(Mode mode) {
    return mode == On ? "1, reuse" : mode == Compare ? "2, copy and compare every reuse" : "0, off";
}

inline int Format(char* out, std::size_t bytes, Mode mode, const Counts& w, std::uint64_t frames) {
    const double f = frames ? double(frames) : 1.0;
    const auto u = [](u64 v) { return static_cast<unsigned long long>(v); };
    int n = std::snprintf(out, bytes,
                          "Constant skip (%s): bindings %.0f/frame, reused %.0f/frame (%.1f%%), copied %.0f/frame, "
                          "%.1f KiB/frame copied, %.1f KiB/frame not copied",
                          ModeName(mode), double(w.c[Seen]) / f, double(w.c[Reused]) / f,
                          w.c[Seen] ? 100.0 * double(w.c[Reused]) / double(w.c[Seen]) : 0.0, double(w.c[Copied]) / f,
                          double(w.c[CopiedBytes]) / (1024.0 * f), double(w.c[ReusedBytes]) / (1024.0 * f));
    const auto add = [&](const char* format, auto... values) {
        if (n >= 0 && std::size_t(n) < bytes) n += std::snprintf(out + n, bytes - std::size_t(n), format, values...);
    };
    add("%s", "; copied because:");
    for (int r = 0; r < kReasons; ++r) add(" %s %llu%s", kReasonNames[r], u(w.c[int(WhyFirst) + r]), r + 1 < kReasons ? "," : "");
    if (mode == Compare) add("; checked %llu, differ %llu", u(w.c[Checked]), u(w.c[Differ]));
    return n;
}

inline int FormatDifference(char* out, std::size_t bytes, const Difference& d) {
    return std::snprintf(out, bytes,
                         "Constant skip: first difference at %#llx, %llu bytes, GX version %u, kept ring position %llu: "
                         "byte %llu fresh %#x kept %#x; LANTERN_CONST_SKIP=0 at the next start turns the step off",
                         static_cast<unsigned long long>(d.address), static_cast<unsigned long long>(d.size), d.version,
                         static_cast<unsigned long long>(d.slot), static_cast<unsigned long long>(d.byte),
                         unsigned(d.fresh_byte), unsigned(d.kept_byte));
}

inline Totals g_totals;
inline Mode g_mode = Off;
}
