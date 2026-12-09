// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/frame_rate_rules.h"
#include <cmath>
#include <cstdio>
#include <iterator>
#include <limits>

namespace R = BbEngine::FrameRateRules;

namespace {
int g_failed = 0;

void Check(bool ok, const char* what) {
    if (ok) return;
    ++g_failed;
#ifndef LANTERN_FRAME_RATE_RULES_MUTANTS
    std::printf("FAIL: %s\n", what);
#else
    (void)what;
#endif
}

bool Near(float a, float b) {
    return std::fabs(a - b) <= std::max(std::fabs(a), std::fabs(b)) * 1e-4f;
}

bool Agrees(bool uncapped, float target, float measured) {
    const float pacer = R::PacerTarget(uncapped, target, 0.0f);
    const float frame = R::GameFrame(measured, pacer);
    const float main = R::MainStep(frame, pacer);
    const float world = R::WorldStep(R::WorldFollows(uncapped, true), frame, pacer);
    const float rate = R::StepRate(frame, target);
    return rate > 0.0f && Near(world, main) && Near(1.0f / rate, main);
}

void TestTarget() {
    Check(R::Target(true, 0, 0, 0) == 60.0f, "uncapped with no display refresh runs 60, as bbhost");
    Check(R::Target(true, 0, 144, 0) == 144.0f, "a custom limit sets the steps for it");
    Check(R::Target(true, 0, 45, 0) == 45.0f, "a 45 limit (Steam Deck OLED) sets the steps for 45");
    Check(R::Target(true, 0, 5000, 0) == 60.0f, "a limit past 1000 falls back to the display, or 60 without one");
    Check(R::Target(true, 0, 29, 0) == 60.0f, "a limit under 30 falls back to 60 without a display");
    Check(R::Target(true, 0, -3, 0) == 60.0f, "a negative limit falls back to 60 without a display");
    Check(R::Target(false, 120, 0, 0) == 120.0f, "a fixed rate is its own target");
    Check(R::Target(false, 7, 0, 0) == 60.0f, "an unknown fixed rate runs 60");
    Check(R::Target(true, 0, 0, 360) == 360.0f, "uncapped on a 360 Hz display sets its steps for 360");
    Check(R::Target(true, 0, 0, 480) == 480.0f, "uncapped on a 480 Hz display sets its steps for 480");
    Check(R::Target(true, 0, 0, 144) == 144.0f, "uncapped on a 144 Hz display sets its steps for 144");
    Check(R::Target(true, 0, 0, 1000) == 960.0f, "a refresh past 960 sets the steps for 960");
    Check(R::Target(true, 0, 0, 20) == 60.0f, "an unreadable refresh (under 30) falls back to 60");
    Check(R::Target(true, 0, 5000, 144) == 144.0f, "a limit past 1000 falls back to the display's refresh");
    Check(R::Target(true, 0, 72, 360) == 72.0f, "a custom limit wins over the display's refresh");
    Check(R::Target(false, 120, 0, 360) == 120.0f, "a fixed rate ignores the display's refresh");
}

void TestPresentLimit() {
    Check(R::CapsToRefresh(true, false, false, 0, 360), "uncapped Mailbox presents at most the display's refresh");
    Check(R::CapsToRefresh(true, true, false, 0, 480), "uncapped Immediate presents at most the display's refresh too");
    Check(R::CapsToRefresh(true, true, false, 1000, 480), "a limit past the refresh is lowered under Immediate");
    Check(!R::CapsToRefresh(true, true, false, 144, 480), "a limit under the refresh is kept");
    Check(!R::CapsToRefresh(true, true, true, 0, 480), "BB_CAP_TO_REFRESH=0 keeps it");
    Check(!R::CapsToRefresh(true, false, false, 0, 0), "an unreadable refresh leaves the limit");
    Check(!R::CapsToRefresh(false, false, false, 0, 360), "the fixed presets keep their own vblank");
}

void TestHighRefresh() {
    for (const unsigned hz : {360u, 480u}) {
        const float limit = R::Target(true, 0, 0, hz);
        for (const float fps : {60.0f, 144.0f, 240.0f, float(hz), 1000.0f})
            Check(Agrees(true, limit, 1.0f / fps), "high-refresh uncapped: one time, past the refresh too");
    }
}

void TestStepRate() {
    Check(R::StepRate(0.0f, 240.0f) == 0.0f, "a zero frame time gives no rate");
    Check(R::StepRate(-0.01f, 240.0f) == 0.0f, "a negative frame time gives no rate");
    Check(R::StepRate(std::numeric_limits<float>::quiet_NaN(), 240.0f) == 0.0f, "a NaN frame time gives no rate");
    Check(R::StepRate(std::numeric_limits<float>::infinity(), 240.0f) == 0.0f, "an infinite frame time gives no rate");
    Check(R::StepRate(1.0f / 500, 240.0f) == 240.0f, "500 FPS: steps never past the uncapped limit");
    Check(Near(R::StepRate(1.0f / 144, 240.0f), 144.0f), "144 FPS under the limit: steps for 144");
    Check(R::StepRate(1.0f / 20, 240.0f) == 30.0f, "20 FPS: steps never longer than 1/30");
}

void TestWorldStep() {
    for (const float shortest : {0.0f, 1.0f / 240, 1.0f / 144, 1.0f / 60})
        for (const float frame : {1.0f / 1000, 1.0f / 500, 1.0f / 240, 1.0f / 144, 1.0f / 60, 1.0f / 45, 1.0f / 20})
            Check(R::WorldStep(true, frame, shortest) == R::MainStep(frame, shortest),
                  "the physics world steps with the time the frame cave gives the characters");
    Check(R::WorldStep(false, 1.0f / 45, 0.0f) == 1.0f / 60, "the uncapped list's own room holds the world at most 1/60");
    Check(R::WorldFollows(true, true) && R::WorldFollows(false, true), "uncapped and fixed rates both follow");
    Check(!R::WorldFollows(true, false) && !R::WorldFollows(false, false), "LANTERN_FRAMERATE_WORLD_STEP=0 leaves it");
}

void TestUncapped() {
    const float open = R::Target(true, 0, 0, 0);
    for (const float fps : {60.0f, 144.0f, 240.0f, 500.0f, 1000.0f, 45.0f, 20.0f})
        Check(Agrees(true, open, 1.0f / fps), "uncapped: world, characters and steps take one time");
    for (const float fps : {60.0f, 144.0f, 500.0f, 45.0f})
        Check(Agrees(true, 144.0f, 1.0f / fps), "custom 144: one time");
    Check(Agrees(true, 45.0f, 1.0f / 45), "custom 45: the world steps with the characters");
    Check(Agrees(true, open, 0.0f), "a zero frame takes the held pace");
    for (const float fps : {60.0f, 120.0f, 500.0f})
        Check(Agrees(false, 120.0f, 1.0f / fps), "fixed 120: one time, as before");
    Check(R::PacerTarget(true, open, 0.0f) == 1.0f / open, "uncapped paces at 1/limit, not the list's 0");
    Check(R::PacerTarget(false, 120.0f, 0.0f) == 1.0f / 120, "a fixed rate's pacer target is 1/target");
    Check(R::GameFrame(1.0f / 500, R::PacerTarget(true, open, 0.0f)) == 1.0f / open, "the game waits for the limit");
}

void TestSwitching() {
    const float open = R::Target(true, 0, 0, 0);
    const float frames[] = {1.0f / 500, 1.0f / 300, 1.0f / 90, 1.0f / 500, 1.0f / 25, 1.0f / 500};
    bool capped = true, uncapped = true;
    for (const float frame : frames) {
        capped = capped && Agrees(false, 120.0f, frame);
        uncapped = uncapped && Agrees(true, open, frame);
    }
    Check(capped && uncapped, "frame rate swings: capped and uncapped keep one time on every frame");
    Check(R::PacerTarget(true, open, 0.0f) == R::PacerTarget(false, open, 0.0f),
          "uncapped at its limit paces the same as a fixed rate at that number");
}

void TestDataFrameStep() {
    for (const float rate : {60.0f, 90.0f, 120.0f, 144.0f, 240.0f, 480.0f})
        Check(R::DataFrameStep(rate) == R::kLongestStep,
              "a count of the data's 1/30 s frames, the shortest clip floors and an attack hit's lifetime keep 1/30 at every rate");
}

void TestPerFrameShares() {
    for (const float rate : {60.0f, 90.0f, 120.0f, 144.0f, 240.0f, 480.0f, 1000.0f}) {
        const float frames = rate / R::kSlowest;
        const double second = std::pow(double(R::KeptShare(R::kMomentumKept, rate)), double(frames));
        Check(std::fabs(second - double(R::kMomentumKept)) < 1e-5,
              "the momentum keeps the same share over a 30 FPS frame's time at every rate");
        Check(R::KeptShare(R::kMomentumKept, rate) > R::kMomentumKept, "a shorter frame keeps more of the momentum");
        Check(std::fabs(R::PerSecond(R::kFramesPerSecond, rate) - rate) < 1e-3f,
              "this frame's movement times the rate is the hitbox's and the targeting ring's speed a second");
    }
    Check(R::KeptShare(R::kMomentumKept, 30.0f) == R::kMomentumKept && R::PerSecond(R::kFramesPerSecond, 30.0f) == 30.0f,
          "at 30 the momentum and the per-second rates are the game's own");
}

void TestFrameTimeLoads() {
    for (const float rate : {60.0f, 90.0f, 120.0f, 144.0f, 240.0f, 480.0f, 1000.0f}) {
        const float frames = rate / R::kSlowest;
        Check(std::fabs(std::pow(double(R::WallShare(R::kWallBlocked, rate)), double(frames)) - 0.8) < 1e-5 &&
                  std::fabs(std::pow(double(R::WallShare(R::kWallFree, rate)), double(frames)) - 1.2) < 1e-5,
              "the sprint wall test's x0.8 and x1.2 a frame take the same share over a 30 FPS frame's time");
        Check(std::fabs(R::AiGcTick(rate) * frames - R::kAiGcTick) < 1e-6f,
              "the AI Lua GC timer counts down 1/30 s over a 30 FPS frame's time");
        Check(std::fabs(R::Fade(1.0f, rate) * frames - 0.05f) < 1e-6f && std::fabs(R::Fade(-1.0f, rate) * frames + 0.05f) < 1e-6f,
              "the state-table fades move 0.05 over a 30 FPS frame's time");
        Check(std::fabs(R::RemoteRate(rate) - rate) < 1e-3f,
              "remote enemies' and players' movement and a bone's impulse take this frame's distance times the rate");
        Check(std::fabs(R::YebisFrame(rate) * frames - R::kYebisFrame) < 1e-7f,
              "YEBIS's frame time is half a frame at every rate");
    }
}

void TestCharacterStep() {
    const unsigned char listed[16] = {0xc7, 0x85, 0x7c, 0xff, 0xff, 0xff, 0xcd, 0xcc, 0x4c, 0x3c, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
    unsigned char rescaled[16];
    for (int i = 0; i < 16; ++i) rescaled[i] = listed[i];
    rescaled[7] = 0x11;
    unsigned char other[16];
    for (int i = 0; i < 16; ++i) other[i] = listed[i];
    other[12] = 0xcc;
    Check(R::ListCharacterStep(listed), "the 90 list's fixed 0.0125 store is found");
    Check(R::ListCharacterStep(rescaled), "the start's rescaled store (1.125/r) is found too");
    Check(!R::ListCharacterStep(R::kCharacterStepLoad), "the game's own load of the character's frame time is left");
    Check(!R::ListCharacterStep(other), "a store without the list's nops is another patch's: left");
}

void TestAiStep() {
    Check(!R::kAiStepFromSlot, "the AI world step keeps its fixed step by default: the slot holds the eased frame time");
    unsigned char code[28];
    for (int i = 0; i < 24; ++i) code[i] = R::kAiStepCode[i];
    const auto put = [&](float step) {
        unsigned char b[4];
        __builtin_memcpy(b, &step, 4);
        for (int i = 0; i < 4; ++i) code[24 + i] = b[i];
    };
    for (const float step : {1.0f / 30, 1.0f / 60, 1.0f / 144, 1.0f / 960}) {
        put(step);
        Check(R::ListAiStep(code), "the game's, the lists' and the engine's steps are found");
    }
    put(0.0f);
    Check(!R::ListAiStep(code), "a zero step is another patch's: left");
    put(0.1f);
    Check(!R::ListAiStep(code), "a step past 1/30 is another patch's: left");
    put(1.0f / 30);
    code[3] ^= 0xff;
    Check(!R::ListAiStep(code), "another lea is not the game's code: left");
}

int RunSuite() {
    g_failed = 0;
    TestTarget();
    TestStepRate();
    TestCharacterStep();
    TestDataFrameStep();
    TestPerFrameShares();
    TestFrameTimeLoads();
    TestAiStep();
    TestPresentLimit();
    TestHighRefresh();
    TestWorldStep();
    TestUncapped();
    TestSwitching();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_FRAME_RATE_RULES_MUTANTS
    const char* names[] = {"",
                           "any limit taken",
                           "no 1/30 floor on the steps",
                           "no limit on the step rate",
                           "uncapped keeps the list's world step",
                           "no shortest world step",
                           "uncapped keeps the list's no-wait pace",
                           "the display's refresh ignored",
                           "no 960 ceiling on the refresh",
                           "Immediate presents not capped",
                           "any store after the head taken for the list's",
                           "the data's 1/30 s frames follow the rate",
                           "any AI step immediate taken",
                           "the momentum kept a frame as at 30",
                           "the per-second rates held at the list's 60",
                           "uncapped without a refresh at the highest refresh",
                           "the sprint wall test's shares kept a frame",
                           "the AI Lua GC timer a frame",
                           "the fades a frame",
                           "remote movement and the bone impulse held at 30",
                           "YEBIS's frame time held at 1/60"};
    static_assert(std::size(names) == R::kMutants + 1);
    int survivors = 0;
    for (int m = 0; m <= R::kMutants; ++m) {
        R::g_mutant = m;
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("frame-rate-rules mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("frame-rate-rules mutants: mutant %d (%s) survived\n", m, names[m]);
            ++survivors;
        } else {
            std::printf("frame-rate-rules mutants: mutant %d (%s) caught by %d checks\n", m, names[m], found);
        }
    }
    if (survivors) return 1;
    std::printf("frame-rate-rules mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("frame-rate-rules: %d failures\n", g_failed);
        return 1;
    }
    std::printf("frame-rate-rules: all tests passed\n");
    return 0;
#endif
}
