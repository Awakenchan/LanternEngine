// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdint>
#include <cstdio>

#include "gpu/shadps4/video_core/renderer_vulkan/rt_live_rules.h"

namespace {
namespace L = Vulkan::RtLive;
int g_failed = 0;

void Expect(bool ok, [[maybe_unused]] const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_RT_LIVE_MUTANTS
        std::printf("FAILED: %s\n", what);
#endif
    }
}

void TestSceneWanted() {
    Expect(L::SceneWanted(true, false, false), "ray traced lighting wants the scene");
    Expect(L::SceneWanted(false, true, false), "path tracing wants the scene");
    Expect(!L::SceneWanted(false, true, true), "blocked path tracing alone does not want the scene");
    Expect(L::SceneWanted(true, true, true), "ray traced lighting wants the scene while path tracing is blocked");
    Expect(!L::SceneWanted(false, false, false), "nothing on wants nothing");
}

L::Action Step(L::State& s, bool wanted, bool released = true) {
    return L::Next(s, wanted, true, released);
}

void TestOnAtOnce() {
    L::State s;
    Expect(Step(s, true) == L::Action::Enable, "turning on enables at the first frame boundary");
    L::Enabled(s, true);
    Expect(s.enabled && s.capturing, "a good enable is enabled and capturing");
    Expect(Step(s, true) == L::Action::None, "an enabled scene that stays wanted does nothing");
}

void TestUnavailable() {
    L::State s;
    for (int i = 0; i < 4; ++i) {
        Expect(L::Next(s, true, false, true) == L::Action::None, "an unavailable scene is never enabled");
    }
}

void HoldThenStop(L::State& s) {
    for (std::uint32_t i = 1; i < L::OffHoldFrames; ++i) {
        Expect(Step(s, false) == L::Action::None, "turning off waits out the hold");
    }
    Expect(Step(s, false) == L::Action::StopCapture, "after the hold the capture stops first");
    L::CaptureStopped(s);
}

void TestOffHold() {
    L::State s;
    Step(s, true);
    L::Enabled(s, true);
    HoldThenStop(s);
    Expect(s.enabled && !s.capturing, "the scene stays while the capture drains");
    for (std::uint32_t i = 1; i < L::DrainFrames; ++i) {
        Expect(Step(s, false) == L::Action::None, "the scene is kept for the drain frames");
    }
    Expect(Step(s, false) == L::Action::Disable, "the scene goes after the drain");
    L::Disabled(s);
    Expect(!s.enabled, "a disabled scene is not enabled");
    Expect(Step(s, false) == L::Action::None, "a disabled scene that stays unwanted does nothing");
    Expect(Step(s, true) == L::Action::Enable, "a disabled scene enables again when wanted");
}

void TestDrain() {
    L::State s;
    Step(s, true);
    L::Enabled(s, true);
    HoldThenStop(s);
    for (int i = 0; i < 10; ++i) {
        Expect(Step(s, false, false) == L::Action::None, "the scene stays until stage A lets go of the capture");
    }
    Expect(Step(s, false, true) == L::Action::None, "the first frame after the release still keeps the scene");
    Expect(Step(s, false, true) == L::Action::Disable, "the scene goes once the release has held");
    L::State back;
    Step(back, true);
    L::Enabled(back, true);
    HoldThenStop(back);
    Expect(Step(back, true) == L::Action::ResumeCapture, "turning on during the drain resumes the capture");
    L::CaptureResumed(back);
    Expect(back.capturing && Step(back, true) == L::Action::None, "a resumed scene stays");
}

void TestDoubleToggle() {
    L::State s;
    Step(s, true);
    L::Enabled(s, true);
    for (std::uint32_t i = 1; i < L::OffHoldFrames; ++i) {
        Step(s, false);
    }
    Expect(Step(s, true) == L::Action::None, "turning back on inside the hold keeps the scene");
    HoldThenStop(s);
}

void TestRetry() {
    L::State s;
    Expect(Step(s, true) == L::Action::Enable, "the first enable is asked for");
    L::Enabled(s, false);
    Expect(!s.enabled, "a failed enable is not enabled");
    std::uint32_t frames = 0;
    L::Action action = L::Action::None;
    while (action == L::Action::None && frames < 2 * L::RetryFrames) {
        action = Step(s, true);
        ++frames;
    }
    Expect(action == L::Action::Enable, "a failed enable is tried again");
    Expect(frames == L::RetryFrames, "the retry waits exactly its frames");
    L::Enabled(s, true);
    Expect(s.retry_wait == 0 && s.failures == 0, "a good enable clears the wait and the failures");
}

void TestBackOff() {
    L::State s;
    L::Enabled(s, false);
    Expect(s.retry_wait == L::RetryFrames, "the first failure waits the base frames");
    L::Enabled(s, false);
    Expect(s.retry_wait == 2 * L::RetryFrames, "the second failure waits twice as long");
    L::Enabled(s, false);
    L::Enabled(s, false);
    Expect(s.failures == L::MaxEnableFailures && s.retry_wait == L::NoRetry, "after the cap it stops trying");
    for (int i = 0; i < 1000; ++i) {
        Expect(Step(s, true) == L::Action::None, "a capped scene is not tried again while wanted");
    }
    Expect(Step(s, false) == L::Action::None, "turning it off does nothing");
    Expect(s.failures == 0 && s.retry_wait == 0, "turning it off clears the failures");
    Expect(Step(s, true) == L::Action::Enable, "turning it on again tries at once");
    L::Enabled(s, false);
    Expect(s.retry_wait == L::RetryFrames, "after a fresh start the back-off starts over");
}

void TestPlainWhileCompiling() {
    Expect(!L::PlainWhileCompiling(true, true), "a compiled capture pipeline is always used");
    Expect(!L::PlainWhileCompiling(true, false), "a compiled capture pipeline is used with no plain one");
    Expect(L::PlainWhileCompiling(false, true), "a compiling capture pipeline gives way to its compiled plain one");
    Expect(!L::PlainWhileCompiling(false, false), "with no compiled plain pipeline the capture one is kept");
}

void TestBindable() {
    Expect(L::CaptureBindable(false, false), "a plain pipeline needs no capture set");
    Expect(L::CaptureBindable(true, true), "a capture pipeline with its set draws");
    Expect(!L::CaptureBindable(true, false), "a capture pipeline without its set does not draw");
}

int RunSuite() {
    g_failed = 0;
    TestSceneWanted();
    TestOnAtOnce();
    TestUnavailable();
    TestOffHold();
    TestDoubleToggle();
    TestRetry();
    TestBackOff();
    TestDrain();
    TestPlainWhileCompiling();
    TestBindable();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_RT_LIVE_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= L::kMutants; ++m) {
        L::g_mutant = m;
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("rt live rules mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m && !found) {
            std::printf("rt live rules mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) {
        return 1;
    }
    std::printf("rt live rules mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("rt live rules: %d checks failed\n", g_failed);
        return 1;
    }
    std::printf("rt live rules: all tests passed\n");
    return 0;
#endif
}
