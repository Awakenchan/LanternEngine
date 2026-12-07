// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <cstring>
#include <vector>

#include "gx_bindings.h"

#ifdef LANTERN_GX_FILL_RUNS_MUTANTS
namespace BbEngine::GxFillRuns {
enum class Mutant : std::uint8_t { None, MergesAcrossGap, SkipsUnboundCheck, WordOffByOne, SpillSkipsCount, IgnoresStaticOutside,
                                   SharedSkipsValid, MergesAcrossSlot, kCount };
inline Mutant g_mutant = Mutant::None;
}
#define LANTERN_FILL_RUNS_MUTATED(m) (::BbEngine::GxFillRuns::g_mutant == ::BbEngine::GxFillRuns::Mutant::m)
#else
#define LANTERN_FILL_RUNS_MUTATED(m) false
#endif

namespace BbEngine::GxFillRuns {
namespace Gx = GxBindings;

struct Op {
    std::uint16_t flat;
    std::uint8_t dynamic;
    Gx::Fill fill;
    std::uint32_t offset;
};

enum Kind : std::uint8_t { Descriptor, Spill, Shared, Fail, Single };

struct Run {
    std::uint16_t flat;
    std::uint8_t kind;
    std::uint8_t len;
    std::uint8_t from;
    std::uint8_t slot;
    std::uint8_t word;
    std::uint8_t reason;
    std::uint16_t index;
    std::uint16_t op;
};

struct Program {
    std::vector<Op> ops;
    std::vector<Run> runs;
};

inline Run Classify(const Op& op, std::uint16_t at) {
    Run run{op.flat, Single, 1, op.fill.from, 0, 0, Gx::Covered, 0, at};
    if (op.dynamic) return run;
    std::uint32_t slot = op.fill.slot, word = op.fill.word;
    if (op.fill.stride) {
        if (op.fill.from == Gx::FromSpill || op.fill.from == Gx::FromShared) return run;
        slot = op.offset / op.fill.stride;
        word = op.offset % op.fill.stride;
        if (slot >= op.fill.limit && !LANTERN_FILL_RUNS_MUTATED(IgnoresStaticOutside)) {
            run.kind = Fail;
            run.reason = Gx::Outside;
            return run;
        }
    }
    switch (op.fill.from) {
    case Gx::FromView:
    case Gx::FromAccess:
    case Gx::FromSampler:
    case Gx::FromConstant: {
        const std::uint32_t slots = op.fill.from == Gx::FromView ? 128 : op.fill.from == Gx::FromAccess ? 8 : 16;
        if (word >= 8) return run;
        if (slot >= slots) {
            run.kind = Fail;
            run.reason = Gx::Unbound;
            return run;
        }
        run.kind = Descriptor;
        run.slot = std::uint8_t(slot);
        run.word = std::uint8_t(word);
        return run;
    }
    case Gx::FromSpill: {
        if (op.offset >= op.fill.limit && !LANTERN_FILL_RUNS_MUTATED(IgnoresStaticOutside)) {
            run.kind = Fail;
            run.reason = Gx::Outside;
            return run;
        }
        const std::uint32_t index = op.fill.slot + op.offset;
        if (index >= Gx::kMaxSpill) return run;
        run.kind = Spill;
        run.index = std::uint16_t(index);
        return run;
    }
    case Gx::FromShared:
        if (op.offset >= Gx::kSharedWords) return run;
        run.kind = Shared;
        run.index = std::uint16_t(op.offset);
        return run;
    default:
        run.kind = Fail;
        run.reason = Gx::NoInput;
        return run;
    }
}

inline bool Extends(const Run& run, const Run& next) {
    if (run.kind != next.kind || run.len == 255) return false;
    if (next.flat != run.flat + run.len && !LANTERN_FILL_RUNS_MUTATED(MergesAcrossGap)) return false;
    switch (run.kind) {
    case Descriptor:
        return next.from == run.from && (next.slot == run.slot || LANTERN_FILL_RUNS_MUTATED(MergesAcrossSlot)) &&
               next.word == run.word + run.len;
    case Spill:
    case Shared:
        return next.index == run.index + run.len;
    default:
        return false;
    }
}

inline void Build(const Op* ops, std::uint32_t count, Program& out) {
    out.ops.assign(ops, ops + count);
    out.runs.clear();
    for (std::uint32_t i = 0; i < count; ++i) {
        const Run next = Classify(ops[i], std::uint16_t(i));
        if (!out.runs.empty() && Extends(out.runs.back(), next)) {
            ++out.runs.back().len;
        } else {
            out.runs.push_back(next);
        }
    }
}

template <class Offset>
inline Gx::Reason Slow(const Program& program, const Run& run, const Gx::State& state, std::uint32_t stage, std::uint32_t* out,
                       Offset&& offset) {
    for (std::uint32_t k = 0; k < run.len; ++k) {
        const Op& op = program.ops[run.op + k];
        const std::uint32_t at = op.dynamic ? offset(op, out) : op.offset;
        const Gx::Reason reason = Gx::Value(state, stage, op.fill, at, out[op.flat]);
        if (reason != Gx::Covered) return reason;
    }
    return Gx::Covered;
}

template <class Offset>
inline Gx::Reason Run(const Program& program, const Gx::State& state, std::uint32_t stage_index, std::uint32_t* out, Offset&& offset) {
    const Gx::Stage& stage = state.stages[stage_index];
    for (const auto& run : program.runs) {
        switch (run.kind) {
        case Descriptor: {
            const std::uint8_t* table = run.from == Gx::FromView     ? stage.views
                                        : run.from == Gx::FromAccess ? stage.access
                                        : run.from == Gx::FromSampler ? stage.samplers
                                                                      : stage.constants;
            const std::uint8_t at = table[run.slot];
            if ((at == Gx::kUnbound || at >= state.descriptors) && !LANTERN_FILL_RUNS_MUTATED(SkipsUnboundCheck)) return Gx::Unbound;
#ifdef LANTERN_GX_FILL_RUNS_MUTANTS
            const std::uint32_t row = at % Gx::kMaxDescriptors;
            const std::uint32_t word = run.word + (LANTERN_FILL_RUNS_MUTATED(WordOffByOne) && run.len > 1 ? 1 : 0);
            std::memcpy(out + run.flat, &state.words[row][word], sizeof(std::uint32_t) * (word + run.len <= 8 ? run.len : 8 - word));
#else
            const std::uint32_t* from = &state.words[at][run.word];
            if (run.len == 8) {
                std::memcpy(out + run.flat, from, 32);
            } else if (run.len == 4) {
                std::memcpy(out + run.flat, from, 16);
            } else {
                std::memcpy(out + run.flat, from, sizeof(std::uint32_t) * run.len);
            }
#endif
            break;
        }
        case Spill:
            if (run.index + run.len > stage.spill_count && !LANTERN_FILL_RUNS_MUTATED(SpillSkipsCount)) {
                const Gx::Reason reason = Slow(program, run, state, stage_index, out, offset);
                if (reason != Gx::Covered) return reason;
                break;
            }
            std::memcpy(out + run.flat, stage.spill + run.index, sizeof(std::uint32_t) * run.len);
            break;
        case Shared:
            if (!state.shared_valid && !LANTERN_FILL_RUNS_MUTATED(SharedSkipsValid)) return Gx::SharedBlock;
            std::memcpy(out + run.flat, state.shared + run.index, sizeof(std::uint32_t) * run.len);
            break;
        case Fail:
            return static_cast<Gx::Reason>(run.reason);
        default: {
            const Gx::Reason reason = Slow(program, run, state, stage_index, out, offset);
            if (reason != Gx::Covered) return reason;
            break;
        }
        }
    }
    return Gx::Covered;
}
}
