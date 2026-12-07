// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <utility>

#ifdef LANTERN_RANGE_BY_OBJECT_MUTANTS
namespace BbEngine::RangeByObject {
inline int g_mutant = 0;
}
#define LANTERN_RANGE_BY_OBJECT_PICK(n, wrong, right) (::BbEngine::RangeByObject::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_RANGE_BY_OBJECT_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::RangeByObject {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr int kMutants = 21;

enum Mode : u8 { Off, On, Compare };

enum Reason : u8 { NotVersioned, Refused, Unseen, VersionMoved, BuffersMoved, CpuWritten, CopiedWhenBound, kReasons };
inline constexpr const char* kReasonNames[kReasons] = {"not versioned", "memo refused", "first sight", "version moved",
                                                       "buffers moved", "cpu written", "copied when bound now"};

enum class Use : u8 { Fallback, Obtain, Reuse, ObtainAndCheck };

struct Verdict {
    Use use = Use::Fallback;
    Reason why = kReasons;
};

struct Entry {
    u64 key = 0;
    u64 base = 0;
    u64 size = 0;
    u64 structure = 0;
    const void* buffer = nullptr;
    u64 offset = 0;
    bool in_place = false;
};

inline constexpr u32 kSlotBits = 12;
inline constexpr u32 kSlots = 1u << kSlotBits;

inline u32 SlotOf(u64 base, u64 size) {
    const u64 mixed = (base >> 4) ^ (size << 40);
    return u32((mixed * 0x9E3779B97F4A7C15ull) >> (64 - kSlotBits));
}

template <class CpuWrittenQuery>
inline Verdict Judge(Mode mode, const Entry& entry, u64 key, u64 base, u64 size, u64 structure, bool allowed,
                     CpuWrittenQuery&& cpu_written) {
    if (mode == Off) return {Use::Fallback, kReasons};
    if (LANTERN_RANGE_BY_OBJECT_PICK(1, false, key == 0) || size == 0) return {Use::Fallback, NotVersioned};
    if (LANTERN_RANGE_BY_OBJECT_PICK(2, false, !allowed)) return {Use::Fallback, Refused};
    if (entry.buffer == nullptr || entry.base != base || LANTERN_RANGE_BY_OBJECT_PICK(3, false, entry.size != size))
        return {Use::Obtain, Unseen};
    if (LANTERN_RANGE_BY_OBJECT_PICK(4, false, entry.key != key)) return {Use::Obtain, VersionMoved};
    if (LANTERN_RANGE_BY_OBJECT_PICK(5, false, entry.structure != structure)) return {Use::Obtain, BuffersMoved};
    if (LANTERN_RANGE_BY_OBJECT_PICK(18, true, !entry.in_place) && LANTERN_RANGE_BY_OBJECT_PICK(17, false, cpu_written()))
        return {Use::Obtain, CpuWritten};
    if (LANTERN_RANGE_BY_OBJECT_PICK(6, mode == On, mode == Compare)) return {Use::ObtainAndCheck, kReasons};
    return {Use::Reuse, kReasons};
}

struct Check {
    bool buffer = false, offset = false, size = false, upload = false;
};

inline Check Contrast(const Entry& kept, const void* buffer, u64 offset, u64 size, bool uploaded) {
    Check check;
    check.buffer = LANTERN_RANGE_BY_OBJECT_PICK(7, false, kept.buffer != buffer);
    check.offset = LANTERN_RANGE_BY_OBJECT_PICK(8, false, kept.offset != offset);
    check.size = kept.size != size;
    check.upload = LANTERN_RANGE_BY_OBJECT_PICK(9, false, uploaded);
    return check;
}

inline bool Differs(const Check& check) {
    return check.buffer || check.offset || check.size || check.upload;
}

inline void Remember(Entry& entry, u64 key, u64 base, u64 size, u64 structure, const void* buffer, u64 offset,
                     bool persistent, bool in_place) {
    if (LANTERN_RANGE_BY_OBJECT_PICK(10, false, !persistent)) {
        entry = {};
        return;
    }
    entry = {key, base, size, LANTERN_RANGE_BY_OBJECT_PICK(11, structure + 1, structure), buffer, offset, in_place};
}

enum Counter : u8 {
    Seen,
    Reused,
    Obtained,
    Cleared,
    Checked,
    Differ,
    DifferBuffer,
    DifferOffset,
    DifferSize,
    DifferUpload,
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

    void Note(const Verdict& verdict) {
        ++counts.c[Seen];
        if (verdict.why < kReasons) ++counts.c[Why(verdict.why)];
        if (verdict.use == Use::Reuse) ++counts.c[Reused];
        if (verdict.use == Use::Obtain || verdict.use == Use::ObtainAndCheck) ++counts.c[Obtained];
    }
    void NoteCheck(const Check& check) {
        ++counts.c[Checked];
        if (!LANTERN_RANGE_BY_OBJECT_PICK(12, !Differs(check), Differs(check))) return;
        ++counts.c[Differ];
        counts.c[DifferBuffer] += check.buffer;
        counts.c[DifferOffset] += check.offset;
        counts.c[DifferSize] += check.size;
        counts.c[DifferUpload] += check.upload;
    }
    bool Due() {
        return ++unpublished >= kPublishEvery;
    }
};

struct Difference {
    u64 key = 0, base = 0, size = 0;
    const void* kept_buffer = nullptr;
    const void* fresh_buffer = nullptr;
    u64 kept_offset = 0, fresh_offset = 0, kept_size = 0;
    bool uploaded = false;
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

struct Outcome {
    Use use = Use::Fallback;
    const void* buffer = nullptr;
    u64 offset = 0;
    bool checked = false, differ = false;
    Difference difference;
};

template <class Cache>
inline Outcome Resolve(Mode mode, Entry& entry, Tally& tally, Cache& cache, u64 key, u64 base, u64 size) {
    Outcome out;
    if (mode == Off) return out;
    const bool allowed = key != 0 && size != 0 && cache.Allowed();
    const u64 structure = allowed ? cache.Structure() : 0;
    Verdict verdict = Judge(mode, entry, key, base, size, structure, allowed, [&] { return cache.CpuWritten(base, size); });
    if ((verdict.use == Use::Reuse || verdict.use == Use::ObtainAndCheck) &&
        LANTERN_RANGE_BY_OBJECT_PICK(19, false, cache.CopiedWhenBound(base, size))) {
        verdict = {Use::Obtain, CopiedWhenBound};
    }
    if (verdict.use == Use::Reuse && LANTERN_RANGE_BY_OBJECT_PICK(20, true, false)) verdict.use = Use::ObtainAndCheck;
    out.use = verdict.use;
    tally.Note(verdict);
    if (verdict.use == Use::Fallback) return out;
    if (verdict.use == Use::Reuse) {
        if (LANTERN_RANGE_BY_OBJECT_PICK(13, false, true)) cache.NoteBound(base, size);
        out.buffer = entry.buffer;
        out.offset = LANTERN_RANGE_BY_OBJECT_PICK(14, entry.offset + 1, entry.offset);
        return out;
    }
    const u64 uploads = cache.Uploads();
    const std::pair<const void*, u64> fresh = cache.Obtain(base, size);
    const bool uploaded = cache.Uploads() != uploads;
    out.buffer = fresh.first;
    out.offset = fresh.second;
    if (verdict.use == Use::ObtainAndCheck) {
        const Check check = Contrast(entry, fresh.first, fresh.second, size, uploaded);
        out.checked = true;
        out.differ = Differs(check);
        tally.NoteCheck(check);
        if (out.differ) {
            out.difference = {key, base, size, entry.buffer, fresh.first, entry.offset, fresh.second, entry.size, uploaded};
        }
    }
    const bool persistent = cache.Persistent(fresh.first);
    if (!persistent) ++tally.counts.c[Cleared];
    if (LANTERN_RANGE_BY_OBJECT_PICK(15, verdict.use != Use::ObtainAndCheck || !out.differ, true))
        Remember(entry, key, base, size, cache.Structure(), fresh.first, fresh.second, persistent,
                 persistent && cache.InPlace(base, size));
    return out;
}

inline const char* Suspect(Mode mode, const Counts& w) {
    if (mode == Off || w.c[Seen] == 0) return nullptr;
    if (LANTERN_RANGE_BY_OBJECT_PICK(16, false, w.c[Why(NotVersioned)] == w.c[Seen]))
        return "no range carries a GX version (needs GX records with buffer updates hooked)";
    if (mode == On && w.c[Reused] == 0) return "versioned ranges, none reused";
    if (mode == Compare && w.c[Checked] == 0) return "versioned ranges, none checked";
    if (mode == Compare && w.c[Differ] == w.c[Checked]) return "every check differs";
    return nullptr;
}

inline const char* ModeName(Mode mode) {
    return mode == On ? "1, reuse" : mode == Compare ? "2, obtain and compare every reuse" : "0, off";
}

inline int Format(char* out, std::size_t bytes, Mode mode, const Counts& w, double seconds) {
    const double s = seconds > 0.0 ? seconds : 1.0;
    const auto u = [](u64 v) { return static_cast<unsigned long long>(v); };
    int n = std::snprintf(out, bytes,
                          "Ranges by object (LANTERN_RANGE_BY_OBJECT=%s): vertex and index ranges %.0f/s, reused %.0f/s "
                          "(%.1f%%), old path for misses %.0f/s, obtained %.0f/s, %.0f/s not kept (stream copies)",
                          ModeName(mode), double(w.c[Seen]) / s, double(w.c[Reused]) / s,
                          w.c[Seen] ? 100.0 * double(w.c[Reused]) / double(w.c[Seen]) : 0.0,
                          double(w.c[Seen] - LANTERN_RANGE_BY_OBJECT_PICK(21, 0, w.c[Reused])) / s,
                          double(w.c[Obtained]) / s, double(w.c[Cleared]) / s);
    const auto add = [&](const char* format, auto... values) {
        if (n >= 0 && std::size_t(n) < bytes) n += std::snprintf(out + n, bytes - std::size_t(n), format, values...);
    };
    add("%s", "; not reused because:");
    for (int r = 0; r < kReasons; ++r) add(" %s %llu%s", kReasonNames[r], u(w.c[int(WhyFirst) + r]), r + 1 < kReasons ? "," : "");
    add("; checked %llu, differ %llu (buffer %llu, offset %llu, size %llu, upload %llu)", u(w.c[Checked]), u(w.c[Differ]),
        u(w.c[DifferBuffer]), u(w.c[DifferOffset]), u(w.c[DifferSize]), u(w.c[DifferUpload]));
    return n;
}

inline int FormatDifference(char* out, std::size_t bytes, const Difference& d) {
    const auto u = [](u64 v) { return static_cast<unsigned long long>(v); };
    return std::snprintf(out, bytes,
                         "Ranges by object: first difference at %#llx, %llu bytes, key %016llx: kept buffer %p offset "
                         "%#llx size %llu, address path buffer %p offset %#llx%s; LANTERN_RANGE_BY_OBJECT=0 at the next "
                         "start turns the step off",
                         u(d.base), u(d.size), u(d.key), d.kept_buffer, u(d.kept_offset), u(d.kept_size), d.fresh_buffer,
                         u(d.fresh_offset), d.uploaded ? ", and it uploaded guest data" : "");
}

inline Totals g_totals;
inline Mode g_mode = Off;
}
