// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "gx_whole.h"
#include <array>
#include <cstddef>
#include <cstdint>

namespace BbEngine::GxDispatchBind {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr u64 kSampleEvery = 64;

#ifdef LANTERN_GX_DISPATCH_BIND_MUTANTS
enum class Mutant : u8 {
    None, ServesDraws, ServesWhenOff, ServesAfterTakeOff, ServesUnregistered, ServesWithoutObject, ServesOtherObject, ServesFirstUse,
    NeverSamples, CompareServes, SameIgnoresUid, MemoReasonIgnoresTries, kCount
};
inline Mutant selected_mutant = Mutant::None;
inline bool Mutated(Mutant mutant) {
    return selected_mutant == mutant;
}
#endif

enum Mode : u8 { Off, On, Compare };

enum class Path : u8 { Memo, ByObject, NotCompute, NotTried, NoMemo, Unregistered, NoObject, OtherObject, kPaths };
inline constexpr u32 kPaths = static_cast<u32>(Path::kPaths);
inline constexpr std::array<const char*, kPaths> kPathNames = {"binding memo", "by GX object", "not a dispatch", "not tried",
                                                               "no memo yet", "image unregistered", "no GX object",
                                                               "GX object holds another image"};

struct Facts {
    Mode mode = Off;
    bool taken_off = false;
    bool compute = false;
    bool memoizable = false;
    bool memo_served = false;
    bool first = false;
    bool registered = false;
    u64 held_uid = 0;
    u64 found_uid = 0;
};

inline Path Decide(const Facts& f) {
    if (f.memo_served) return Path::Memo;
    bool compute = f.compute;
#ifdef LANTERN_GX_DISPATCH_BIND_MUTANTS
    if (Mutated(Mutant::ServesDraws)) compute = true;
#endif
    if (!compute) return Path::NotCompute;
    bool tried = f.mode != Off && !f.taken_off;
#ifdef LANTERN_GX_DISPATCH_BIND_MUTANTS
    if (Mutated(Mutant::ServesWhenOff) && f.mode == Off) tried = true;
    if (Mutated(Mutant::ServesAfterTakeOff) && f.mode != Off) tried = true;
#endif
    if (!tried) return Path::NotTried;
    bool first = !f.memoizable || f.first;
#ifdef LANTERN_GX_DISPATCH_BIND_MUTANTS
    if (Mutated(Mutant::ServesFirstUse)) first = false;
#endif
    if (first) return Path::NoMemo;
    bool registered = f.registered;
#ifdef LANTERN_GX_DISPATCH_BIND_MUTANTS
    if (Mutated(Mutant::ServesUnregistered)) registered = true;
#endif
    if (!registered) return Path::Unregistered;
    if (f.held_uid == 0) {
#ifdef LANTERN_GX_DISPATCH_BIND_MUTANTS
        if (!Mutated(Mutant::ServesWithoutObject))
#endif
            return Path::NoObject;
    }
    bool other = f.held_uid != f.found_uid;
#ifdef LANTERN_GX_DISPATCH_BIND_MUTANTS
    if (Mutated(Mutant::ServesOtherObject) || Mutated(Mutant::ServesWithoutObject)) other = false;
#endif
    if (other) return Path::OtherObject;
    return Path::ByObject;
}

enum class Action : u8 { Lookup, Serve, Check };

inline Action ActionOf(Path path, Mode mode, u64 by_object_index) {
    if (path == Path::Memo) return Action::Serve;
    if (path != Path::ByObject) return Action::Lookup;
    if (mode == Compare) {
#ifdef LANTERN_GX_DISPATCH_BIND_MUTANTS
        if (Mutated(Mutant::CompareServes)) return Action::Serve;
#endif
        return Action::Check;
    }
    bool sample = by_object_index % kSampleEvery == 0;
#ifdef LANTERN_GX_DISPATCH_BIND_MUTANTS
    if (Mutated(Mutant::NeverSamples)) sample = false;
#endif
    return sample ? Action::Check : Action::Serve;
}

inline bool Same(u32 served_id, u64 served_uid, u32 found_id, u64 found_uid) {
    bool uid_same = served_uid == found_uid;
#ifdef LANTERN_GX_DISPATCH_BIND_MUTANTS
    if (Mutated(Mutant::SameIgnoresUid)) uid_same = true;
#endif
    return served_id == found_id && uid_same;
}

struct Counts {
    std::array<u64, kPaths> paths{};
    u64 served = 0, checked = 0, differ = 0;
};

inline std::size_t FormatLine(char* out, std::size_t size, int mode, bool taken_off, const Counts& c) {
    using ull = unsigned long long;
    GxWhole::LineBuilder line(out, size);
    line.Add("Dispatch binds by GX object (LANTERN_GX_DISPATCH_BIND=%d%s): %llu served by GX object, %llu checked against the lookup, %llu differ",
             mode, taken_off ? ", turned off" : "", ull(c.served), ull(c.checked), ull(c.differ));
    bool first = true;
    for (u32 p = 0; p < kPaths; ++p) {
        if (!c.paths[p]) continue;
        line.Add("%s%s %llu", first ? "; paths: " : ", ", kPathNames[p], ull(c.paths[p]));
        first = false;
    }
    return line.Used();
}

inline const char* WhyUnchecked(const Counts& c) {
    if (c.checked) return nullptr;
    u64 tried = 0;
    for (u32 p = 0; p < kPaths; ++p) {
        if (p != static_cast<u32>(Path::Memo) && p != static_cast<u32>(Path::NoMemo)) tried += c.paths[p];
    }
#ifdef LANTERN_GX_DISPATCH_BIND_MUTANTS
    if (Mutated(Mutant::MemoReasonIgnoresTries)) tried = 0;
#endif
    const u64 memo = c.paths[static_cast<u32>(Path::Memo)], first = c.paths[static_cast<u32>(Path::NoMemo)];
    if (!memo && !first && !tried) return "no dispatch bound an image";
    if (!tried && memo) return first ? "every binding served by the binding memo, apart from first uses" : "every binding served by the binding memo";
    if (!tried) return "every binding a first use";
    if (!c.paths[static_cast<u32>(Path::ByObject)]) return "no binding reached the GX object path";
    return nullptr;
}
}
