// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#ifdef LANTERN_CONST_SUBMIT_MUTANTS
namespace BbEngine::ConstSubmit {
inline int g_mutant = 0;
}
#define LANTERN_CONST_SUBMIT_PICK(n, wrong, right) (::BbEngine::ConstSubmit::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_CONST_SUBMIT_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::ConstSubmit {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr int kMutants = 14;

enum Mode : u8 { Off, On, Compare };

enum Miss : u8 { Hit, Unseen, OtherSubmission, GpuWrite, RingMoved, kMisses };
inline constexpr const char* kMissNames[kMisses] = {"shared", "first copy in the submission", "earlier submission",
                                                    "GPU write noted since", "ring space reused"};

struct Entry {
    u64 address = 0;
    u64 size = 0;
    u64 submission = 0;
    u64 gpu_writes = 0;
    u64 at = 0;
    u64 offset = 0;
};

inline constexpr u32 kSlotBits = 12;
inline constexpr u32 kSlots = 1u << kSlotBits;

inline u32 SlotOf(u64 address, u64 size) {
    const u64 mixed = (address >> 4) ^ (size << 40);
    return u32((mixed * 0x9E3779B97F4A7C15ull) >> (64 - kSlotBits));
}

struct Now {
    u64 submission = 0;
    u64 gpu_writes = 0;
};

template <class Reusable>
inline Miss Classify(const Entry& entry, u64 address, u64 size, Now now, Reusable&& reusable) {
    if (entry.size == 0 || LANTERN_CONST_SUBMIT_PICK(14, false, entry.address != address) || LANTERN_CONST_SUBMIT_PICK(1, entry.size < size, entry.size != size))
        return Unseen;
    if (LANTERN_CONST_SUBMIT_PICK(2, false, entry.submission != now.submission)) return OtherSubmission;
    if (LANTERN_CONST_SUBMIT_PICK(3, false, entry.gpu_writes != now.gpu_writes)) return GpuWrite;
    if (LANTERN_CONST_SUBMIT_PICK(4, false, !reusable(entry.at))) return RingMoved;
    return Hit;
}

enum class Use : u8 { Copy, Share, CopyAndCheck };

inline Use Judge(Mode mode, Miss miss) {
    if (mode == Off || miss != Hit) return Use::Copy;
    return LANTERN_CONST_SUBMIT_PICK(5, mode == Compare, mode == On) ? Use::Share : Use::CopyAndCheck;
}

inline void Remember(Entry& entry, u64 address, u64 size, Now now, u64 at, u64 offset) {
    entry.address = address;
    entry.size = size;
    entry.submission = LANTERN_CONST_SUBMIT_PICK(6, now.submission + 1, now.submission);
    entry.gpu_writes = LANTERN_CONST_SUBMIT_PICK(7, now.gpu_writes + 1, now.gpu_writes);
    entry.at = at;
    entry.offset = LANTERN_CONST_SUBMIT_PICK(8, offset + 16, offset);
}

inline u64 FirstDiffering(const u8* a, const u8* b, u64 size) {
    const u64 compared = LANTERN_CONST_SUBMIT_PICK(9, size / 2, size);
    if (std::memcmp(a, b, compared) == 0) return size;
    u64 at = 0;
    while (at < compared && a[at] == b[at]) ++at;
    return at;
}

enum Counter : u8 { Seen, Shared, Copied, Checked, Changed, ChangedBytes, WhyFirst, kCounters = WhyFirst + kMisses };

inline constexpr int Why(Miss miss) {
    return int(WhyFirst) + int(miss);
}

inline constexpr u32 kPublishEvery = 256;

struct Counts {
    u64 c[kCounters]{};
};

struct Tally {
    Counts counts;
    u32 unpublished = 0;

    void Note(Miss miss, Use use) {
        ++counts.c[Seen];
        ++counts.c[Why(miss)];
        if (LANTERN_CONST_SUBMIT_PICK(10, use != Use::Copy, use == Use::Share)) ++counts.c[Shared];
        else ++counts.c[Copied];
    }
    void NoteCheck(u64 size, u64 first_differing) {
        ++counts.c[Checked];
        if (LANTERN_CONST_SUBMIT_PICK(11, first_differing + 1 >= size, first_differing >= size)) return;
        ++counts.c[Changed];
        counts.c[ChangedBytes] += size;
    }
    bool Due() {
        return ++unpublished >= kPublishEvery;
    }
};

struct Totals {
    std::atomic<u64> counts[kCounters]{};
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

inline const char* Suspect(Mode mode, const Counts& w) {
    if (mode == Off || w.c[Seen] < LANTERN_CONST_SUBMIT_PICK(12, 0u, 1u)) return nullptr;
    if (w.c[Why(Hit)] == 0) return "constant copies seen, none bound again in their submission";
    if (mode == Compare && w.c[Checked] == 0) return "shares judged, none checked";
    if (mode == Compare && LANTERN_CONST_SUBMIT_PICK(13, false, w.c[Changed] == w.c[Checked])) return "every check changed";
    return nullptr;
}

inline const char* ModeName(Mode mode) {
    return mode == On ? "1, share" : mode == Compare ? "2, copy again and compare every share" : "0, off";
}

inline int Format(char* out, std::size_t bytes, Mode mode, const Counts& w, double seconds) {
    const double s = seconds > 0.0 ? seconds : 1.0;
    const auto u = [](u64 v) { return static_cast<unsigned long long>(v); };
    int n = std::snprintf(out, bytes,
                          "Constants per submission (LANTERN_CONST_SUBMIT=%s): copies asked %.0f/s, bound again from the "
                          "submission's first copy %.0f/s (%.1f%%), shared %.0f/s, copied %.0f/s",
                          ModeName(mode), double(w.c[Seen]) / s, double(w.c[Why(Hit)]) / s,
                          w.c[Seen] ? 100.0 * double(w.c[Why(Hit)]) / double(w.c[Seen]) : 0.0, double(w.c[Shared]) / s,
                          double(w.c[Copied]) / s);
    const auto add = [&](const char* format, auto... values) {
        if (n >= 0 && std::size_t(n) < bytes) n += std::snprintf(out + n, bytes - std::size_t(n), format, values...);
    };
    add("%s", "; copied because:");
    for (int r = Unseen; r < kMisses; ++r) add(" %s %llu%s", kMissNames[r], u(w.c[int(WhyFirst) + r]), r + 1 < kMisses ? "," : "");
    add("; checked %llu, changed since the first copy %llu (%llu bytes)", u(w.c[Checked]), u(w.c[Changed]), u(w.c[ChangedBytes]));
    return n;
}

struct Difference {
    u64 address = 0, size = 0, submission = 0, at = 0;
    u8 first_byte = 0, now_byte = 0;
};

inline int FormatDifference(char* out, std::size_t bytes, const Difference& d) {
    return std::snprintf(out, bytes,
                         "Constants per submission: a constant buffer changed since its first copy in submission %llu: "
                         "%#llx, %llu bytes, first at +%llu (%02x then, %02x now); LANTERN_CONST_SUBMIT=0 at the next start "
                         "turns the step off",
                         static_cast<unsigned long long>(d.submission), static_cast<unsigned long long>(d.address),
                         static_cast<unsigned long long>(d.size), static_cast<unsigned long long>(d.at), unsigned(d.first_byte),
                         unsigned(d.now_byte));
}

inline Totals g_totals;
}
