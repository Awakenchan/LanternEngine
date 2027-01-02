// SPDX-License-Identifier: GPL-3.0-or-later
#include <array>
#include <cstdio>

#include "gpu/shim/engine/vram_staging.h"

namespace {
namespace Staging = BbEngine::VramStaging;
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
    Expect(!Staging::Enabled(nullptr), "unset: off");
    Expect(!Staging::Enabled("0"), "0: off");
    Expect(Staging::Enabled("1"), "LANTERN_STAGING_VRAM_KEEP=1 turns it on");
    Expect(!Staging::IdleTrim(true, true), "with the keep on, idle VRAM staging is left to the keep (bbhost)");
    Expect(Staging::IdleTrim(false, true), "keep off: idle VRAM staging trimmed as before");
    Expect(!Staging::QuickTrim(nullptr, false), "unset on a card that is not a low-VRAM AMD: VRAM staging keeps the 0.9.43 trim (3000 idle frames, 512 MiB kept)");
    Expect(Staging::QuickTrim(nullptr, true), "unset on a low-VRAM AMD: the quick trim as in 0.9.43");
    Expect(!Staging::QuickTrim("0", true), "BB_LOW_VRAM_STAGING=0 turns the quick trim off everywhere");
    Expect(Staging::QuickTrim("1", false), "BB_LOW_VRAM_STAGING=1 turns the quick trim on everywhere (the 0.9.44 beta 1 default)");
    Expect(!Staging::QuickTrim("", false), "an empty value is unset");
    Expect(Staging::IdleTrim(true, false), "keep on: host staging trimmed as before");
}

void TestKeep() {
    Expect(!Staging::Returns(false, true, MiB(7180), true), "NVIDIA keeps its staging on a small card: its free stalls a frame");
    Expect(Staging::Returns(false, true, MiB(7180), false), "a small card off NVIDIA gives staging back");
    Expect(!Staging::Returns(false, true, MiB(11000), false), "a card with room keeps it");
    Expect(!Staging::Returns(false, true, 0, false), "no budget known: kept");
    Expect(Staging::Returns(true, true, MiB(4000), true), "an integrated GPU under Windows gives it back");
    Expect(!Staging::Returns(true, false, MiB(4000), false), "an integrated GPU elsewhere keeps it");
    Expect(Staging::Keep(false, false) == MiB(1024) && Staging::Keep(false, true) == MiB(1024),
           "kept: up to 1024 MiB of free staging, as bbhost");
    Expect(Staging::Keep(true, false) == MiB(256), "given back: down to the 256 MiB floor");
    Expect(Staging::Keep(true, true) == MiB(128), "an integrated GPU under Windows: down to bbhost's 128 MiB floor");
}

void TestPace() {
    Expect(!Staging::Settled(120, 100, false) && Staging::Settled(130, 100, false), "settled 30 s after the last load");
    Expect(!Staging::Settled(500, 100, true), "never settled on a loading screen");
    Expect(!Staging::Settled(500, 0, false), "not settled before a load has been seen, as bbhost");
    Expect(Staging::GiveNow(false, false, 0, 0), "kept staging past 1024 MiB goes at once");
    Expect(!Staging::GiveNow(true, false, 500, 0), "given back only once settled");
    Expect(!Staging::GiveNow(true, true, 501, 500), "one buffer every 2 s");
    Expect(Staging::GiveNow(true, true, 502, 500), "the next after 2 s");
}

void TestOverKeep() {
    const u64 frame = 1000;
    const std::array<Staging::Entry, 6> entries{{
        {MiB(40), 100, false, true},
        {MiB(40), 500, false, true},
        {MiB(40), 990, false, true},
        {MiB(40), 200, true, true},
        {MiB(40), 300, false, false},
        {MiB(40), 400, false, true},
    }};
    const auto gone = Staging::OverKeep(entries, MiB(64), frame);
    Expect(gone.size() == 2, "three quiet free buffers of 120 MiB over a 64 MiB keep: two go");
    Expect(gone.size() == 2 && gone[0] == 0 && gone[1] == 5, "the longest unused go first");
    const auto none = Staging::OverKeep(entries, MiB(256), frame);
    Expect(none.empty(), "under the keep nothing goes");
    const std::array<Staging::Entry, 1> held{{{MiB(200), 0, true, true}}};
    Expect(Staging::OverKeep(held, 0, frame).empty(), "a held buffer never goes");
    const std::array<Staging::Entry, 1> busy{{{MiB(200), 0, false, false}}};
    Expect(Staging::OverKeep(busy, 0, frame).empty(), "a buffer the GPU still uses never goes");
    const std::array<Staging::Entry, 1> recent{{{MiB(200), 980, false, true}}};
    Expect(Staging::OverKeep(recent, 0, frame).empty(), "a buffer used in the last 60 frames stays: no new memory each frame");
}

int RunSuite() {
    failures = 0;
    TestSwitch();
    TestKeep();
    TestPace();
    TestOverKeep();
    return failures;
}
}

int main() {
#ifdef LANTERN_VRAM_STAGING_MUTANTS
    int survivors = 0;
    for (int m = 0; m < int(Staging::Mutant::kCount); ++m) {
        Staging::selected_mutant = static_cast<Staging::Mutant>(m);
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("vram staging mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("vram staging mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("vram staging mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("vram staging mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("vram staging: %d failures\n", failures);
        return 1;
    }
    std::printf("vram staging: all tests passed\n");
    return 0;
#endif
}
