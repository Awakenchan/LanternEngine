// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/gx_whole_proof.h"
#include <cstdio>
#include <cstring>

namespace P = BbEngine::GxWholeProof;
using BbEngine::GxWhole::Mode;
using u32 = std::uint32_t;

namespace {
int g_failed = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAILED: %s\n", what);
        ++g_failed;
    }
}

P::Totals Clean() {
    P::Totals t;
    t.covered = P::kMinCovered;
    for (auto& part : t.parts) part.checked = P::kMinChecked;
    return t;
}

bool Is(Mode mode, const P::Totals& t, P::Verdict verdict, u32 part = P::kParts) {
    const P::Judged judged = P::Judge(mode, t);
    return judged.verdict == verdict && judged.part == part;
}

void TestProven() {
    Check(Is(Mode::Compare, Clean(), P::Verdict::Proven), "a long compare run with every part checked and 0 differences is proven");
}

void TestDiffers() {
    for (u32 p = 0; p < P::kParts; ++p) {
        P::Totals t = Clean();
        t.parts[p].differ = 1;
        Check(Is(Mode::Compare, t, P::Verdict::Differs, p), "one difference in any part fails the proof and names that part");
        Check(Is(Mode::Feed, t, P::Verdict::Differs, p), "a difference found by the sample is reported at =1 too");
    }
    P::Totals t = Clean();
    t.parts[1].differ = 3;
    t.parts[4].differ = 1;
    Check(Is(Mode::Compare, t, P::Verdict::Differs, 1), "the first differing part is named");
    t = Clean();
    t.turned_off = true;
    Check(Is(Mode::Compare, t, P::Verdict::Differs), "a record path that turned itself off is no proof");
}

void TestNotEnough() {
    P::Totals t = Clean();
    t.covered = P::kMinCovered - 1;
    Check(Is(Mode::Compare, t, P::Verdict::Short), "a run under the covered-draw floor is too short");
    for (u32 p = 0; p < P::kParts; ++p) {
        t = Clean();
        t.parts[p].checked = P::kMinChecked - 1;
        Check(Is(Mode::Compare, t, P::Verdict::Unchecked, p), "a part checked under the floor leaves the proof open and is named");
    }
}

void TestModes() {
    Check(Is(Mode::Off, Clean(), P::Verdict::Off), "off is off");
    P::Totals t = Clean();
    t.parts[0].differ = 1;
    Check(Is(Mode::Off, t, P::Verdict::Off), "off judges nothing");
    Check(Is(Mode::Feed, Clean(), P::Verdict::Sampled), "=1 compares a sample and proves nothing");
}

void TestFormat() {
    char line[1024];
    P::FormatLine(line, sizeof line, Mode::Compare, Clean(), "compare window");
    Check(std::strstr(line, "GX whole proof (LANTERN_GX_WHOLE=2, compare window): PROVEN, 0 differences") == line, "the proven line starts as documented");
    Check(std::strstr(line, "index binds 1000 checked 0 differ") != nullptr, "every part is listed with its counts");
    P::Totals t = Clean();
    t.parts[2].differ = 5;
    P::FormatLine(line, sizeof line, Mode::Compare, t, "so far");
    Check(std::strstr(line, "DIFFERS in targets") != nullptr, "a difference names its part");
    P::FormatLine(line, sizeof line, Mode::Off, t, "so far");
    Check(std::strcmp(line, "GX whole proof (LANTERN_GX_WHOLE=0, so far): off") == 0, "off prints one word");
    char tiny[16];
    const std::size_t used = P::FormatLine(tiny, sizeof tiny, Mode::Compare, t, "so far");
    Check(used < sizeof tiny && tiny[used] == '\0', "a short buffer is cut and terminated");
}

int RunSuite() {
    g_failed = 0;
    TestProven();
    TestDiffers();
    TestNotEnough();
    TestModes();
    TestFormat();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_GX_PROOF_MUTANTS
    using P::Mutant;
    int survivors = 0;
    for (int m = 0; m < static_cast<int>(Mutant::kCount); ++m) {
        P::selected_mutant = static_cast<Mutant>(m);
        const int found = RunSuite();
        if (m == static_cast<int>(Mutant::None)) {
            if (found) {
                std::printf("gx whole proof mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("gx whole proof mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("gx whole proof mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("gx whole proof mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("gx whole proof: %d failures\n", g_failed);
        return 1;
    }
    std::printf("gx whole proof: all tests passed\n");
    return 0;
#endif
}
