// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/scissor_area.h"
#include <cstdint>
#include <cstdio>
#include <iterator>

namespace S = BbEngine::ScissorArea;

namespace {
int g_failed = 0;

void Check(bool ok, const char* what) {
    if (ok) return;
    ++g_failed;
#ifndef LANTERN_SCISSOR_AREA_MUTANTS
    std::printf("FAIL: %s\n", what);
#else
    (void)what;
#endif
}

bool Same(const S::Rect& a, std::int32_t x, std::int32_t y, std::uint32_t w, std::uint32_t h) {
    return a.x == x && a.y == y && a.width == w && a.height == h;
}

bool Inside(const S::Rect& r, std::uint32_t w, std::uint32_t h) {
    return r.x >= 0 && r.y >= 0 && std::uint64_t(r.x) + r.width <= w && std::uint64_t(r.y) + r.height <= h;
}

void TestSceneDepth() {
    const S::Rect full = S::Clamp({0, 0, 1920, 1080}, 852, 480);
    Check(Same(full, 0, 0, 852, 480), "a 1920x1080 scissor over the 852x480 D32S8 pass stops at the pass's last row and column");
    Check(Inside(full, 852, 480), "no fragment of it reaches past the 852x480 depth image");
    const S::Rect taller = S::Clamp({0, 0, 852, 544}, 852, 480);
    Check(Same(taller, 0, 0, 852, 480), "a scissor 64 rows taller than the pass is cut to its 480 rows");
    const S::Rect wider = S::Clamp({0, 0, 896, 480}, 852, 480);
    Check(Same(wider, 0, 0, 852, 480), "a scissor of the padded 896 pitch is cut to the 852 columns");
}

void TestFullScissor() {
    const S::Rect ui = S::Clamp({0, 0, 16384, 16384}, 1280, 720);
    Check(Same(ui, 0, 0, 1280, 720), "the 16384 full scissor of a UI pass is the pass itself");
}

void TestUnchangedInside() {
    Check(Same(S::Clamp({10, 20, 100, 50}, 852, 480), 10, 20, 100, 50), "a scissor inside the pass is kept as it is");
    Check(Same(S::Clamp({0, 0, 852, 480}, 852, 480), 0, 0, 852, 480), "a scissor of exactly the pass is kept");
}

void TestOffsets() {
    const S::Rect left = S::Clamp({-16, -8, 100, 100}, 852, 480);
    Check(Same(left, 0, 0, 84, 92), "a scissor starting left of and above the pass starts at 0, 0 and keeps its far edges");
    const S::Rect past = S::Clamp({900, 500, 64, 64}, 852, 480);
    Check(past.width == 0 && past.height == 0 && Inside(past, 852, 480), "a scissor wholly past the pass draws nothing");
    const S::Rect edge = S::Clamp({800, 470, 100, 100}, 852, 480);
    Check(Same(edge, 800, 470, 52, 10), "a scissor over the corner keeps the part inside");
}

int RunSuite() {
    g_failed = 0;
    TestSceneDepth();
    TestFullScissor();
    TestUnchangedInside();
    TestOffsets();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_SCISSOR_AREA_MUTANTS
    static const char* names[] = {"none", "right edge unclamped", "bottom edge unclamped", "negative offsets kept",
                                  "width runs to the pass edge", "height taken from the scissor"};
    static_assert(std::size(names) == S::kMutants + 1);
    int survivors = 0;
    for (int m = 0; m <= S::kMutants; ++m) {
        S::g_mutant = m;
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("scissor area mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("scissor area mutants: mutant %d (%s) survived\n", m, names[m]);
            ++survivors;
        } else {
            std::printf("scissor area mutants: mutant %d (%s) caught by %d checks\n", m, names[m], found);
        }
    }
    if (survivors) return 1;
    std::printf("scissor area mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("scissor area: %d failures\n", g_failed);
        return 1;
    }
    std::printf("scissor area: all tests passed\n");
    return 0;
#endif
}
