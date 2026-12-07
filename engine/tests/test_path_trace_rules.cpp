// SPDX-License-Identifier: GPL-3.0-or-later
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <limits>

#include "gpu/shadps4/video_core/renderer_vulkan/path_trace_rules.h"

namespace {
namespace P = Vulkan::PathTrace;
int g_failed = 0;

void Expect(bool ok, [[maybe_unused]] const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_PATH_TRACE_RULES_MUTANTS
        std::printf("FAILED: %s\n", what);
#endif
    }
}

void TestOn() {
    Expect(P::On(true, false), "path tracing on and not blocked runs");
    Expect(!P::On(true, true), "safe mode blocks path tracing");
    Expect(!P::On(false, false) && !P::On(false, true), "path tracing off stays off");
}

void TestGameLights() {
    Expect(P::GameLights(true, false, false), "the game lights switch feeds the list on its own");
    Expect(P::GameLights(false, true, false), "path tracing feeds the list without the switch");
    Expect(!P::GameLights(false, true, true), "blocked path tracing does not feed the list");
    Expect(!P::GameLights(false, false, false), "neither asks, no feed");
}

void TestEnter() {
    Expect(P::Enter(true, false), "GI alone enters the bounce");
    Expect(P::Enter(false, true), "the ray scene alone enters the bounce with GI off");
    Expect(!P::Enter(false, false), "nothing on, no bounce");
}

void TestStrength() {
    Expect(P::GiStrength(3.0f) == 3.0f, "a strength in range stays");
    Expect(P::GiStrength(-1.0f) == 0.0f, "a negative strength is zero");
    Expect(P::GiStrength(20.0f) == P::GiStrengthMax, "a strength above the range is the maximum");
    Expect(P::GiStrength(std::numeric_limits<float>::quiet_NaN()) == 0.0f, "a NaN strength is zero");
    Expect(P::GiStrength(std::numeric_limits<float>::infinity()) == 0.0f, "an infinite strength is zero");
}

void TestChoose() {
    for (const float strength : {0.0f, 2.5f, 6.0f, 11.0f, 30.0f}) {
        const auto path = P::Choose(false, true, true, true, strength);
        Expect(path.run && path.path, "path tracing with rays runs the path bounce even with GI off");
        Expect(path.history == (P::HistoryValid | P::HistoryPath), "the path bounce sets the path bit and keeps the history bit");
        Expect(path.strength == P::PathStrength, "the path bounce does not follow the ini's indirect strength");
        Expect(path.feedback == P::PathFeedback, "the path bounce feeds back fully");
    }
    const auto first = P::Choose(true, true, true, false, 6.0f);
    Expect(first.path && first.history == P::HistoryPath, "the first path frame has the path bit and no history");

    const auto normal = P::Choose(true, false, true, true, 2.5f);
    Expect(normal.run && !normal.path, "ray traced lighting alone runs the normal bounce");
    Expect(normal.history == P::HistoryValid, "the normal bounce has no path bit");
    Expect(normal.strength == P::BounceScale * 2.5f, "the normal bounce follows the ini's indirect strength");
    Expect(normal.feedback == P::BounceFeedback, "the normal bounce keeps its feedback");
    Expect(P::Choose(true, false, true, true, 20.0f).strength == P::BounceScale * P::GiStrengthMax,
           "the normal bounce clamps the ini's strength");

    const auto no_rays = P::Choose(true, true, false, true, 2.5f);
    Expect(no_rays.run && !no_rays.path, "path tracing without the ray scene falls back to screen-space GI");
    Expect(no_rays.history == P::HistoryValid && no_rays.strength == P::BounceScale * 2.5f,
           "the fallback is the plain GI");
    Expect(!P::Choose(false, true, false, true, 6.0f).run, "path tracing without rays and GI off runs nothing");
    Expect(!P::Choose(false, false, false, true, 6.0f).run, "nothing on runs nothing");
    const auto rt_only = P::Choose(false, false, true, false, 6.0f);
    Expect(rt_only.run && !rt_only.path && rt_only.history == 0u, "ray traced lighting with GI off runs the normal bounce");
    Expect((P::Choose(false, true, true, true, 6.0f, false, true).history & P::HistoryMoreRays) != 0,
           "LANTERN_RT_PATH_SAMPLES gives the path bounce more rays");
    Expect((P::Choose(false, false, true, true, 6.0f, false, true).history & P::HistoryMoreRays) == 0,
           "ray tracing alone keeps its bounce rays");
}

void TestBounceLights() {
    const auto lit = P::Choose(false, true, true, true, 6.0f, true);
    Expect(lit.lights && lit.history == (P::HistoryValid | P::HistoryPath | P::HistoryLights),
           "the path bounce with light sampling sets its bit");
    const auto normal = P::Choose(true, false, true, true, 6.0f, true);
    Expect(!normal.lights && (normal.history & P::HistoryLights) == 0u, "the normal bounce never samples lights");
    Expect(!P::Choose(true, true, false, true, 6.0f, true).lights, "without rays no light is sampled");
    Expect(!P::Choose(false, true, true, true, 6.0f, false).lights, "the switch off keeps the path bounce as it was");
    Expect(P::RejectsMotion(lit.history), "light sampling always rejects history on motion");
    Expect(P::RejectsMotion(P::HistoryMotion) && !P::RejectsMotion(P::HistoryPath | P::HistoryValid),
           "object vectors reject on motion, the plain path bounce as before");
    Expect(P::MotionKeep(0.0f) == 1.0f && std::abs(P::MotionKeep(24.0f) - 0.5f) < 1e-6f &&
               P::MotionKeep(200.0f) == P::MotionKeepFloor,
           "history kept falls with motion down to its floor");
}

void TestBounceHit() {
    using H = P::HitLight;
    Expect(P::BounceHit(true, true, true, true) == H::Screen, "a hit seen on screen takes its lit colour, never traced light too");
    Expect(P::BounceHit(true, false, true, true) == H::Traced && P::BounceHit(false, false, true, true) == H::Traced,
           "a hit hidden or off screen is lit by sampled lights");
    Expect(P::BounceHit(false, false, false, true) == H::Fallback && P::BounceHit(true, false, false, true) == H::None,
           "without light sampling the path bounce keeps its old fallback");
    Expect(P::BounceHit(false, false, false, false) == H::None && P::BounceHit(true, true, false, false) == H::Screen,
           "the normal bounce is unchanged");
}

int RunSuite() {
    g_failed = 0;
    TestOn();
    TestEnter();
    TestGameLights();
    TestStrength();
    TestChoose();
    TestBounceLights();
    TestBounceHit();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_PATH_TRACE_RULES_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= P::kMutants; ++m) {
        P::g_mutant = m;
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("path trace rules mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m && !found) {
            std::printf("path trace rules mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) {
        return 1;
    }
    std::printf("path trace rules mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("path trace rules: %d checks failed\n", g_failed);
        return 1;
    }
    std::printf("path trace rules: all tests passed\n");
    return 0;
#endif
}
