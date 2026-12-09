// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <utility>

#ifdef LANTERN_BUFFER_HANDLES_MUTANTS
namespace BbEngine::GxBufferHandles {
inline int g_mutant = 0;
}
#define LANTERN_BUFFER_HANDLES_PICK(n, wrong, right) (::BbEngine::GxBufferHandles::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_BUFFER_HANDLES_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::GxBufferHandles {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr int kMutants = 18;

enum Mode : u8 { Off, On, Compare };

inline constexpr std::size_t kHolderHandleOffset = 0x14;
inline constexpr u32 kTag = 0xa0000000u;
inline constexpr u32 kTagMask = 0xf0000000u;
inline constexpr u32 kIdBits = 18;
inline constexpr u32 kIdMask = (1u << kIdBits) - 1;
inline constexpr u32 kGenerationBits = 10;
inline constexpr u32 kGenerationMask = (1u << kGenerationBits) - 1;
inline constexpr u32 kIdCapacity = 1u << kIdBits;
static_assert(kIdBits + kGenerationBits <= 28);

inline constexpr u32 Word(u32 id, u32 generation) {
    return kTag | ((generation & kGenerationMask) << kIdBits) | (id & kIdMask);
}

inline bool Ours(u32 word) {
    return (word & kTagMask) == LANTERN_BUFFER_HANDLES_PICK(1, (word & kTagMask), kTag);
}

inline constexpr u64 Record(u32 id, u32 generation) {
    return (u64(generation) << 32) | id;
}
inline constexpr u32 RecordId(u64 record) {
    return u32(record);
}
inline constexpr u32 RecordGeneration(u64 record) {
    return u32(record >> 32);
}

template <class LiveGeneration>
inline u64 Capture(u32 word, LiveGeneration&& live_generation) {
    if (!Ours(word)) return 0;
    const u32 id = word & kIdMask;
    if (!id) return 0;
    u32 generation = 0;
    const bool live = live_generation(id, &generation);
    if (LANTERN_BUFFER_HANDLES_PICK(2, false, !live)) return 0;
    const u32 carried = (word >> kIdBits) & kGenerationMask;
    if (LANTERN_BUFFER_HANDLES_PICK(3, false, (generation & kGenerationMask) != carried)) return 0;
    return Record(id, generation);
}

inline bool Holds(u64 base, u64 bytes, u64 address, u64 size) {
    return address >= base && address - base < bytes &&
           LANTERN_BUFFER_HANDLES_PICK(4, true, size <= LANTERN_BUFFER_HANDLES_PICK(5, bytes, bytes - (address - base)));
}

enum Reason : u8 { NoHandle, Refused, Retired, PastEnd, TooLarge, NotPersistent, Unseen, BuffersMoved, BytesChanged, kReasons };
inline constexpr const char* kReasonNames[kReasons] = {"no handle in the record", "memo refused", "seal retired since the call",
                                                       "range past the seal",     "seal over 4 GiB", "not persistent",
                                                       "first sight",             "buffers moved",  "bytes changed under a live seal"};
enum class Use : u8 { Fallback, Resolve, Reuse };

inline constexpr u64 kLargestSeal = 0xffffffffull;
inline constexpr u32 kSampleEvery = 64;

struct Entry {
    u32 generation = 0;
    bool checked = false;
    u64 base = 0, bytes = 0, structure = 0;
    const void* buffer = nullptr;
    u64 offset = 0;
    u64 hash = 0;
};

class Table {
public:
    static constexpr u32 kChunkBits = 12;
    static constexpr u32 kChunks = kIdCapacity >> kChunkBits;

    Entry* At(u32 id) {
        if (id >= kIdCapacity) return nullptr;
        auto& chunk = chunks_[id >> kChunkBits];
        if (!chunk) chunk = std::make_unique<Entry[]>(std::size_t(1) << kChunkBits);
        return &chunk[id & ((1u << kChunkBits) - 1)];
    }

private:
    std::array<std::unique_ptr<Entry[]>, kChunks> chunks_{};
};

enum Counter : u8 {
    Binds,
    VertexBinds,
    IndexBinds,
    Reused,
    Resolved,
    Fallbacks,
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
    u32 reuses = 0;

    bool SampleDue() {
        return ++reuses % LANTERN_BUFFER_HANDLES_PICK(18, kSampleEvery * 4, kSampleEvery) == 0;
    }
    void Note(bool vertex, Use use, Reason why) {
        ++counts.c[Binds];
        ++counts.c[LANTERN_BUFFER_HANDLES_PICK(17, vertex, !vertex) ? IndexBinds : VertexBinds];
        if (why < kReasons) ++counts.c[Why(why)];
        if (use == Use::Reuse) ++counts.c[Reused];
        if (use == Use::Resolve) ++counts.c[Resolved];
        if (use == Use::Fallback) ++counts.c[Fallbacks];
    }
    bool Due() {
        return ++unpublished >= kPublishEvery;
    }
};

struct Difference {
    u32 id = 0, generation = 0;
    u64 address = 0, size = 0;
    u64 base = 0, bytes = 0;
    u64 hash_then = 0, hash_now = 0;
    bool vertex = false;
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
    Reason why = kReasons;
    const void* buffer = nullptr;
    u64 offset = 0;
    bool checked = false, differ = false;
    Difference difference;
};

template <class Cache>
inline bool Fill(Entry& entry, Cache& cache, u32 id, u32 generation, u64 structure, bool fresh, Reason& why) {
    u64 base = 0, bytes = 0;
    if (!cache.Describe(id, generation, base, bytes)) {
        why = Retired;
        return false;
    }
    if (LANTERN_BUFFER_HANDLES_PICK(6, false, bytes > kLargestSeal)) {
        why = TooLarge;
        return false;
    }
    const std::pair<const void*, u64> whole = cache.ObtainPersistent(base, bytes);
    if (LANTERN_BUFFER_HANDLES_PICK(7, false, !cache.Persistent(whole.first))) {
        why = NotPersistent;
        return false;
    }
    const u64 hash = fresh ? LANTERN_BUFFER_HANDLES_PICK(16, entry.hash, cache.Hash(base, bytes)) : entry.hash;
    const bool checked = fresh ? false : entry.checked;
    entry = {generation, checked, base, bytes, structure, whole.first, whole.second, hash};
    return true;
}

template <class Cache>
inline Outcome Resolve(Mode mode, Table& table, Tally& tally, Cache& cache, bool vertex, u64 record, u64 address, u64 size) {
    Outcome out;
    if (mode == Off || size == 0) return out;
    const u32 id = RecordId(record), generation = RecordGeneration(record);
    Entry* entry = record ? table.At(id) : nullptr;
    const auto fall = [&](Reason why) {
        out.use = Use::Fallback;
        out.why = why;
        tally.Note(vertex, out.use, why);
        return out;
    };
    if (!entry) return fall(NoHandle);
    if (LANTERN_BUFFER_HANDLES_PICK(8, false, !cache.Allowed())) return fall(Refused);
    if (LANTERN_BUFFER_HANDLES_PICK(9, false, !cache.Valid(id, generation))) {
        if (entry->generation == generation) *entry = {};
        return fall(Retired);
    }
    const u64 structure = cache.Structure();
    const bool fresh = entry->buffer == nullptr || LANTERN_BUFFER_HANDLES_PICK(10, false, entry->generation != generation);
    const bool moved = !fresh && LANTERN_BUFFER_HANDLES_PICK(11, false, entry->structure != structure);
    bool check = false;
    if (fresh || moved) {
        Reason why = kReasons;
        if (!Fill(*entry, cache, id, generation, structure, fresh, why)) {
            *entry = {};
            return fall(why);
        }
        out.use = Use::Resolve;
        out.why = fresh ? Unseen : BuffersMoved;
        check = mode == Compare && !fresh;
    } else {
        out.use = Use::Reuse;
        check = LANTERN_BUFFER_HANDLES_PICK(12, false, mode == Compare) || !entry->checked || tally.SampleDue();
    }
    if (!Holds(entry->base, entry->bytes, address, size)) return fall(PastEnd);
    out.buffer = entry->buffer;
    out.offset = entry->offset + LANTERN_BUFFER_HANDLES_PICK(13, address - entry->base + 4, address - entry->base);
    if (check) {
        entry->checked = true;
        const u64 now = cache.Hash(entry->base, entry->bytes);
        out.checked = true;
        ++tally.counts.c[Checked];
        out.differ = LANTERN_BUFFER_HANDLES_PICK(14, false, now != entry->hash);
        if (out.differ) {
            ++tally.counts.c[Differ];
            out.difference = {id, generation, address, size, entry->base, entry->bytes, entry->hash, now, vertex};
            *entry = {};
            return fall(BytesChanged);
        }
    }
    tally.Note(vertex, out.use, out.why);
    return out;
}

inline const char* Suspect(Mode mode, const Counts& w) {
    if (mode == Off || w.c[Binds] == 0) return nullptr;
    if (LANTERN_BUFFER_HANDLES_PICK(15, false, w.c[Why(NoHandle)] == w.c[Binds]))
        return "no bind carried a handle (are GX records on?)";
    if (w.c[Reused] == 0) return "handles seen, none bound again";
    if (mode == Compare && w.c[Checked] == 0) return "handles bound, none checked";
    if (w.c[Checked] && w.c[Differ] == w.c[Checked]) return "every check differs";
    return nullptr;
}

inline const char* ModeName(Mode mode) {
    return mode == On ? "1, by handle, first reuse and 1 in 64 hashed" : mode == Compare ? "2, by handle, every reuse hashed" : "0, off";
}

inline int Format(char* out, std::size_t bytes, Mode mode, const Counts& w, double seconds) {
    const double s = seconds > 0.0 ? seconds : 1.0;
    const auto u = [](u64 v) { return static_cast<unsigned long long>(v); };
    const u64 bound = w.c[Reused] + w.c[Resolved];
    int n = std::snprintf(out, bytes,
                          "Buffers by handle (LANTERN_GX_BUFFER_HANDLES=%s): binds %.0f/s (vertex %.0f/s, index %.0f/s), by handle "
                          "%.0f/s (%.1f%%; %.0f/s reused, %.0f/s resolved), %.0f/s by address",
                          ModeName(mode), double(w.c[Binds]) / s, double(w.c[VertexBinds]) / s, double(w.c[IndexBinds]) / s,
                          double(bound) / s, w.c[Binds] ? 100.0 * double(bound) / double(w.c[Binds]) : 0.0, double(w.c[Reused]) / s,
                          double(w.c[Resolved]) / s, double(w.c[Fallbacks]) / s);
    const auto add = [&](const char* format, auto... values) {
        if (n >= 0 && std::size_t(n) < bytes) n += std::snprintf(out + n, bytes - std::size_t(n), format, values...);
    };
    add("%s", "; why:");
    for (int r = 0; r < kReasons; ++r) add(" %s %llu%s", kReasonNames[r], u(w.c[int(WhyFirst) + r]), r + 1 < kReasons ? "," : "");
    add("; hashed %llu, differ %llu", u(w.c[Checked]), u(w.c[Differ]));
    return n;
}

inline int FormatDifference(char* out, std::size_t bytes, Mode mode, const Difference& d) {
    const auto u = [](u64 v) { return static_cast<unsigned long long>(v); };
    return std::snprintf(out, bytes,
                         "Buffers by handle: first difference, %s range %#llx +%llu in seal %u generation %u [%#llx, +%llu): bytes "
                         "hashed %016llx at first sight, %016llx now; %s",
                         d.vertex ? "vertex" : "index", u(d.address), u(d.size), d.id, d.generation, u(d.base), u(d.bytes),
                         u(d.hash_then), u(d.hash_now),
                         mode == On ? "the step is off for this session; LANTERN_GX_BUFFER_HANDLES=0 at the next start keeps it off"
                                    : "the address path is bound for that draw");
}

inline Totals g_totals;
}
