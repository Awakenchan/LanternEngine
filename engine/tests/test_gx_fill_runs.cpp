// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "gpu/shim/engine/gx_fill_runs.h"

namespace {
namespace Gx = BbEngine::GxBindings;
namespace Runs = BbEngine::GxFillRuns;
using u32 = std::uint32_t;

int failures = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

u32 Offset(const Runs::Op& op, const u32* out) {
    return (op.offset + (op.flat ? out[op.flat - 1] : 0)) & 63;
}

Gx::Reason Reference(const std::vector<Runs::Op>& ops, const Gx::State& state, u32 stage, u32* out) {
    for (const auto& op : ops) {
        const u32 at = op.dynamic ? Offset(op, out) : op.offset;
        const Gx::Reason reason = Gx::Value(state, stage, op.fill, at, out[op.flat]);
        if (reason != Gx::Covered) return reason;
    }
    return Gx::Covered;
}

void RandomState(Gx::State& state, std::mt19937& rng, bool clean) {
    std::memset(&state, 0, sizeof state);
    state.descriptors = 1 + rng() % Gx::kMaxDescriptors;
    for (auto& row : state.words) {
        for (u32& w : row) w = rng();
    }
    state.shared_valid = clean || rng() % 4 != 0;
    for (u32& w : state.shared) w = rng();
    for (u32 s = 0; s < Gx::kStages; ++s) {
        Gx::Stage& stage = state.stages[s];
        const auto pick = [&] { return std::uint8_t(clean || rng() % 6 ? rng() % state.descriptors : rng() % 3 ? Gx::kUnbound : 200); };
        for (auto& v : stage.views) v = pick();
        for (auto& v : stage.access) v = pick();
        for (auto& v : stage.samplers) v = pick();
        for (auto& v : stage.constants) v = pick();
        stage.spill_count = clean ? Gx::kMaxSpill : rng() % (Gx::kMaxSpill + 1);
        for (u32& w : stage.spill) w = rng();
    }
}

std::vector<Runs::Op> RandomOps(std::mt19937& rng, bool clean, u32 flat_size) {
    std::vector<Runs::Op> ops;
    u32 f = rng() % 3;
    while (f < flat_size) {
        const u32 kind = rng() % 10;
        const u32 len = 1 + rng() % 8;
        const std::uint8_t from = std::uint8_t(kind < 4 ? Gx::FromView + kind : kind < 6 ? Gx::FromSpill : kind < 7 ? Gx::FromShared : kind < 8 && !clean ? rng() % 9 : Gx::FromView);
        const bool table = rng() % 2;
        const std::uint8_t stride = std::uint8_t(table && from <= Gx::FromConstant ? (from == Gx::FromView || from == Gx::FromAccess ? 8 : 4) : 0);
        const std::uint16_t limit = std::uint16_t(from == Gx::FromView ? 128 : from == Gx::FromAccess ? 8 : from == Gx::FromSpill ? 1 + rng() % 128 : 16);
        const u32 slot = rng() % (clean ? 8 : 140);
        const u32 base = rng() % (clean ? 32 : 160);
        for (u32 k = 0; k < len && f < flat_size; ++k, ++f) {
            Runs::Op op{};
            op.flat = std::uint16_t(f);
            op.dynamic = std::uint8_t(!clean && rng() % 16 == 0);
            op.fill.from = from;
            op.fill.stride = stride;
            op.fill.limit = limit;
            if (from == Gx::FromSpill) {
                op.fill.slot = std::uint8_t(rng() % 4);
                op.offset = base % 120 + k;
            } else if (from == Gx::FromShared) {
                op.offset = (clean ? base % 40 : base) + k;
            } else if (stride) {
                op.offset = base * stride / 4 + k;
            } else {
                op.fill.slot = std::uint8_t(slot);
                op.fill.word = std::uint8_t((clean ? 0 : rng() % 2) + k);
            }
            ops.push_back(op);
        }
        if (rng() % 3 == 0) f += 1 + rng() % 3;
    }
    return ops;
}

struct Outcome {
    u32 cases = 0, differ = 0;
};

Outcome Compare(u32 seed, u32 cases) {
    std::mt19937 rng(seed);
    Outcome o;
    Gx::State state;
    Runs::Program program;
    for (u32 c = 0; c < cases; ++c) {
        const bool clean = c % 3 != 0;
        RandomState(state, rng, clean);
        const u32 flat_size = 16 + rng() % 200;
        const auto ops = RandomOps(rng, clean, flat_size);
        Runs::Build(ops.data(), u32(ops.size()), program);
        const u32 stage = rng() % Gx::kStages;
        std::vector<u32> a(flat_size, 0xa5a5a5a5u), b(flat_size, 0xa5a5a5a5u);
        const Gx::Reason ra = Reference(ops, state, stage, a.data());
        const Gx::Reason rb = Runs::Run(program, state, stage, b.data(), Offset);
        ++o.cases;
        if (ra != rb || a != b) ++o.differ;
    }
    return o;
}

void Fixed() {
    Gx::State state;
    std::memset(&state, 0, sizeof state);
    Gx::Clear(state.stages[0]);
    state.descriptors = 3;
    for (u32 w = 0; w < 8; ++w) state.words[2][w] = 0x100 + w;
    state.stages[0].views[5] = 2;
    std::vector<Runs::Op> ops;
    for (u32 w = 0; w < 8; ++w) ops.push_back({std::uint16_t(16 + w), 0, {Gx::FromView, 0, 0, 8, 128}, 40 + w});
    Runs::Program program;
    Runs::Build(ops.data(), u32(ops.size()), program);
    Check(program.runs.size() == 1 && program.runs[0].len == 8, "a T# read through a view table is one run of 8 words");
    u32 out[24] = {};
    Check(Runs::Run(program, state, 0, out, Offset) == Gx::Covered, "the run is covered");
    for (u32 w = 0; w < 8; ++w) Check(out[16 + w] == 0x100 + w, "the run copies the descriptor's words");
    state.stages[0].views[5] = Gx::kUnbound;
    Check(Runs::Run(program, state, 0, out, Offset) == Gx::Unbound, "an unbound view stops the fill");
    ops[3].flat = 30;
    Runs::Build(ops.data(), u32(ops.size()), program);
    Check(program.runs.size() == 3, "a gap in the flat words splits the run");
}
}

int main() {
    Fixed();
    const Outcome base = Compare(1, 20000);
    std::printf("gx-fill-runs: %u cases, %u differ from Gx::Value\n", base.cases, base.differ);
    Check(base.differ == 0, "copy runs give the same words and reason as Gx::Value");
#ifdef LANTERN_GX_FILL_RUNS_MUTANTS
    for (u32 m = 1; m < u32(Runs::Mutant::kCount); ++m) {
        Runs::g_mutant = Runs::Mutant(m);
        const Outcome o = Compare(1, 20000);
        std::printf("mutant %u: %u of %u cases differ\n", m, o.differ, o.cases);
        if (o.differ == 0) {
            std::printf("FAIL: mutant %u survived\n", m);
            ++failures;
        }
    }
    Runs::g_mutant = Runs::Mutant::None;
#endif
    std::printf(failures ? "gx-fill-runs: %d failures\n" : "gx-fill-runs: ok\n", failures);
    return failures ? 1 : 0;
}
