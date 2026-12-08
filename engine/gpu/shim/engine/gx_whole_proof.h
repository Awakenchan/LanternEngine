// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "gx_whole.h"
#include <array>
#include <cstddef>
#include <cstdint>

namespace BbEngine::GxWholeProof {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using GxWhole::Mode;

inline constexpr u64 kMinCovered = 1000000;
inline constexpr u64 kMinChecked = 1000;

#ifdef LANTERN_GX_PROOF_MUTANTS
enum class Mutant : u8 { None, IgnoresDiffer, IgnoresTurnedOff, ProvenUnchecked, ProvenOnShortRun, ProvenWhenSampled, LastPartIgnored, kCount };
inline Mutant selected_mutant = Mutant::None;
inline bool Mutated(Mutant mutant) {
    return selected_mutant == mutant;
}
#endif

enum class Part : u8 { StageAPipeline, StageBRegisters, Targets, RenderPass, VertexBinds, IndexBinds, kParts };
inline constexpr u32 kParts = static_cast<u32>(Part::kParts);
inline constexpr std::array<const char*, kParts> kPartNames = {"stage A pipeline", "stage B registers", "targets", "render pass",
                                                               "vertex binds", "index binds"};

struct Checks {
    u64 checked = 0, differ = 0;
};

struct Totals {
    u64 covered = 0;
    bool turned_off = false;
    std::array<Checks, kParts> parts{};
};

enum class Verdict : u8 { Off, Sampled, Short, Unchecked, Differs, Proven };

struct Judged {
    Verdict verdict = Verdict::Off;
    u32 part = kParts;
};

inline Judged Judge(Mode mode, const Totals& t) {
    if (mode == Mode::Off) return {Verdict::Off, kParts};
    u32 parts = kParts;
#ifdef LANTERN_GX_PROOF_MUTANTS
    if (Mutated(Mutant::LastPartIgnored)) parts = kParts - 1;
#endif
    for (u32 p = 0; p < parts; ++p) {
        bool differs = t.parts[p].differ != 0;
#ifdef LANTERN_GX_PROOF_MUTANTS
        if (Mutated(Mutant::IgnoresDiffer)) differs = false;
#endif
        if (differs) return {Verdict::Differs, p};
    }
    bool turned_off = t.turned_off;
#ifdef LANTERN_GX_PROOF_MUTANTS
    if (Mutated(Mutant::IgnoresTurnedOff)) turned_off = false;
#endif
    if (turned_off) return {Verdict::Differs, kParts};
    bool sampled = mode != Mode::Compare;
#ifdef LANTERN_GX_PROOF_MUTANTS
    if (Mutated(Mutant::ProvenWhenSampled)) sampled = false;
#endif
    if (sampled) return {Verdict::Sampled, kParts};
    u64 min_covered = kMinCovered;
#ifdef LANTERN_GX_PROOF_MUTANTS
    if (Mutated(Mutant::ProvenOnShortRun)) min_covered = 0;
#endif
    if (t.covered < min_covered) return {Verdict::Short, kParts};
    for (u32 p = 0; p < parts; ++p) {
        bool unchecked = t.parts[p].checked < kMinChecked;
#ifdef LANTERN_GX_PROOF_MUTANTS
        if (Mutated(Mutant::ProvenUnchecked)) unchecked = false;
#endif
        if (unchecked) return {Verdict::Unchecked, p};
    }
    return {Verdict::Proven, kParts};
}

inline std::size_t FormatLine(char* out, std::size_t size, Mode mode, const Totals& t, const char* span) {
    using ull = unsigned long long;
    GxWhole::LineBuilder line(out, size);
    const Judged judged = Judge(mode, t);
    const char* part = judged.part < kParts ? kPartNames[judged.part] : "";
    line.Add("GX whole proof (LANTERN_GX_WHOLE=%d, %s): ", GxWhole::ModeNumber(mode), span);
    switch (judged.verdict) {
    case Verdict::Off:
        line.Add("off");
        return line.Used();
    case Verdict::Sampled:
        line.Add("not a proof run, one covered draw in %u is compared; LANTERN_GX_WHOLE=2 compares every one", GxWhole::kSampleEvery);
        break;
    case Verdict::Short:
        line.Add("too short, %llu covered draws of the %llu a proof needs", ull(t.covered), ull(kMinCovered));
        break;
    case Verdict::Unchecked:
        line.Add("not proven, %s checked only %llu times of the %llu a proof needs", part, ull(t.parts[judged.part].checked), ull(kMinChecked));
        break;
    case Verdict::Differs:
        if (judged.part < kParts) line.Add("DIFFERS in %s", part);
        else line.Add("DIFFERS, the record path turned itself off");
        break;
    case Verdict::Proven:
        line.Add("PROVEN, 0 differences");
        break;
    }
    line.Add("; %llu covered draws", ull(t.covered));
    for (u32 p = 0; p < kParts; ++p) {
        line.Add("%s%s %llu checked %llu differ", p ? ", " : "; ", kPartNames[p], ull(t.parts[p].checked), ull(t.parts[p].differ));
    }
    return line.Used();
}
}
