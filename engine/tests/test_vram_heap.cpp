// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>

#include "gpu/shim/engine/vram_heap.h"

namespace {
namespace Heap = BbEngine::VramHeap;
using u64 = std::uint64_t;

int failures = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

constexpr u64 MiB(u64 n) {
    return n << 20;
}

void TestSwitch() {
    Expect(!Heap::Enabled(nullptr), "unset: off");
    Expect(!Heap::Enabled(""), "empty: off");
    Expect(!Heap::Enabled("0"), "0: off");
    Expect(Heap::Enabled("1"), "LANTERN_VRAM_HEAP=1 turns it on");
}

void TestBlocks() {
    Expect(Heap::BlockBytes(false) == MiB(64), "off: 64 MiB residency blocks as before");
    Expect(Heap::BlockBytes(true) == MiB(256), "on: bbhost's 256 MiB blocks");
}

void TestFree() {
    Expect(!Heap::MayFree(false, 104, 100, 0, false) && Heap::MayFree(false, 105, 100, 104, false),
           "off: an empty chunk goes after 5 s, no gap, as before");
    Expect(!Heap::MayFree(true, 109, 100, 0, false), "on: not before 10 s empty");
    Expect(Heap::MayFree(true, 110, 100, 0, false), "on: an empty block goes after 10 s");
    Expect(!Heap::MayFree(true, 120, 100, 119, false), "on: frees 2 s apart");
    Expect(Heap::MayFree(true, 121, 100, 119, false), "on: the next one after the 2 s gap");
    Expect(Heap::MayFree(true, 101, 100, 100, true), "short of VRAM: at once");
}

void TestGrow() {
    Expect(!Heap::MayGrow(10999, 10000), "no new block within 1 s of a refusal");
    Expect(Heap::MayGrow(11000, 10000), "a new block may be tried 1 s after a refusal");
}

void TestSpare() {
    Expect(Heap::MaySpare(false, MiB(4096), 0, 0), "off: the spare as before");
    Expect(!Heap::MaySpare(true, MiB(7000), 100000, 0), "on: no spare on a card under 7.5 GiB");
    Expect(Heap::MaySpare(true, MiB(12000), 100000, 0), "on: a spare on a card with room");
    Expect(Heap::MaySpare(true, 0, 100000, 0), "on: an unknown budget is not a small card");
    Expect(!Heap::MaySpare(true, MiB(12000), 19999, 10000), "no spare within 10 s of a refusal");
    Expect(Heap::MaySpare(true, MiB(12000), 20000, 10000), "a spare 10 s after a refusal");
}

int RunSuite() {
    failures = 0;
    TestSwitch();
    TestBlocks();
    TestFree();
    TestGrow();
    TestSpare();
    return failures;
}
}

int main() {
#ifdef LANTERN_VRAM_HEAP_MUTANTS
    int survivors = 0;
    for (int m = 0; m < static_cast<int>(Heap::Mutant::kCount); ++m) {
        Heap::selected_mutant = static_cast<Heap::Mutant>(m);
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("vram heap mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("vram heap mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("vram heap mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("vram heap mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("vram heap: %d failures\n", failures);
        return 1;
    }
    std::printf("vram heap: all tests passed\n");
    return 0;
#endif
}
