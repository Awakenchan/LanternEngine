// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/camera_timing_rules.h"
#include <cmath>
#include <cstdio>
#include <iterator>

namespace R = BbEngine::CameraTimingRules;

namespace {
int g_failed = 0;

void Check(bool ok, [[maybe_unused]] const char* what) {
    if (ok) return;
    ++g_failed;
#ifndef LANTERN_CAMERA_TIMING_MUTANTS
    std::printf("FAIL: %s\n", what);
#endif
}

double LeftAfterSecond(float rate, float fps) { return std::pow(1.0 - double(rate), double(fps)); }

void TestForFrame() {
    for (const float rate : {0.05f, 0.1f, 0.3f, 0.6f}) {
        const double at30 = LeftAfterSecond(rate, 30.0f);
        for (const float fps : {60.0f, 90.0f, 120.0f, 144.0f, 240.0f}) {
            const float step = R::ForFrame(rate, 1.0f / fps);
            Check(std::fabs(LeftAfterSecond(step, fps) - at30) < 1e-4, "a chase leaves the same share a second at every rate");
            Check(step < rate, "a shorter frame chases less of the way");
        }
        Check(R::ForFrame(rate, R::kGameStep) == rate, "at 30 a chase is the game's own");
        Check(R::ForFrame(rate, 0.1f) == rate, "a frame past 1/30 keeps the game's chase");
    }
    Check(R::ForFrame(1.0f, 1.0f / 120) == 1.0f && R::ForFrame(0.0f, 1.0f / 120) == 0.0f,
          "a full or no chase stays as it is");
}

void TestWantedChase() {
    for (const float weight : {0.0f, 0.02f, 0.05f, 0.1f}) {
        const float target = 0.05f;
        const float raised = target + (1.0f - target) * weight;
        const double at30 = LeftAfterSecond(raised, 30.0f);
        for (const float fps : {60.0f, 120.0f, 240.0f}) {
            Check(std::fabs(LeftAfterSecond(R::WantedChase(target, weight, 1.0f / fps), fps) / at30 - 1.0) < 1e-3,
                  "the wanted point's chase, raised by the follow weight, leaves the same share a second at every rate");
        }
    }
    Check(R::WantedChase(0.2f, 1.0f, 1.0f / 120) == 1.0f, "a full follow weight keeps up fully");
}

void TestLive() {
    Check(R::Applied(false, 0.3f, 1.0f / 120) == 0.3f, "switched off in the menu: the game's own chase");
    Check(R::Applied(true, 0.3f, 1.0f / 120) == R::ForFrame(0.3f, 1.0f / 120), "switched on: the frame's chase");
}

int RunSuite() {
    g_failed = 0;
    TestForFrame();
    TestWantedChase();
    TestLive();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_CAMERA_TIMING_MUTANTS
    const char* names[] = {"", "the chase kept a frame as at 30", "the frames a step counted the wrong way",
                           "the wanted point converted before the follow weight", "the menu's off ignored"};
    static_assert(std::size(names) == R::kMutants + 1);
    int survivors = 0;
    for (int m = 0; m <= R::kMutants; ++m) {
        R::g_mutant = m;
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("camera-timing-rules mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
            continue;
        }
        if (!found) {
            std::printf("camera-timing-rules mutant %d survived: %s\n", m, names[m]);
            ++survivors;
        }
    }
    if (survivors) return 1;
    std::printf("camera-timing-rules mutants: all %d caught\n", R::kMutants);
    return 0;
#else
    const int failed = RunSuite();
    if (failed) return 1;
    std::printf("camera-timing-rules: chases per second at every rate, the wanted point after its follow weight, the menu's switch\n");
    return 0;
#endif
}
