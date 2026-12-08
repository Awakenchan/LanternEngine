// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>

#include "gpu/shim/engine/rt_memory.h"

namespace {
namespace Rt = BbEngine::RtMemory;

int failures = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

constexpr std::uint64_t MiB(std::uint64_t n) {
    return n << 20;
}

void TestSwitch() {
    Expect(Rt::Enabled("1"), "LANTERN_RT_MEMORY_FIT=1 turns it on");
    Expect(!Rt::Enabled(nullptr), "off when the switch is not set");
    Expect(!Rt::Enabled("0"), "LANTERN_RT_MEMORY_FIT=0 keeps it off");
    Expect(Rt::ScratchStart(false) == MiB(192), "off: the fixed 192 MiB scratch as before");
    Expect(Rt::ScratchStart(true) == MiB(32), "on: scratch starts at 32 MiB");
}

void TestPositions() {
    Expect(Rt::PositionsBytes(false, MiB(6144)) == MiB(128), "off: positions stay 128 MiB on any card");
    Expect(Rt::PositionsBytes(true, MiB(6144)) == MiB(64), "on: cards under 7680 MiB get 64 MiB of positions");
    Expect(Rt::PositionsBytes(true, MiB(12288)) == MiB(128), "on: larger cards keep 128 MiB");
    Expect(Rt::PositionsBytes(true, 0) == MiB(128), "an unknown budget keeps 128 MiB");
}

void TestGrow() {
    Expect(Rt::NextScratch(MiB(32), MiB(40), MiB(40), 10) == MiB(48), "a refused build grows scratch in 16 MiB steps");
    Expect(Rt::NextScratch(MiB(128), MiB(300), MiB(100), 10) == MiB(192), "growth stops at the old 192 MiB");
    Expect(Rt::NextScratch(MiB(192), MiB(300), MiB(100), 10) == MiB(192), "at the cap it stays");
    Expect(Rt::NextScratch(MiB(64), MiB(64), MiB(64), 10) == MiB(64), "a need that fits does not grow it");
}

void TestShrink() {
    Expect(Rt::NextScratch(MiB(192), 0, MiB(20), 599) == MiB(192), "no shrink before 600 frames");
    Expect(Rt::NextScratch(MiB(192), 0, MiB(20), 600) == MiB(48), "a quiet window shrinks to twice its peak");
    Expect(Rt::NextScratch(MiB(192), 0, MiB(60), 600) == MiB(192), "a peak over a quarter keeps the size");
    Expect(Rt::NextScratch(MiB(64), 0, MiB(1), 600) == MiB(32), "never below the 32 MiB start");
    Expect(Rt::NextScratch(MiB(32), 0, 0, 600) == MiB(32), "the start size stays");
}

int RunSuite() {
    failures = 0;
    TestSwitch();
    TestPositions();
    TestGrow();
    TestShrink();
    return failures;
}
}

int main() {
#ifdef LANTERN_RT_MEMORY_MUTANTS
    int survivors = 0;
    for (int m = 0; m < static_cast<int>(Rt::Mutant::kCount); ++m) {
        Rt::selected_mutant = static_cast<Rt::Mutant>(m);
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("rt memory mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("rt memory mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("rt memory mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("rt memory mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("rt memory: %d failures\n", failures);
        return 1;
    }
    std::printf("rt memory: all tests passed\n");
    return 0;
#endif
}
