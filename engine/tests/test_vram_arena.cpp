// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>

#include "gpu/shim/engine/vram_arena.h"

namespace {
namespace Arena = BbEngine::VramArena;
using Arena::Heat;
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

void TestWriteWindow() {
    Arena::WriteWindow w;
    for (int i = 0; i < 4; ++i) w.Note(100);
    Expect(w.peak == 4 && !Arena::IsRing(w.peak), "four writes in 8 s are not a ring");
    w.Note(103);
    Expect(w.peak == 5 && Arena::IsRing(w.peak), "a fifth write inside 8 s makes a ring");
    Arena::WriteWindow slow;
    for (unsigned s = 0; s < 60; s += 9) slow.Note(1000 + s);
    Expect(slow.peak == 1, "one write every 9 s never fills a window");
    w.NewPeriod();
    Expect(w.peak == 0, "a new report period starts from no peak");
    w.Note(200);
    Expect(w.count == 1, "a write after the window opens a new one");
}

void TestClassify() {
    Expect(Arena::Classify(0, 60, 0) == Heat::Cold, "not bound in the period: cold");
    Expect(Arena::Classify(48, 60, 1) == Heat::Hot, "bound in 80% of the seconds: hot");
    Expect(Arena::Classify(47, 60, 1) == Heat::Warm, "bound in less than 80%: warm");
    Expect(Arena::Classify(1, 60, 0) == Heat::Warm, "bound once: warm, not hot");
    Expect(Arena::Classify(60, 60, 9) == Heat::Ring, "rewritten often: a ring whatever its use");
}

void TestBudget() {
    Expect(Arena::Budget(MiB(3000)) == MiB(375), "1/8 of the budget between the bounds");
    Expect(Arena::Budget(MiB(7372)) == MiB(512), "an 8 GB card gets 512 MiB");
    Expect(Arena::Budget(MiB(1024)) == MiB(256), "never under 256 MiB");
    Expect(Arena::Budget(MiB(16384)) == MiB(512), "never over 512 MiB");
    Expect(Arena::Reserve(MiB(1024)) == MiB(256) && Arena::Reserve(MiB(16384)) == MiB(512),
           "the reserve: 1/12, 256 to 512 MiB");
    Expect(Arena::Reserve(MiB(4800)) == MiB(400), "the reserve between its bounds");
}

void TestCensus() {
    Arena::Census c;
    c.Add(true, Heat::Hot, MiB(64));
    c.Add(false, Heat::Hot, MiB(16));
    c.Add(false, Heat::Ring, MiB(8));
    Expect(c.Of(Heat::Hot) == MiB(80) && c.bytes[1][u64(Heat::Hot)] == MiB(64), "by heat and by in-place home");
    Expect(c.Total() == MiB(88), "every copy counted once");
}

void TestSwitch() {
    Expect(!Arena::Enabled(nullptr) && !Arena::Enabled("") && !Arena::Enabled("0"), "the policy is off by default");
    Expect(Arena::Enabled("1"), "LANTERN_GUEST_ARENA=1 is seen, to log that it is ignored");
}

void TestStartCheck() {
    Arena::Driver nvidia;
    nvidia.arena_types = 0x2;
    nvidia.chunk_types = 0x4;
    Expect(Arena::StartCheck(nvidia) == Arena::Refusal::NoImportType,
           "an arena of VRAM types only and imports of system types: refused");
    Arena::Driver shared;
    shared.arena_types = 0x7;
    shared.chunk_types = 0x4;
    Expect(Arena::StartCheck(shared) == Arena::Refusal::None, "an arena that lists the import's type: it starts");
    Arena::Driver unknown;
    unknown.arena_types = ~0u;
    Expect(Arena::StartCheck(unknown) == Arena::Refusal::NoImportType, "no import type known: refused");
}

void TestImportMask() {
    const std::uint32_t nvidia_flags[] = {0, 0x1, 0x6, 0xe};
    Expect(Arena::ImportMask(0xc, nvidia_flags, 4) == 0x4, "the type the import takes: the first host-visible one");
    Arena::Driver nvidia;
    nvidia.arena_types = 0x2;
    nvidia.chunk_types = Arena::ImportMask(0xc, nvidia_flags, 4);
    Expect(Arena::StartCheck(nvidia) == Arena::Refusal::NoImportType,
           "lab: an 8 GB NVIDIA card's masks (arena 0x2, imports 0xc): refused");
    Arena::Driver amd;
    amd.arena_types = 0x7;
    amd.chunk_types = Arena::ImportMask(0x6, nvidia_flags, 4);
    Expect(Arena::StartCheck(amd) == Arena::Refusal::None, "lab: an arena listing the import's type starts");
    const std::uint32_t incoherent[] = {0x1, 0x2, 0x2};
    Expect(Arena::ImportMask(0x6, incoherent, 3) == 0,
           "lab: no host-coherent type among the pointer's: no valid type (bbhost's rule)");
    Arena::Driver loose;
    loose.arena_types = 0x7;
    loose.chunk_types = Arena::ImportMask(0x6, incoherent, 3);
    Expect(Arena::StartCheck(loose) == Arena::Refusal::NoImportType, "lab: no coherent import type: refused");
    const std::uint32_t mixed[] = {0x1, 0x2, 0x6, 0x6};
    Expect(Arena::ImportMask(0xe, mixed, 4) == 0x4,
           "lab: a host-visible type that is not coherent is passed over for the first coherent one (bbhost's find)");
    Expect(Arena::ImportType(0xe, mixed, 4, false) == 1, "lab: without the strict rule the first host-visible type, as before");
    Expect(!Arena::InPlaceAllowed(0x2, Arena::ImportMask(0xc, nvidia_flags, 4)),
           "lab: in place on an 8 GB NVIDIA card's masks: refused under the strict rule");
    Expect(Arena::InPlaceAllowed(0x7, Arena::ImportMask(0x6, nvidia_flags, 4)), "lab: in place where the arena takes the type");
    Expect(!Arena::InPlaceAllowed(0x7, 0), "lab: in place with no valid import type: refused");
    Expect(!Arena::StrictImportEnabled(nullptr) && !Arena::StrictImportEnabled("0") && Arena::StrictImportEnabled("1"),
           "LANTERN_IMPORT_STRICT is off by default");
    Expect(Arena::ImportMask(0, nvidia_flags, 4) == 0, "lab: the driver names no type for the pointer: none");
    const std::uint32_t device_only[] = {0x1, 0x1};
    Expect(Arena::ImportMask(0x3, device_only, 2) == 0, "lab: no host-visible type among the pointer's: none");
    Expect(Arena::ImportMask(0x80000000u, nvidia_flags, 4) == 0, "lab: a bit past the device's types: none");
}

int RunSuite() {
    failures = 0;
    TestWriteWindow();
    TestClassify();
    TestBudget();
    TestCensus();
    TestSwitch();
    TestStartCheck();
    TestImportMask();
    return failures;
}
}

int main() {
#ifdef LANTERN_VRAM_ARENA_MUTANTS
    int survivors = 0;
    for (int m = 0; m < int(Arena::Mutant::kCount); ++m) {
        Arena::selected_mutant = static_cast<Arena::Mutant>(m);
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("vram arena mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("vram arena mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("vram arena mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("vram arena mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("vram arena: %d failures\n", failures);
        return 1;
    }
    std::printf("vram arena: all tests passed\n");
    return 0;
#endif
}
