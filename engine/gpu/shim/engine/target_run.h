// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <type_traits>

#ifdef LANTERN_TARGET_RUN_MUTANTS
namespace BbEngine::TargetRun {
inline int g_mutant = 0;
}
#define LANTERN_TARGET_RUN_PICK(n, wrong, right) (::BbEngine::TargetRun::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_TARGET_RUN_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::TargetRun {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr int kMutants = 16;

enum Mode : u8 { Off, On, Compare };

inline constexpr u32 kColorSlots = 8;
inline constexpr u32 kSlots = kColorSlots + 1;
inline constexpr u32 kDepthSlot = kColorSlots;
inline constexpr u32 kMaxParts = 8;
inline constexpr u32 kMaxBytes = 1024;
inline constexpr u32 kPublishEvery = 256;

struct Header {
    u32 mrt_mask = 0;
    u32 color_control = 0;
    u32 target_mask = 0;
    u32 depth_control = 0;
    u32 depth_used = 0;
    u32 extents[kSlots] = {};
};
static_assert(std::has_unique_object_representations_v<Header>);

struct Part {
    const void* data = nullptr;
    u32 bytes = 0;
};

enum Miss : u8 { Hit, First, Rebound, Generation, Inputs, MemoOff, TooLarge, kMisses };
inline constexpr const char* kMissNames[kMisses] = {"shared",           "first use",   "targets rebound",
                                                    "registry changed", "other inputs", "binding memo off",
                                                    "inputs too large"};

struct Saved {
    bool valid = false;
    Miss dropped = First;
    u64 generation = 0;
    u32 parts = 0;
    std::array<u32, kMaxParts> sizes{};
    std::array<u8, kMaxBytes> bytes{};
};

inline Miss Classify(const Saved& saved, std::span<const Part> parts, u64 generation, bool memo_on) {
    if (LANTERN_TARGET_RUN_PICK(1, false, !memo_on)) return MemoOff;
    if (LANTERN_TARGET_RUN_PICK(2, false, !saved.valid)) return saved.dropped;
    if (LANTERN_TARGET_RUN_PICK(3, false, saved.generation != generation)) return Generation;
    if (parts.size() != saved.parts) return Inputs;
    u32 at = 0;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const u32 bytes = parts[i].bytes;
        if (bytes != saved.sizes[i]) return Inputs;
        const u32 compared = LANTERN_TARGET_RUN_PICK(4, bytes / 2, bytes);
        if (std::memcmp(saved.bytes.data() + at, parts[i].data, compared) != 0) return Inputs;
        at += bytes;
    }
    return Hit;
}

inline void Drop(Saved& saved, Miss why) {
    if (LANTERN_TARGET_RUN_PICK(5, true, false)) return;
    saved.valid = false;
    saved.dropped = why;
}

inline bool Remember(Saved& saved, std::span<const Part> parts, u64 generation) {
    u32 total = 0;
    for (const Part& part : parts) total += part.bytes;
    if (parts.size() > kMaxParts || total > kMaxBytes) {
        Drop(saved, TooLarge);
        return false;
    }
    u32 at = 0;
    const std::size_t copied = LANTERN_TARGET_RUN_PICK(16, (parts.empty() ? 0 : parts.size() - 1), parts.size());
    for (std::size_t i = 0; i < parts.size(); ++i) {
        saved.sizes[i] = parts[i].bytes;
        if (i < copied) std::memcpy(saved.bytes.data() + at, parts[i].data, parts[i].bytes);
        at += parts[i].bytes;
    }
    saved.parts = u32(parts.size());
    saved.generation = generation;
    saved.valid = true;
    return true;
}

inline void Settle(Saved& saved, std::span<const Part> parts, bool memo_on, u64 generation_before, u64 generation_after) {
    if (LANTERN_TARGET_RUN_PICK(6, false, !memo_on)) {
        Drop(saved, MemoOff);
        return;
    }
    if (LANTERN_TARGET_RUN_PICK(7, false, generation_before != generation_after)) {
        Drop(saved, Generation);
        return;
    }
    Remember(saved, parts, generation_after);
}

enum class Use : u8 { Lookup, Share, LookupAndCheck };

inline Use Judge(Mode mode, Miss miss) {
    if (mode == Off || miss != Hit) return Use::Lookup;
    return LANTERN_TARGET_RUN_PICK(8, mode == Compare, mode == On) ? Use::Share : Use::LookupAndCheck;
}

struct Slot {
    bool present = false;
    u64 uid = 0;
    u32 format = 0;
    u32 width = 0, height = 0, depth = 0;
    u32 base_level = 0, levels = 0, base_layer = 0, layers = 0;
};

struct Answer {
    std::array<Slot, kSlots> slots{};
};

enum Field : u8 { FieldPresence = 1, FieldIdentity = 2, FieldFormat = 4, FieldExtent = 8, FieldView = 16 };

struct Contrast {
    u32 slots = 0;
    std::array<u8, kSlots> fields{};
};

inline u8 SlotFields(const Slot& a, const Slot& b) {
    if (a.present != b.present) return FieldPresence;
    if (!a.present) return 0;
    u8 fields = 0;
    if (LANTERN_TARGET_RUN_PICK(9, false, a.uid != b.uid)) fields |= FieldIdentity;
    if (LANTERN_TARGET_RUN_PICK(10, false, a.format != b.format)) fields |= FieldFormat;
    if (LANTERN_TARGET_RUN_PICK(11, a.width != b.width, a.width != b.width || a.height != b.height || a.depth != b.depth))
        fields |= FieldExtent;
    if (a.base_level != b.base_level || a.levels != b.levels || LANTERN_TARGET_RUN_PICK(12, false, a.base_layer != b.base_layer) ||
        a.layers != b.layers)
        fields |= FieldView;
    return fields;
}

inline Contrast Differences(const Answer& shared, const Answer& fresh, u32 colors) {
    Contrast out;
    for (u32 s = 0; s < kSlots; ++s) {
        if (s < kDepthSlot && s >= LANTERN_TARGET_RUN_PICK(13, (colors ? colors - 1 : 0), colors)) continue;
        out.fields[s] = SlotFields(shared.slots[s], fresh.slots[s]);
        if (out.fields[s]) out.slots |= 1u << s;
    }
    return out;
}

enum Counter : u8 { Asked, Shared, Looked, Checked, Differ, SlotDifferFirst, WhyFirst = SlotDifferFirst + kSlots, kCounters = WhyFirst + kMisses };

inline constexpr int Why(Miss miss) {
    return int(WhyFirst) + int(miss);
}

struct Counts {
    u64 c[kCounters]{};
};

struct Tally {
    Counts counts;
    u32 unpublished = 0;

    void Note(Miss miss, Use use) {
        ++counts.c[Asked];
        ++counts.c[Why(miss)];
        if (use == Use::Share) ++counts.c[Shared];
        else ++counts.c[Looked];
    }
    void NoteCheck(const Contrast& contrast) {
        ++counts.c[Checked];
        if (!LANTERN_TARGET_RUN_PICK(14, false, contrast.slots != 0)) return;
        ++counts.c[Differ];
        for (u32 s = 0; s < kSlots; ++s) counts.c[SlotDifferFirst + s] += (contrast.slots >> s) & 1;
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
    if (mode == Off || w.c[Asked] == 0) return nullptr;
    if (LANTERN_TARGET_RUN_PICK(15, false, w.c[Why(Hit)] == 0)) return "draws asked, none had the draw before's targets";
    if (mode == Compare && w.c[Checked] == 0) return "shared answers, none checked";
    if (mode == Compare && w.c[Differ] == w.c[Checked]) return "every check differs";
    return nullptr;
}

inline const char* ModeName(Mode mode) {
    return mode == On ? "1, share" : mode == Compare ? "2, look up and compare every share" : "0, off";
}

inline int Format(char* out, std::size_t bytes, Mode mode, const Counts& w, double seconds) {
    const double s = seconds > 0.0 ? seconds : 1.0;
    const auto u = [](u64 v) { return static_cast<unsigned long long>(v); };
    int n = std::snprintf(out, bytes,
                          "Target runs (LANTERN_TARGET_RUN=%s): draws %.0f/s, the draw before's targets %.0f/s (%.1f%%), "
                          "shared %.0f/s, looked up %.0f/s",
                          ModeName(mode), double(w.c[Asked]) / s, double(w.c[Why(Hit)]) / s,
                          w.c[Asked] ? 100.0 * double(w.c[Why(Hit)]) / double(w.c[Asked]) : 0.0, double(w.c[Shared]) / s,
                          double(w.c[Looked]) / s);
    const auto add = [&](const char* format, auto... values) {
        if (n >= 0 && std::size_t(n) < bytes) n += std::snprintf(out + n, bytes - std::size_t(n), format, values...);
    };
    add("%s", "; not shared because:");
    for (int r = First; r < kMisses; ++r) add(" %s %llu%s", kMissNames[r], u(w.c[int(WhyFirst) + r]), r + 1 < kMisses ? "," : "");
    add("; checked %llu, differ %llu (slots", u(w.c[Checked]), u(w.c[Differ]));
    for (u32 slot = 0; slot < kSlots; ++slot) add(" %s%llu", slot == kDepthSlot ? "depth " : "", u(w.c[SlotDifferFirst + slot]));
    add("%s", ")");
    return n;
}

inline int FormatSlot(char* out, std::size_t bytes, const Slot& slot) {
    if (!slot.present) return std::snprintf(out, bytes, "none");
    return std::snprintf(out, bytes, "image uid %llu format %u %ux%ux%u mips %u+%u layers %u+%u",
                         static_cast<unsigned long long>(slot.uid), slot.format, slot.width, slot.height, slot.depth,
                         slot.base_level, slot.levels, slot.base_layer, slot.layers);
}

inline int FormatDifference(char* out, std::size_t bytes, const Answer& shared, const Answer& fresh, const Contrast& contrast) {
    u32 slot = 0;
    while (slot < kSlots && !((contrast.slots >> slot) & 1)) ++slot;
    if (slot == kSlots) return std::snprintf(out, bytes, "Target runs: no difference");
    char a[160], b[160];
    FormatSlot(a, sizeof a, shared.slots[slot]);
    FormatSlot(b, sizeof b, fresh.slots[slot]);
    char where[16];
    if (slot == kDepthSlot) std::snprintf(where, sizeof where, "depth");
    else std::snprintf(where, sizeof where, "colour %u", slot);
    return std::snprintf(out, bytes,
                         "Target runs: first difference at %s (fields %#x, slots %#x): shared %s, looked up %s; "
                         "LANTERN_TARGET_RUN=0 at the next start turns the step off",
                         where, unsigned(contrast.fields[slot]), unsigned(contrast.slots), a, b);
}

inline Totals g_totals;
}
