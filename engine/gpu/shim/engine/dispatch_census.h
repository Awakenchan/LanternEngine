// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include "gx_whole.h"

namespace BbEngine::DispatchCensus {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

#ifdef LANTERN_DISPATCH_CENSUS_MUTANTS
enum class Mutant : u8 {
    None, RowsShareKey, FullTableOverwrites, TopUnsorted, MemoFirstAsChanged, HeldIgnoresUid, HeldNoneAsOther, ClearKeepsRows, kCount
};
inline Mutant selected_mutant = Mutant::None;
inline bool Mutated(Mutant mutant) {
    return selected_mutant == mutant;
}
#endif

enum Part : u8 { Bind, FindImage, FindView, Transit, kParts };
inline constexpr std::array<const char*, kParts> kPartNames = {"bind", "find image", "find view", "transit"};

enum Memo : u8 { SameGeneration, Revalidated, First, Unregistered, Changed, NotMemoized, kMemos };
inline constexpr std::array<const char*, kMemos> kMemoNames = {"same generation", "revalidated", "first use", "unregistered",
                                                              "changed, not exact", "not memoized"};

enum Held : u8 { HeldSame, HeldOther, HeldNone, kHelds };
inline constexpr std::array<const char*, kHelds> kHeldNames = {"held by its GX object", "GX object holds another image",
                                                              "no GX object"};

inline constexpr u32 kRows = 64;
inline constexpr std::size_t kTop = 4;

struct Row {
    u64 key = 0, dispatches = 0, images = 0, storage = 0;
    std::array<u64, kParts> cycles{};
    std::array<u64, kMemos> memo{};
    std::array<u64, kHelds> held{};
};

struct MemoFacts {
    bool memoizable = false;
    bool same_generation = false;
    bool served = false;
    bool first = false;
    bool registered = false;
};

inline Memo MemoOf(const MemoFacts& f) {
    if (!f.memoizable) return NotMemoized;
    if (f.same_generation) return SameGeneration;
    if (f.served) return Revalidated;
    bool first = f.first;
#ifdef LANTERN_DISPATCH_CENSUS_MUTANTS
    if (Mutated(Mutant::MemoFirstAsChanged)) first = false;
#endif
    if (first) return First;
    return f.registered ? Changed : Unregistered;
}

inline Held HeldOf(u64 held_uid, u64 image_uid) {
    if (held_uid == 0) {
#ifdef LANTERN_DISPATCH_CENSUS_MUTANTS
        if (Mutated(Mutant::HeldNoneAsOther)) return HeldOther;
#endif
        return HeldNone;
    }
#ifdef LANTERN_DISPATCH_CENSUS_MUTANTS
    if (Mutated(Mutant::HeldIgnoresUid)) return HeldSame;
#endif
    return held_uid == image_uid ? HeldSame : HeldOther;
}

class Table {
public:
    Row* At(u64 key) {
        const u64 k = key | 1;
        for (u32 i = 0; i < kRows; ++i) {
            Row& row = rows_[(k + i) % kRows];
            bool match = row.key == k;
#ifdef LANTERN_DISPATCH_CENSUS_MUTANTS
            if (Mutated(Mutant::RowsShareKey)) match = row.key != 0;
#endif
            if (match) return &row;
            if (row.key == 0) {
                row.key = k;
                return &row;
            }
        }
#ifdef LANTERN_DISPATCH_CENSUS_MUTANTS
        if (Mutated(Mutant::FullTableOverwrites)) return &rows_[k % kRows];
#endif
        ++dropped_;
        return nullptr;
    }
    std::size_t Top(std::array<Row, kTop>& out) const {
        std::array<Row, kRows> copy = rows_;
#ifdef LANTERN_DISPATCH_CENSUS_MUTANTS
        if (!Mutated(Mutant::TopUnsorted))
#endif
            std::sort(copy.begin(), copy.end(), [](const Row& a, const Row& b) { return a.cycles[Bind] > b.cycles[Bind]; });
        std::size_t n = 0;
        for (const Row& row : copy) {
            if (n == out.size()) break;
            if (row.key) out[n++] = row;
        }
        return n;
    }
    u64 Dropped() const {
        return dropped_;
    }
    void Clear() {
#ifdef LANTERN_DISPATCH_CENSUS_MUTANTS
        if (Mutated(Mutant::ClearKeepsRows)) {
            dropped_ = 0;
            return;
        }
#endif
        rows_ = {};
        dropped_ = 0;
    }

private:
    std::array<Row, kRows> rows_{};
    u64 dropped_ = 0;
};

inline std::size_t FormatRow(char* out, std::size_t size, const Row& row, double cycles_per_us) {
    using ull = unsigned long long;
    GxWhole::LineBuilder line(out, size);
    const double n = row.dispatches ? double(row.dispatches) : 1.0;
    const double per_us = cycles_per_us > 0 ? cycles_per_us : 1.0;
    line.Add("Dispatch census cs %016llx: %llu dispatches, %llu images (%llu storage); us per dispatch:", ull(row.key & ~1ull),
             ull(row.dispatches), ull(row.images), ull(row.storage));
    for (u32 p = 0; p < kParts; ++p) line.Add(" %s %.1f", kPartNames[p], double(row.cycles[p]) / per_us / n);
    bool first = true;
    for (u32 m = 0; m < kMemos; ++m) {
        if (!row.memo[m]) continue;
        line.Add("%s%s %llu", first ? "; binding memo: " : ", ", kMemoNames[m], ull(row.memo[m]));
        first = false;
    }
    first = true;
    for (u32 h = 0; h < kHelds; ++h) {
        if (!row.held[h]) continue;
        line.Add("%s%s %llu", first ? "; image: " : ", ", kHeldNames[h], ull(row.held[h]));
        first = false;
    }
    return line.Used();
}
}
