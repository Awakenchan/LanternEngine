// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/proof_box.h"
#include <cstdio>
#include <cstring>

namespace P = BbEngine::ProofBox;
using i64 = std::int64_t;


namespace {
int g_failed = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAILED: %s\n", what);
        ++g_failed;
    }
}

constexpr i64 kMs = 1000000;
constexpr i64 kFrame = 16 * kMs;

enum class Mode : std::uint8_t { Off, On, Compare };

P::Box Boxed(double budget) {
    P::Box box;
    box.budget = budget;
    return box;
}

void TestWaitsForWorld() {
    P::Box box = Boxed(1.0);
    i64 now = 0;
    for (int i = 0; i < 100; ++i) Check(P::Step(box, false, now += kFrame) == P::Event::None, "title and loading frames do not open it");
    Check(box.phase == P::Phase::Waiting && box.counted == 0, "nothing counted before the first in-game frame");
    Check(P::Step(box, true, now += kFrame) == P::Event::Opened, "the first in-game frame opens it");
    Check(box.counted == 0, "the opening frame starts the clock");
}

void TestLoadingNotCounted() {
    P::Box box = Boxed(100.0);
    i64 now = 0;
    P::Step(box, true, now);
    P::Step(box, true, now += kFrame);
    const double before = box.counted;
    for (int i = 0; i < 50; ++i) P::Step(box, false, now += kFrame);
    Check(box.counted == before, "loading-screen frames are not counted");
    P::Step(box, true, now += 10000 * kMs);
    Check(box.counted == before, "the first frame back in game does not count the loading time");
    P::Step(box, true, now += kFrame);
    Check(box.counted > before, "in-game frames count again after a load");
}

void TestStallsCapped() {
    P::Box box = Boxed(100.0);
    i64 now = 0;
    P::Step(box, true, now);
    P::Step(box, true, now += 5000 * kMs);
    Check(box.counted <= P::kLongestFrameSeconds + 1e-9, "a stalled frame counts at most the longest frame");
}

void TestCloses() {
    P::Box box = Boxed(1.0);
    i64 now = 0;
    P::Step(box, true, now);
    int frames = 0;
    P::Event last = P::Event::None;
    while (frames < 1000 && (last = P::Step(box, true, now += kFrame)) == P::Event::None) ++frames;
    Check(last == P::Event::Closed, "it closes once the budget is counted");
    Check(frames + 1 == 63, "1 s of 16 ms frames closes on the 63rd counted frame");
    Check(box.phase == P::Phase::Closed, "closed is a phase");
    Check(P::Step(box, true, now += kFrame) == P::Event::None, "closed stays closed and says so once");
    P::Box open = Boxed(0.0);
    P::Step(open, true, 0);
    for (int i = 1; i < 20000; ++i) Check(P::Step(open, true, i * kFrame) == P::Event::None, "budget 0 compares for the whole session");
    Check(open.phase == P::Phase::Open, "budget 0 never closes");
}

void TestEffective() {
    Check(P::Effective(Mode::Compare, false) == Mode::Compare, "=2 compares while the window is open");
    Check(P::Effective(Mode::Compare, true) == Mode::On, "=2 takes the =1 path once the window closed");
    Check(P::Effective(Mode::On, true) == Mode::On && P::Effective(Mode::Off, true) == Mode::Off, "=1 and =0 are left alone");
    Check(P::Effective(Mode::On, false) == Mode::On && P::Effective(Mode::Off, false) == Mode::Off, "=1 and =0 are left alone before");
}

void TestJudge() {
    Check(P::Judge(P::kMinChecked, 0) == P::Verdict::Proven, "enough checks and no difference is proven");
    Check(P::Judge(P::kMinChecked * 100, 1) == P::Verdict::Differs, "one difference fails");
    Check(P::Judge(5, 1) == P::Verdict::Differs, "a difference fails even with few checks");
    Check(P::Judge(P::kMinChecked - 1, 0) == P::Verdict::Unchecked, "too few checks prove nothing");
    char line[256];
    const char name[] = "constant skip";
    P::FormatStep(line, sizeof line, name, sizeof name - 1, 5000, 0, 180.0);
    Check(std::strcmp(line, "Proof constant skip (=2, compare window 180 s in game): PROVEN, 0 differences; checked 5000, differ 0") == 0,
          "the step line reads as documented");
    const char dispatch[] = "dispatch images";
    P::FormatStep(line, sizeof line, dispatch, sizeof dispatch - 1, 0, 0, 180.0, "every binding served by the binding memo");
    Check(std::strcmp(line, "Proof dispatch images (=2, compare window 180 s in game): NOT PROVEN, too few checks (every binding "
                            "served by the binding memo); checked 0, differ 0") == 0,
          "an unchecked step says why it has no checks");
    P::FormatStep(line, sizeof line, name, sizeof name - 1, 5000, 0, 180.0, "every binding served by the binding memo");
    Check(std::strstr(line, "binding memo") == nullptr, "a proven step carries no reason for missing checks");
    P::FormatStep(line, sizeof line, name, sizeof name - 1, 5000, 2, 180.0, "every binding served by the binding memo");
    Check(std::strstr(line, "binding memo") == nullptr, "nor does a step that differs");
    char tiny[12];
    const std::size_t used = P::FormatStep(tiny, sizeof tiny, name, sizeof name - 1, 5000, 3, 180.0);
    Check(used < sizeof tiny && tiny[used] == '\0', "a short buffer is cut and terminated");
}

int RunSuite() {
    g_failed = 0;
    TestWaitsForWorld();
    TestLoadingNotCounted();
    TestStallsCapped();
    TestCloses();
    TestEffective();
    TestJudge();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_PROOF_BOX_MUTANTS
    using P::Mutant;
    int survivors = 0;
    for (int m = 0; m < static_cast<int>(Mutant::kCount); ++m) {
        P::selected_mutant = static_cast<Mutant>(m);
        const int found = RunSuite();
        if (m == static_cast<int>(Mutant::None)) {
            if (found) {
                std::printf("proof box mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("proof box mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("proof box mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("proof box mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("proof box: %d failures\n", g_failed);
        return 1;
    }
    std::printf("proof box: all tests passed\n");
    return 0;
#endif
}
