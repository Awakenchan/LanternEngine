// SPDX-License-Identifier: GPL-3.0-or-later
#include <array>
#include <cstdio>

#include "gpu/shim/engine/vram_compact.h"

namespace {
namespace Compact = BbEngine::VramCompact;
using Compact::Fate;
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
    Expect(!Compact::Enabled(nullptr), "unset: off");
    Expect(!Compact::Enabled(""), "empty: off");
    Expect(!Compact::Enabled("0"), "0: off");
    Expect(Compact::Enabled("1"), "LANTERN_ARENA_COMPACT=1 turns it on");
}

Compact::Block Facts(bool idle, bool has_home, bool gpu_written, bool shaders_direct) {
    Compact::Block b;
    b.idle = idle;
    b.has_home = has_home;
    b.gpu_written = gpu_written;
    b.shaders_direct = shaders_direct;
    return b;
}

void TestFateOff() {
    Expect(Compact::Evacuate(false, false, false, Facts(false, true, false, false)) == Fate::Stay,
           "off: a block the GPU read in the last seconds stays, as before");
    Expect(Compact::Evacuate(false, false, false, Facts(true, true, false, false)) == Fate::InPlace,
           "off: an idle block with a home goes in place, as before");
    Expect(Compact::Evacuate(false, true, false, Facts(false, true, false, false)) == Fate::InPlace,
           "off: with VRAM full every block is sent in place, as before");
    Expect(Compact::Evacuate(false, false, true, Facts(false, false, false, false)) == Fate::InPlace,
           "off: BB_EVACUATE_IN_USE=1 sends a block in use in place, as before");
    Expect(Compact::Evacuate(false, false, false, Facts(true, true, true, false)) == Fate::CopyBack,
           "off: an idle GPU-written block with a home is copied back, so it no longer pins the chunk");
    Expect(Compact::Evacuate(false, false, false, Facts(true, false, false, false)) == Fate::Evict,
           "off: an idle block without a home leaves VRAM and is uploaded again at its next use, as bbhost's drain");
    Expect(Compact::Evacuate(false, false, false, Facts(true, false, false, true)) == Fate::Stay,
           "off: while shaders read the game's memory directly a block without a home stays");
    Expect(Compact::Evacuate(false, false, false, Facts(true, false, true, false)) == Fate::Stay,
           "off: an idle GPU-written block without a home stays: only VRAM has its data");
}

void TestFateOn() {
    Expect(Compact::Evacuate(true, false, false, Facts(true, true, false, false)) == Fate::InPlace,
           "on: an idle block with an in-place home goes in place and leaves VRAM");
    Expect(Compact::Evacuate(true, false, false, Facts(false, true, false, false)) == Fate::Move,
           "on: a block in use moves to a fuller chunk instead of pinning this one");
    Expect(Compact::Evacuate(true, false, false, Facts(true, false, true, false)) == Fate::Move,
           "on: an idle GPU-written block without a home moves, its data stays on the GPU");
    Expect(Compact::Evacuate(true, false, false, Facts(true, false, false, false)) == Fate::Evict,
           "on: an idle block without a home that the game's memory still holds is let go, not copied");
    Expect(Compact::Evacuate(true, true, false, Facts(false, false, false, false)) == Fate::Move,
           "on: with VRAM full a block in use still moves");
}

void TestDestination() {
    const std::array<Compact::Chunk, 4> chunks{{
        {1, 2 << 20, 60},
        {2, 40 << 20, 10},
        {3, 63 << 20, 0},
        {4, 20 << 20, 30},
    }};
    Expect(Compact::PickDestination(chunks, 1) == 1, "the fullest chunk with a free slot takes the block");
    Expect(Compact::PickDestination(chunks, 2) == 3, "never the chunk being drained, the next fullest instead");
    const std::array<Compact::Chunk, 2> only_source{{{7, 1 << 20, 63}, {8, 64 << 20, 0}}};
    Expect(Compact::PickDestination(only_source, 7) == Compact::kNone,
           "no free slot outside the drained chunk: no move");
    Expect(Compact::PickDestination(std::span<const Compact::Chunk>{}, 1) == Compact::kNone, "no chunks: no move");
}

void TestRate() {
    Compact::Rate rate;
    Expect(rate.Room(10) == Compact::kBytesPerSecond, "32 MiB of moves a second, as bbhost's turn");
    rate.Spend(Compact::kBytesPerSecond - (1 << 20));
    Expect(rate.Room(10) == (1 << 20), "what is spent in a second is taken from its room");
    rate.Spend(1 << 20);
    Expect(rate.Room(10) == 0, "a spent second has no room left");
    Expect(rate.Room(11) == Compact::kBytesPerSecond, "the next second has its whole room");
}

void TestGates() {
    Expect(Compact::kBytesPerSecond == MiB(32), "32 MiB a turn");
    Expect(!Compact::Settled(500, 100, true), "no compaction on a loading screen");
    Expect(!Compact::Settled(500, 0, false), "not settled before a load has been seen, as bbhost");
    Expect(!Compact::Settled(129, 100, false) && Compact::Settled(130, 100, false), "settled 30 s after a load");
    Expect(Compact::MayBegin(true, false, 200, 200), "settled, no empty chunk, quiet over: it begins");
    Expect(!Compact::MayBegin(true, true, 200, 0), "an empty chunk goes back first");
    Expect(!Compact::MayBegin(true, false, 199, 200), "30 s quiet after the last one");
    Expect(!Compact::MayBegin(false, false, 500, 0), "not before the world settles");
    Expect(Compact::Takes(MiB(100), MiB(140), MiB(400), MiB(256)), "a block with room for its moves elsewhere is taken");
    Expect(!Compact::Takes(MiB(161), MiB(1000), MiB(1000), MiB(256)), "a block holding over 160 MiB stays");
    Expect(!Compact::Takes(MiB(100), MiB(200), MiB(319), MiB(256)), "the heap needs a block and 64 MiB free first");
    Expect(!Compact::Takes(MiB(100), MiB(131), MiB(400), MiB(256)), "the others keep 32 MiB over what moves in");
    Expect(Compact::MustStop(false, 100, 99), "a load stops it");
    Expect(Compact::MustStop(true, 130, 100) && !Compact::MustStop(true, 129, 100), "given up after 30 s");
}

void TestDrain() {
    Expect(!Compact::Avoided(false, 7, 7, 100, 90), "the drain switch off avoids no chunk");
    Expect(Compact::Avoided(true, 7, 7, 100, 90), "the chunk being drained takes no new block");
    Expect(!Compact::Avoided(true, 8, 7, 100, 90), "the other chunks still take blocks");
    Expect(Compact::Avoided(true, 7, 7, 149, 90), "the drain holds for its minute");
    Expect(!Compact::Avoided(true, 7, 7, 150, 90), "and then the chunk takes blocks again");
    Expect(Compact::SettleSeconds(true) == 10, "with the drain a chunk is compacted 10 s after a load");
    Expect(Compact::SettleSeconds(false) == 30, "without it 30 s, as before");
    Expect(Compact::Settled(110, 100, false, Compact::SettleSeconds(true)), "settled 10 s after a load with the drain");
    Expect(!Compact::Settled(109, 100, false, Compact::SettleSeconds(true)), "not before");
    const Compact::Chunk chunks[] = {{0, 60, 2}, {1, 10, 50}, {2, 40, 20}};
    Expect(Compact::PickDestination(chunks, 0) == 2, "a slot of the fullest chunk not drained");
    Expect(Compact::PickDestination(chunks, Compact::kNone) == 0, "the fullest chunk with free slots first");
}

int RunSuite() {
    failures = 0;
    TestSwitch();
    TestFateOff();
    TestFateOn();
    TestDestination();
    TestRate();
    TestGates();
    TestDrain();
    return failures;
}
}

int main() {
#ifdef LANTERN_VRAM_COMPACT_MUTANTS
    int survivors = 0;
    for (int m = 0; m < int(Compact::Mutant::kCount); ++m) {
        Compact::selected_mutant = static_cast<Compact::Mutant>(m);
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("vram compact mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("vram compact mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("vram compact mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("vram compact mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("vram compact: %d failures\n", failures);
        return 1;
    }
    std::printf("vram compact: all tests passed\n");
    return 0;
#endif
}
