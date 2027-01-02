// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/fetch_shape.h"
#include <cstdio>
#include <iterator>

namespace F = BbEngine::FetchShape;

namespace {
int g_failed = 0;

void Check(bool ok, const char* what) {
    if (ok) return;
    ++g_failed;
#ifndef LANTERN_FETCH_SHAPE_MUTANTS
    std::printf("FAIL: %s\n", what);
#else
    (void)what;
#endif
}

void TestOffsets() {
    Check(F::OffsetOf(0) == F::Offset::Vertex, "v_add_i32 into v0 is the vertex offset");
    Check(F::OffsetOf(3) == F::Offset::Instance, "v_add_i32 into v3 is the instance offset");
    Check(F::OffsetOf(1) == F::Offset::Unknown, "v_add_i32 into v1 (the crash after the lamp 3302950 warp) is refused, not unreachable");
    Check(F::OffsetOf(2) == F::Offset::Unknown, "v_add_i32 into v2 is refused");
    Check(F::OffsetOf(4) == F::Offset::Unknown, "v_add_i32 into v4 is refused");
    Check(F::OffsetOf(255) == F::Offset::Unknown, "v_add_i32 into v255 is refused");
}

void TestLoads() {
    Check(F::LoadFits(0), "a record loaded into s0 fits the load table");
    Check(F::LoadFits(8), "a record loaded into s8 fits");
    Check(F::LoadFits(103), "the last scalar register fits");
    Check(!F::LoadFits(104), "s104 is past the 104-entry load table");
    Check(!F::LoadFits(127), "a decoded scalar destination of 127 is refused, not written past the table");
}

void TestCalls() {
    Check(F::CallFits(0), "a fetch shader called through s[0:1] fits the user registers");
    Check(F::CallFits(14), "a fetch shader called through s[14:15] fits");
    Check(!F::CallFits(15), "s[15:16] reaches past the 16 user registers and is refused");
    Check(!F::CallFits(103), "a call through a register past the user data is refused");
}

void TestDraws() {
    Check(F::ForCall(false, false) == F::Draw::Translate, "a vertex shader that calls no fetch shader is translated");
    Check(F::ForCall(true, true) == F::Draw::Translate, "a vertex shader whose fetch shader parses is translated");
    Check(F::ForCall(true, false) == F::Draw::Skip,
          "a vertex shader whose fetch shader was refused (3f80008c b7520000 457a0000 00000000, v_add_i32 into v1) skips its draw instead of reaching EmitFetch");
}

void TestRecords() {
    Check(F::RecordFits(0), "an element read through s[0:3] fits");
    Check(F::RecordFits(2), "an element read through s[8:11] fits");
    Check(F::RecordFits(25), "an element read through s[100:103] fits");
    Check(!F::RecordFits(26), "an element read through s[104:107] is past the load table");
    Check(!F::RecordFits(31), "the largest encoded resource register is refused");
}

int RunSuite() {
    g_failed = 0;
    TestOffsets();
    TestLoads();
    TestRecords();
    TestCalls();
    TestDraws();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_FETCH_SHAPE_MUTANTS
    static const char* names[] = {"none", "vertex offset taken from v3", "an unknown target taken as the vertex offset",
                                  "s104 taken into the load table", "the resource register taken in single registers",
                                  "the record slot one past the table taken", "a call through s15 taken",
                                  "a shader without a fetch call skipped", "a refused fetch shader translated"};
    static_assert(std::size(names) == F::kMutants + 1);
    int survivors = 0;
    for (int m = 0; m <= F::kMutants; ++m) {
        F::g_mutant = m;
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("fetch shape mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("fetch shape mutants: mutant %d (%s) survived\n", m, names[m]);
            ++survivors;
        } else {
            std::printf("fetch shape mutants: mutant %d (%s) caught by %d checks\n", m, names[m], found);
        }
    }
    if (survivors) return 1;
    std::printf("fetch shape mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("fetch shape: %d failures\n", g_failed);
        return 1;
    }
    std::printf("fetch shape: all tests passed\n");
    return 0;
#endif
}
