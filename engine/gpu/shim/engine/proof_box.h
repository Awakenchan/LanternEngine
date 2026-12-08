// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace BbEngine::ProofBox {
using u8 = std::uint8_t;
using u64 = std::uint64_t;
using i64 = std::int64_t;

inline constexpr double kLongestFrameSeconds = 0.25;
inline constexpr double kNanosecondsPerSecond = 1e9;
inline constexpr u64 kMinChecked = 1000;
inline constexpr u8 kModeOn = 1, kModeCompare = 2;

#ifdef LANTERN_PROOF_BOX_MUTANTS
enum class Mutant : u8 {
    None, OpensBeforeWorld, CountsLoading, NoFrameCap, NeverCloses, ClosesAtStart, ZeroBudgetCloses, EffectiveIgnoresClosed,
    EffectiveTouchesOn, JudgeIgnoresDiffer, JudgeProvenUnchecked, ExplainsAnyVerdict, kCount
};
inline Mutant selected_mutant = Mutant::None;
inline bool Mutated(Mutant mutant) {
    return selected_mutant == mutant;
}
#endif

enum class Phase : u8 { Waiting, Open, Closed };
enum class Event : u8 { None, Opened, Closed };

struct Box {
    double budget = 0;
    Phase phase = Phase::Waiting;
    double counted = 0;
    u64 frames = 0;
    bool last_in_world = false;
    i64 last_ns = 0;
    i64 opened_ns = 0;
};

inline Event Step(Box& box, bool in_world, i64 now_ns) {
    if (box.phase == Phase::Closed) return Event::None;
    if (box.phase == Phase::Waiting) {
        bool opens = in_world;
#ifdef LANTERN_PROOF_BOX_MUTANTS
        if (Mutated(Mutant::OpensBeforeWorld)) opens = true;
#endif
        if (!opens) return Event::None;
        box.phase = Phase::Open;
        box.last_in_world = in_world;
        box.last_ns = box.opened_ns = now_ns;
        return Event::Opened;
    }
    bool counts = in_world && box.last_in_world;
#ifdef LANTERN_PROOF_BOX_MUTANTS
    if (Mutated(Mutant::CountsLoading)) counts = true;
#endif
    if (counts) {
        double seconds = std::max(0.0, double(now_ns - box.last_ns) / kNanosecondsPerSecond);
        bool capped = true;
#ifdef LANTERN_PROOF_BOX_MUTANTS
        if (Mutated(Mutant::NoFrameCap)) capped = false;
#endif
        if (capped) seconds = std::min(seconds, kLongestFrameSeconds);
        box.counted += seconds;
        ++box.frames;
    }
    box.last_in_world = in_world;
    box.last_ns = now_ns;
    bool bounded = box.budget > 0;
#ifdef LANTERN_PROOF_BOX_MUTANTS
    if (Mutated(Mutant::ZeroBudgetCloses)) bounded = true;
#endif
    bool due = bounded && box.counted >= box.budget;
#ifdef LANTERN_PROOF_BOX_MUTANTS
    if (Mutated(Mutant::NeverCloses)) due = false;
    if (Mutated(Mutant::ClosesAtStart)) due = true;
#endif
    if (!due) return Event::None;
    box.phase = Phase::Closed;
    return Event::Closed;
}

template <typename M> inline M Effective(M mode, bool closed) {
    const u8 raw = static_cast<u8>(mode);
#ifdef LANTERN_PROOF_BOX_MUTANTS
    if (Mutated(Mutant::EffectiveIgnoresClosed)) closed = false;
    if (Mutated(Mutant::EffectiveTouchesOn) && closed && raw == kModeOn) return static_cast<M>(0);
#endif
    return raw == kModeCompare && closed ? static_cast<M>(kModeOn) : mode;
}

enum class Verdict : u8 { Proven, Differs, Unchecked };
inline constexpr const char* kVerdictNames[] = {"PROVEN, 0 differences", "DIFFERS", "NOT PROVEN, too few checks"};

inline Verdict Judge(u64 checked, u64 differ) {
    bool differs = differ != 0;
#ifdef LANTERN_PROOF_BOX_MUTANTS
    if (Mutated(Mutant::JudgeIgnoresDiffer)) differs = false;
#endif
    if (differs) return Verdict::Differs;
    bool few = checked < kMinChecked;
#ifdef LANTERN_PROOF_BOX_MUTANTS
    if (Mutated(Mutant::JudgeProvenUnchecked)) few = false;
#endif
    return few ? Verdict::Unchecked : Verdict::Proven;
}

inline std::size_t FormatStep(char* out, std::size_t size, const char* name, std::size_t name_length, u64 checked, u64 differ,
                              double seconds, const char* unchecked_why = nullptr) {
    if (!size) return 0;
    const Verdict verdict = Judge(checked, differ);
    bool explain = verdict == Verdict::Unchecked && unchecked_why != nullptr;
#ifdef LANTERN_PROOF_BOX_MUTANTS
    if (Mutated(Mutant::ExplainsAnyVerdict)) explain = unchecked_why != nullptr;
#endif
    const int wrote = std::snprintf(out, size, "Proof %.*s (=2, compare window %.0f s in game): %s%s%s%s; checked %llu, differ %llu",
                                    int(name_length), name, seconds, kVerdictNames[static_cast<u8>(verdict)], explain ? " (" : "",
                                    explain ? unchecked_why : "", explain ? ")" : "", static_cast<unsigned long long>(checked),
                                    static_cast<unsigned long long>(differ));
    if (wrote <= 0) {
        out[0] = '\0';
        return 0;
    }
    return std::min<std::size_t>(std::size_t(wrote), size - 1);
}

inline std::atomic<bool> g_closed{false};

inline bool Closed() {
    return g_closed.load(std::memory_order_relaxed);
}

template <typename M> inline M Live(M mode) {
    return static_cast<u8>(mode) == kModeCompare ? Effective(mode, Closed()) : mode;
}

void Tick(bool in_world);
}
