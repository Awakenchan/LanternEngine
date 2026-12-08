// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/input/overlay_hold.h"
#include <cstdint>
#include <cstdio>
#include <iterator>

namespace {
int g_failed = 0;

constexpr std::uint32_t kCircle = 0x2000, kCross = 0x4000, kR1 = 0x800, kR2 = 0x200, kUp = 0x10;
constexpr std::uint64_t kMs = 1000;

void Check(bool ok, const char* what) {
    if (ok) return;
    ++g_failed;
#ifndef LANTERN_OVERLAY_HOLD_MUTANTS
    std::printf("FAIL: %s\n", what);
#else
    (void)what;
#endif
}

std::uint32_t Step(OverlayHold& h, int captured, std::uint64_t now_us, std::uint32_t buttons, OverlayHoldChange* change = nullptr) {
    const OverlayHoldChange c = overlay_hold_step(&h, captured, now_us, &buttons);
    if (change) *change = c;
    return buttons;
}

void TestCaptureEmptiesThePad() {
    OverlayHold h{};
    OverlayHoldChange change = OVERLAY_HOLD_SAME;
    Check(Step(h, 0, 0, kCross, &change) == kCross && change == OVERLAY_HOLD_SAME, "with no overlay the pad passes untouched");
    Check(Step(h, 1, 10 * kMs, kCross | kR1, &change) == 0 && change == OVERLAY_HOLD_TAKEN, "the overlay taking input empties the pad once");
    Check(Step(h, 1, 20 * kMs, kCross, &change) == 0 && change == OVERLAY_HOLD_SAME, "and keeps it empty without a second report");
}

void TestHeldButtonsWaitForRelease() {
    OverlayHold h{};
    Step(h, 1, 0, 0);
    OverlayHoldChange change = OVERLAY_HOLD_SAME;
    Check(Step(h, 0, 10 * kMs, kCross, &change) == 0 && change == OVERLAY_HOLD_RELEASED, "the key that closed the menu does not reach the game");
    Check(h.latched == kCross, "the closing key is the one latched");
    Check(Step(h, 0, 20 * kMs, kCross, &change) == 0 && change == OVERLAY_HOLD_SAME, "still held, still kept from the game, released once");
    Check(Step(h, 0, 30 * kMs, 0) == 0 && h.latched == 0, "let go, the latch is gone");
    Check(Step(h, 0, 40 * kMs, kCross) == kCross, "the next press of that key reaches the game");
}

void TestOtherButtonsPassAtOnce() {
    OverlayHold h{};
    Step(h, 1, 0, 0);
    Step(h, 0, 10 * kMs, kCircle);
    Check(Step(h, 0, 20 * kMs, kCircle | kR1) == kR1, "a toggled sprint held through the menu does not block the attack");
    Check(Step(h, 0, 30 * kMs, kCircle | kR1 | kUp) == (kR1 | kUp), "nor any other new press");
}

void TestLatchEndsAfterTheLimit() {
    OverlayHold h{};
    Step(h, 1, 0, 0);
    Step(h, 0, 100 * kMs, kCircle);
    Check(Step(h, 0, 100 * kMs + OVERLAY_HOLD_MAX_US - 1, kCircle) == 0, "a toggled sprint stays latched just before the limit");
    Check(Step(h, 0, 100 * kMs + OVERLAY_HOLD_MAX_US, kCircle) == kCircle, "and reaches the game at the limit without being let go");
}

void TestReleasedBitDoesNotComeBack() {
    OverlayHold h{};
    Step(h, 1, 0, 0);
    Step(h, 0, 10 * kMs, kCross | kCircle);
    Check(Step(h, 0, 20 * kMs, kCircle) == 0 && h.latched == kCircle, "letting go of one latched key drops only it");
    Check(Step(h, 0, 30 * kMs, kCircle | kCross) == kCross, "pressing it again passes while the other stays latched");
}

void TestReopenStartsClean() {
    OverlayHold h{};
    Step(h, 1, 0, 0);
    Step(h, 0, 10 * kMs, kCross);
    OverlayHoldChange change = OVERLAY_HOLD_SAME;
    Check(Step(h, 1, 20 * kMs, kCross, &change) == 0 && change == OVERLAY_HOLD_TAKEN, "reopening takes the input again");
    Check(Step(h, 0, 30 * kMs, 0, &change) == 0 && change == OVERLAY_HOLD_RELEASED && h.latched == 0, "closing with nothing held latches nothing");
}

void TestTrigger() {
    OverlayHold h{};
    Step(h, 1, 0, 0);
    Step(h, 0, 10 * kMs, kR2);
    Check(overlay_hold_trigger(&h, kR2, 255) == 0, "a latched trigger reads as let go");
    Check(overlay_hold_trigger(&h, 0x100, 255) == 255, "the other trigger reads as it is");
}

void TestMouse() {
    Check(overlay_hold_mouse(0, 0, 1, 2) == 2, "a press outside the overlay holds the button");
    Check(overlay_hold_mouse(2, 0, 0, 2) == 0, "a release outside the overlay lets it go");
    Check(overlay_hold_mouse(2, 1, 0, 2) == 0, "a release inside the overlay still lets it go");
    Check(overlay_hold_mouse(0, 1, 1, 2) == 0, "a press inside the overlay stays with the overlay");
    Check(overlay_hold_mouse(3, 1, 0, 2) == 1, "a release lets go of that button only");
}

int RunSuite() {
    g_failed = 0;
    TestCaptureEmptiesThePad();
    TestHeldButtonsWaitForRelease();
    TestOtherButtonsPassAtOnce();
    TestLatchEndsAfterTheLimit();
    TestReleasedBitDoesNotComeBack();
    TestReopenStartsClean();
    TestTrigger();
    TestMouse();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_OVERLAY_HOLD_MUTANTS
    const char* names[] = {"",
                           "passes the pad while captured",
                           "latches nothing at release",
                           "never lets a latched button go",
                           "blocks the whole pad while one button is latched",
                           "keeps a latch without a limit",
                           "does not report the release",
                           "drops a mouse release inside the overlay",
                           "keeps a latched trigger's value"};
    static_assert(std::size(names) == OVERLAY_HOLD_MUTANTS + 1);
    int survivors = 0;
    for (int m = 0; m <= OVERLAY_HOLD_MUTANTS; ++m) {
        overlay_hold_mutant = m;
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("overlay hold mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("overlay hold mutants: mutant %d (%s) survived\n", m, names[m]);
            ++survivors;
        } else {
            std::printf("overlay hold mutants: mutant %d (%s) caught by %d checks\n", m, names[m], found);
        }
    }
    if (survivors) return 1;
    std::printf("overlay hold mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("overlay hold: %d failures\n", g_failed);
        return 1;
    }
    std::printf("overlay hold: all tests passed\n");
    return 0;
#endif
}
