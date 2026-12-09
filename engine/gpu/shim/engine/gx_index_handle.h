// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <utility>

#include "gx_sealed.h"

#ifdef LANTERN_INDEX_HANDLE_MUTANTS
namespace BbEngine::GxIndexHandle {
inline int g_mutant = 0;
}
#define LANTERN_INDEX_HANDLE_PICK(n, wrong, right) (::BbEngine::GxIndexHandle::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_INDEX_HANDLE_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::GxIndexHandle {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr int kMutants = 19;

enum Mode : u8 { Off, On, Compare };

enum Reason : u8 { Refused, NoSeal, PastEnd, TooLarge, NotPersistent, Unseen, Moved, BuffersMoved, CpuWritten, kReasons };
inline constexpr const char* kReasonNames[kReasons] = {"memo refused", "no live seal", "past the sealed end", "seal over 4 GiB",
                                                       "seal not persistent", "first sight", "seal written or moved",
                                                       "buffers moved", "guest bytes CPU-written"};
enum class Use : u8 { Fallback, Resolve, Reuse };

struct Seal {
    u32 id = 0, generation = 0;
    u64 base = 0, bytes = 0;
};

struct Entry {
    Seal seal;
    u64 structure = 0;
    const void* buffer = nullptr;
    u64 offset = 0;
    u64 hashed_address = 0, hashed_size = 0, guest_hash = 0;
};

inline constexpr u32 kPageShift = 16;
inline constexpr u32 kSlotBits = 10;
inline constexpr u32 kSlots = 1u << kSlotBits;
inline constexpr u32 kSampleEvery = 64;
inline constexpr u64 kLargestSeal = 0xffffffffull;

inline u32 SlotOf(u64 address) {
    return u32(((address >> kPageShift) * 0x9E3779B97F4A7C15ull) >> (64 - kSlotBits));
}

inline u64 OffsetOf(const Entry& entry, u64 address) {
    return entry.offset + LANTERN_INDEX_HANDLE_PICK(1, address - entry.seal.base + 2, address - entry.seal.base);
}

struct Verdict {
    Use use = Use::Fallback;
    Reason why = kReasons;
};

template <class ValidQuery>
inline Verdict Judge(Mode mode, const Entry& entry, u64 address, u64 size, u64 structure, bool allowed, ValidQuery&& valid) {
    if (mode == Off || size == 0) return {Use::Fallback, kReasons};
    if (LANTERN_INDEX_HANDLE_PICK(2, false, !allowed)) return {Use::Fallback, Refused};
    if (entry.buffer == nullptr || LANTERN_INDEX_HANDLE_PICK(3, entry.seal.base > address,
                                                             !GxSealed::Holds(entry.seal.base, entry.seal.bytes, address, size)))
        return {Use::Resolve, Unseen};
    if (LANTERN_INDEX_HANDLE_PICK(4, false, !valid(entry.seal.id, entry.seal.generation))) return {Use::Resolve, Moved};
    if (LANTERN_INDEX_HANDLE_PICK(5, false, entry.structure != structure)) return {Use::Resolve, BuffersMoved};
    return {Use::Reuse, kReasons};
}

struct Check {
    bool buffer = false, offset = false, bytes = false, contents = false, guest = false;
};

inline bool Differs(const Check& check) {
    return check.buffer || check.offset || check.bytes || check.contents || check.guest;
}

inline bool GuestChanged(const Entry& entry, u64 address, u64 size, u64 hash, bool stale, bool uploaded) {
    if (stale || uploaded) return false;
    if (LANTERN_INDEX_HANDLE_PICK(19, false, entry.hashed_address != address || entry.hashed_size != size)) return false;
    return LANTERN_INDEX_HANDLE_PICK(18, false, entry.guest_hash != hash);
}

struct OldPath {
    const void* buffer = nullptr;
    u64 offset = 0;
    bool persistent = false;
    bool uploaded = false;
    bool stale = false;
};

inline Check Contrast(const void* bound, u64 bound_offset, u64 bound_room, u64 size, const OldPath& old_path) {
    Check check;
    check.buffer = LANTERN_INDEX_HANDLE_PICK(6, false, old_path.persistent && old_path.buffer != bound);
    check.offset = LANTERN_INDEX_HANDLE_PICK(7, false, old_path.persistent && old_path.offset != bound_offset);
    check.bytes = LANTERN_INDEX_HANDLE_PICK(8, false, bound_room < size);
    check.contents = LANTERN_INDEX_HANDLE_PICK(9, old_path.uploaded, old_path.stale || old_path.uploaded);
    return check;
}

enum Counter : u8 {
    Ranges,
    Reused,
    Resolved,
    Fallbacks,
    Checked,
    Differ,
    DifferBuffer,
    DifferOffset,
    DifferBytes,
    DifferContents,
    DifferGuest,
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
    u32 reuses = 0;

    bool SampleDue() {
        return ++reuses % kSampleEvery == 0;
    }
    void Note(Use use, Reason why) {
        ++counts.c[Ranges];
        if (why < kReasons) ++counts.c[Why(why)];
        if (use == Use::Reuse) ++counts.c[Reused];
        if (use == Use::Resolve) ++counts.c[Resolved];
        if (use == Use::Fallback) ++counts.c[Fallbacks];
    }
    void NoteCheck(const Check& check) {
        ++counts.c[Checked];
        if (!LANTERN_INDEX_HANDLE_PICK(10, !Differs(check), Differs(check))) return;
        ++counts.c[Differ];
        counts.c[DifferBuffer] += check.buffer;
        counts.c[DifferOffset] += check.offset;
        counts.c[DifferBytes] += check.bytes;
        counts.c[DifferContents] += check.contents;
        counts.c[DifferGuest] += check.guest;
    }
    bool Due() {
        return ++unpublished >= kPublishEvery;
    }
};

struct Difference {
    u64 address = 0, size = 0;
    Seal seal;
    const void* bound = nullptr;
    u64 bound_offset = 0, bound_room = 0;
    OldPath old_path;
    Check check;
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

struct Hashed {
    u64 address = 0, size = 0, prior = 0, now = 0;
};

struct Outcome {
    Use use = Use::Fallback;
    Reason why = kReasons;
    const void* buffer = nullptr;
    u64 offset = 0;
    bool checked = false, differ = false;
    Difference difference;
    Hashed hashed;
};

template <class Cache>
inline Check CheckAgainstOldPath(Cache& cache, Entry& entry, u64 address, u64 size, Outcome& out) {
    OldPath old_path;
    old_path.stale = cache.CpuWritten(address, size);
    const u64 uploads = cache.Uploads();
    const std::pair<const void*, u64> fresh = cache.Obtain(address, size);
    old_path.uploaded = cache.Uploads() != uploads;
    old_path.buffer = fresh.first;
    old_path.offset = fresh.second;
    old_path.persistent = cache.Persistent(fresh.first);
    const u64 room = cache.Room(out.buffer, out.offset);
    Check check = Contrast(out.buffer, out.offset, room, size, old_path);
    const u64 hash = cache.GuestHash(address, size);
    check.guest = GuestChanged(entry, address, size, hash, old_path.stale, old_path.uploaded);
    out.hashed = {entry.hashed_address, entry.hashed_size, entry.guest_hash, hash};
    entry.hashed_address = address;
    entry.hashed_size = size;
    entry.guest_hash = hash;
    out.checked = true;
    out.differ = Differs(check);
    out.difference = {address, size, entry.seal, out.buffer, out.offset, room, old_path, check};
    if (out.differ) {
        out.buffer = fresh.first;
        out.offset = fresh.second;
    }
    return check;
}

template <class Cache>
inline Outcome Resolve(Mode mode, Entry& entry, Tally& tally, Cache& cache, u64 address, u64 size) {
    Outcome out;
    if (mode == Off || size == 0) return out;
    const bool allowed = cache.Allowed();
    const u64 structure = allowed ? cache.Structure() : 0;
    Verdict verdict = Judge(mode, entry, address, size, structure, allowed,
                            [&](u32 id, u32 generation) { return cache.Valid(id, generation); });
    bool check = mode == Compare;
    if (verdict.use != Use::Fallback && LANTERN_INDEX_HANDLE_PICK(17, false, cache.CpuWritten(address, size))) {
        verdict = {Use::Fallback, CpuWritten};
    }
    if (verdict.use == Use::Resolve) {
        Seal seal;
        if (!cache.Find(address, size, seal)) {
            verdict = {Use::Fallback, NoSeal};
        } else if (LANTERN_INDEX_HANDLE_PICK(11, false, !GxSealed::Holds(seal.base, seal.bytes, address, size))) {
            verdict = {Use::Fallback, PastEnd};
        } else if (LANTERN_INDEX_HANDLE_PICK(12, false, seal.bytes > kLargestSeal)) {
            verdict = {Use::Fallback, TooLarge};
        } else {
            const std::pair<const void*, u64> whole = cache.ObtainPersistent(seal.base, seal.bytes);
            if (LANTERN_INDEX_HANDLE_PICK(13, false, !cache.Persistent(whole.first))) {
                verdict = {Use::Fallback, NotPersistent};
            } else {
                entry = {seal, cache.Structure(), whole.first, whole.second, 0, 0, 0};
                check = true;
            }
        }
        if (verdict.use == Use::Fallback) entry = {};
    } else if (verdict.use == Use::Reuse && tally.SampleDue()) {
        check = true;
    }
    out.use = verdict.use;
    out.why = verdict.why;
    tally.Note(verdict.use, verdict.why);
    if (verdict.use == Use::Fallback) return out;
    if (LANTERN_INDEX_HANDLE_PICK(14, false, true)) cache.NoteBound(address, size);
    out.buffer = entry.buffer;
    out.offset = OffsetOf(entry, address);
    if (check) {
        tally.NoteCheck(CheckAgainstOldPath(cache, entry, address, size, out));
        if (LANTERN_INDEX_HANDLE_PICK(15, false, out.differ)) entry = {};
    }
    return out;
}

inline const char* Suspect(Mode mode, const Counts& w) {
    if (mode == Off || w.c[Ranges] == 0) return nullptr;
    if (LANTERN_INDEX_HANDLE_PICK(16, false, w.c[Why(NoSeal)] == w.c[Ranges]))
        return "no index range lies in a live seal (are GX objects on?)";
    if (w.c[Reused] == 0) return "index ranges seen, none bound by handle again";
    if (mode == Compare && w.c[Checked] == 0) return "handles bound, none checked";
    if (w.c[Checked] && w.c[Differ] == w.c[Checked]) return "every check differs";
    return nullptr;
}

inline const char* ModeName(Mode mode) {
    return mode == On ? "1, by handle, first use and 1 in 64 checked" : mode == Compare ? "2, by handle, every use checked" : "0, off";
}

inline int Format(char* out, std::size_t bytes, Mode mode, const Counts& w, u64 refreshed, double seconds) {
    const double s = seconds > 0.0 ? seconds : 1.0;
    const auto u = [](u64 v) { return static_cast<unsigned long long>(v); };
    const u64 bound = w.c[Reused] + w.c[Resolved];
    int n = std::snprintf(out, bytes,
                          "Index by handle (LANTERN_GX_INDEX_HANDLE=%s): index ranges %.0f/s, by handle %.0f/s (%.1f%%; "
                          "%.0f/s reused, %.0f/s resolved), %.0f/s by address",
                          ModeName(mode), double(w.c[Ranges]) / s, double(bound) / s,
                          w.c[Ranges] ? 100.0 * double(bound) / double(w.c[Ranges]) : 0.0, double(w.c[Reused]) / s,
                          double(w.c[Resolved]) / s, double(w.c[Fallbacks]) / s);
    const auto add = [&](const char* format, auto... values) {
        if (n >= 0 && std::size_t(n) < bytes) n += std::snprintf(out + n, bytes - std::size_t(n), format, values...);
    };
    add("%s", "; why:");
    for (int r = 0; r < kReasons; ++r) add(" %s %llu%s", kReasonNames[r], u(w.c[int(WhyFirst) + r]), r + 1 < kReasons ? "," : "");
    add("; seals refreshed by GPU writes or moves so far %llu", u(refreshed));
    add("; checked %llu, differ %llu (buffer %llu, offset %llu, bytes %llu, contents %llu, guest bytes changed unseen %llu)",
        u(w.c[Checked]), u(w.c[Differ]), u(w.c[DifferBuffer]), u(w.c[DifferOffset]), u(w.c[DifferBytes]), u(w.c[DifferContents]),
        u(w.c[DifferGuest]));
    return n;
}

inline int FormatDifference(char* out, std::size_t bytes, Mode mode, const Difference& d) {
    const auto u = [](u64 v) { return static_cast<unsigned long long>(v); };
    return std::snprintf(out, bytes,
                         "Index by handle: first difference at %#llx, %llu bytes, seal %u generation %u [%#llx, +%llu): "
                         "handle %p offset %#llx room %llu; address path %p offset %#llx%s%s%s; differ in%s%s%s%s%s; %s",
                         u(d.address), u(d.size), d.seal.id, d.seal.generation, u(d.seal.base), u(d.seal.bytes), d.bound,
                         u(d.bound_offset), u(d.bound_room), d.old_path.buffer, u(d.old_path.offset),
                         d.old_path.persistent ? "" : " (stream copy)", d.old_path.stale ? ", guest bytes CPU-written since" : "",
                         d.old_path.uploaded ? ", it uploaded guest data" : "", d.check.buffer ? " buffer" : "",
                         d.check.offset ? " offset" : "", d.check.bytes ? " bytes" : "", d.check.contents ? " contents" : "",
                         d.check.guest ? " guest bytes changed with no CPU-write mark" : "",
                         mode == On ? "the step is off for this session; LANTERN_GX_INDEX_HANDLE=0 at the next start keeps it off"
                                    : "the address path is bound for that draw");
}

inline Totals g_totals;
}
