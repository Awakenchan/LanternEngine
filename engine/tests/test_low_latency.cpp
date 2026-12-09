// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/low_latency.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <thread>
#include <vector>

namespace L = BbEngine::LowLatency;

namespace {
int g_failed = 0;

void Check(bool ok, const char* what) {
    if (ok) return;
    ++g_failed;
#ifndef LANTERN_LOW_LATENCY_MUTANTS
    std::printf("FAIL: %s\n", what);
#else
    (void)what;
#endif
}

constexpr std::uint64_t kMs = 1000000;
constexpr std::uint32_t kNormalAhead = 2;

struct Dones {
    std::vector<int> order;
    void operator()(const int& flip) { order.push_back(flip); }
};

void TestDoneOrder() {
    {
        L::DoneOrder<int> dones;
        Dones seen;
        dones.Add(1, false, seen);
        Check(seen.order == std::vector<int>{1} && dones.Pending() == 0,
              "low latency off with nothing held reports the flip done at once");
    }
    {
        L::DoneOrder<int> dones;
        Dones seen;
        const std::uint64_t first = dones.Add(1, true, seen);
        Check(seen.order.empty() && dones.Pending() == 1, "low latency on holds the done until the present");
        dones.Presented(first, seen);
        Check(seen.order == std::vector<int>{1} && dones.Pending() == 0, "the present releases it");
    }
    {
        L::DoneOrder<int> dones;
        Dones seen;
        const std::uint64_t first = dones.Add(1, true, seen);
        dones.Add(2, false, seen);
        dones.Add(3, false, seen);
        Check(seen.order.empty() && dones.Pending() == 3,
              "flips after turning it off wait behind the present still out, so dones stay in order");
        dones.Presented(first, seen);
        Check((seen.order == std::vector<int>{1, 2, 3}) && dones.Pending() == 0,
              "that present releases every held done in order");
        dones.Add(4, false, seen);
        Check((seen.order == std::vector<int>{1, 2, 3, 4}),
              "once drained a flip is done at once again, however slow the presents are");
    }
    {
        L::DoneOrder<int> dones;
        Dones seen;
        const std::uint64_t first = dones.Add(1, true, seen);
        dones.Add(2, false, seen);
        const std::uint64_t third = dones.Add(3, true, seen);
        dones.Presented(first, seen);
        Check((seen.order == std::vector<int>{1, 2}) && dones.Pending() == 1,
              "off then on again: the flip in between goes, the next waits for its own present");
        dones.Presented(third, seen);
        Check((seen.order == std::vector<int>{1, 2, 3}), "and then follows");
    }
    {
        L::DoneOrder<int> dones;
        Dones seen;
        const std::uint64_t first = dones.Add(1, true, seen);
        const std::uint64_t second = dones.Add(2, true, seen);
        dones.Presented(second, seen);
        Check(seen.order.empty(), "a later present does not report its flip before an earlier one");
        dones.Presented(first, seen);
        Check((seen.order == std::vector<int>{1, 2}), "both go once the earlier present is done");
    }
}

void TestLoadingLimit() {
    Check(L::LoadingLimitActive(true, false), "the loading limit works while low latency is off");
    Check(!L::LoadingLimitActive(true, true), "low latency on suspends the loading limit");
    Check(!L::LoadingLimitActive(false, false), "the loading limit switch off keeps it off");
    Check(!L::LoadingLimitActive(false, true), "both off");
    Check(L::LoadingLimitNow(true, false, 0), "off with nothing held: the loading limit works");
    Check(!L::LoadingLimitNow(true, false, 1),
          "off while dones are still held: no flip is completed unshown ahead of a held one");
    Check(!L::LoadingLimitNow(true, true, 0), "on: no loading limit");
    Check(!L::LoadingLimitNow(false, false, 0), "switch off: no loading limit");
}

void TestLoadingLimitTurnOff() {
    L::DoneOrder<int> dones;
    Dones seen;
    const std::uint64_t held = dones.Add(1, true, seen);
    const bool low_latency = false;
    if (L::LoadingLimitNow(true, low_latency, dones.Pending())) {
        seen(2);
    } else {
        dones.Add(2, false, seen);
    }
    dones.Presented(held, seen);
    Check((seen.order == std::vector<int>{1, 2}),
          "turned off during a fast loading screen: flip 2 is not done before flip 1's present");
}

void TestSubmitAttribution() {
    Check(L::SubmitWaitFromLowLatency(true, false, false, 1, kNormalAhead),
          "the first submission waits only because of low latency");
    Check(L::SubmitWaitFromLowLatency(true, false, false, 2, kNormalAhead), "the second as well");
    Check(!L::SubmitWaitFromLowLatency(true, false, false, 3, kNormalAhead),
          "the third would wait with low latency off too");
    Check(!L::SubmitWaitFromLowLatency(false, false, false, 1, kNormalAhead), "low latency off causes nothing");
    Check(!L::SubmitWaitFromLowLatency(true, true, false, 1, kNormalAhead),
          "frames no longer overlapping after a heap growth is not low latency's cost");
    Check(!L::SubmitWaitFromLowLatency(true, false, true, 1, kNormalAhead),
          "BB_SUBMIT_AHEAD set by hand is not low latency's cost");
}

void TestWatch() {
    L::Watch watch;
    Check(watch.Changed(false), "the first look always logs, even when off");
    Check(!watch.Changed(false), "no change, no line");
    Check(watch.Changed(true), "off to on logs");
    Check(!watch.Changed(true), "staying on logs nothing");
    Check(watch.Changed(false), "on to off logs");
}

void TestCost() {
    L::Cost cost;
    cost.NoteQueueWait(2 * kMs);
    cost.NoteSubmitWait(1 * kMs);
    cost.EndFrame(true);
    cost.NoteQueueWait(5 * kMs);
    cost.EndFrame(true);
    cost.EndFrame(false);
    cost.NoteDoneDelay(3 * kMs);
    cost.NoteDoneDelay(5 * kMs);
    const L::Window w = cost.Take();
    Check(w.frames == 3, "every flip counts as a frame");
    Check(w.frames_on == 2, "frames with low latency off and no wait are not its frames");
    Check(w.wait_ns == 8 * kMs, "the waits of both frames add up");
    Check(w.max_frame_ns == 5 * kMs, "the longest frame is the one with 5 ms");
    Check(w.queue_ns == 7 * kMs && w.submit_ns == 1 * kMs, "the two kinds of wait are kept apart");
    Check(w.done_delays == 2 && w.done_delay_ns == 8 * kMs, "done delays are counted");
    const L::Window next = cost.Take();
    Check(next.frames == 0 && next.wait_ns == 0 && next.max_frame_ns == 0 && next.done_delays == 0,
          "taking the window starts a new one");
    cost.NoteSubmitWait(4 * kMs);
    cost.EndFrame(false);
    const L::Window tail = cost.Take();
    Check(tail.frames_on == 1 && tail.wait_ns == 4 * kMs,
          "a wait that lands after turning it off is still counted as its cost");
}

void TestFormat() {
    char line[512];
    L::Window w;
    w.frames = 600;
    L::Format(line, sizeof line, false, w);
    Check(std::strcmp(line, "low latency off") == 0, "off and no cost reads as off");
    w.frames_on = 600;
    w.wait_ns = 600 * 2 * kMs;
    w.max_frame_ns = 7 * kMs;
    w.queue_ns = 600 * kMs;
    w.submit_ns = 600 * kMs;
    w.done_delays = 600;
    w.done_delay_ns = 600 * 3 * kMs;
    L::Format(line, sizeof line, true, w);
    Check(std::strstr(line, "low latency on:") != nullptr, "on is named");
    Check(std::strstr(line, "2.00 ms/frame average") != nullptr, "the average wait per frame");
    Check(std::strstr(line, "7.00 ms longest frame") != nullptr, "the longest frame's wait");
    Check(std::strstr(line, "flip queue 1.00") != nullptr && std::strstr(line, "previous frame 1.00") != nullptr,
          "the split between the flip queue and submissions");
    Check(std::strstr(line, "done 3.00 ms later") != nullptr, "the done delay");
    Check(std::strstr(line, "600 of 600 frames") != nullptr, "the frame count");
    L::Format(line, sizeof line, false, w);
    Check(std::strstr(line, "off (on earlier in this window)") != nullptr, "turned off within the window says so");
    char tiny[8];
    L::Format(tiny, sizeof tiny, true, w);
    Check(std::strlen(tiny) == sizeof tiny - 1, "a short buffer is cut, not overrun");
}

void TestDescribe() {
    char line[512];
    L::Describe(line, sizeof line, true, true);
    Check(std::strncmp(line, "Low latency: on (at start)", 26) == 0, "on at start");
    Check(std::strstr(line, "frames no longer overlap") != nullptr, "on names the lost overlap");
    L::Describe(line, sizeof line, false, false);
    Check(std::strncmp(line, "Low latency: off (changed while running)", 40) == 0, "off on a live change");
    Check(std::strstr(line, "ahead of the previous frame") != nullptr, "off names the overlap it gives back");
}

void WarmUp(L::OverlapWatch& watch, long long live, std::uint64_t growths) {
    for (std::uint64_t i = 0; i < L::kOverlapWarmupFrames; ++i) {
        Check(!watch.Leaking(live, growths), "nothing counts as a leak while warming up");
    }
}

void TestOverlapWatch() {
    {
        L::OverlapWatch watch;
        WarmUp(watch, 50000, 0);
        Check(!watch.Leaking(50000 + L::kOverlapLeakAllocations, 0), "exactly the limit is not a leak");
        Check(watch.Leaking(50001 + L::kOverlapLeakAllocations, 0), "past the limit over the lowest count is a leak");
    }
    {
        L::OverlapWatch watch;
        WarmUp(watch, 50000, 0);
        Check(watch.Leaking(50000, 1), "a heap growth while frames overlap ends the overlap");
    }
    {
        L::OverlapWatch watch;
        WarmUp(watch, 50000, 0);
        watch.Pause();
        Check(!watch.Leaking(400000, 3),
              "allocations and heap growths while low latency was on do not end the overlap when it is turned off");
        WarmUp(watch, 400000, 3);
        Check(!watch.Leaking(400000, 3), "after the new warm-up the same count is fine");
        Check(watch.Leaking(400000, 4), "a growth after the resume still ends the overlap");
    }
    {
        L::OverlapWatch watch;
        watch.Pause();
        WarmUp(watch, 20000, 2);
        Check(!watch.Leaking(20000, 2), "on at start, off later: growths from before are not counted");
        Check(watch.Lowest() == 20000, "the lowest count is the one seen after the warm-up");
    }
}

void TestTwoThreads() {
    L::Cost cost;
    constexpr int kRounds = 100000;
    std::thread queue([&] {
        for (int i = 0; i < kRounds; ++i) cost.NoteQueueWait(1);
    });
    std::thread submit([&] {
        for (int i = 0; i < kRounds; ++i) cost.NoteSubmitWait(1);
    });
    std::uint64_t total = 0, frames = 0;
    for (int i = 0; i < kRounds; ++i) {
        cost.EndFrame(true);
    }
    queue.join();
    submit.join();
    cost.EndFrame(true);
    const L::Window w = cost.Take();
    total = w.wait_ns;
    frames = w.frames;
    Check(total == 2u * kRounds, "no wait is lost between the noting threads and the frame end");
    Check(w.queue_ns == std::uint64_t(kRounds) && w.submit_ns == std::uint64_t(kRounds), "both kinds complete");
    Check(frames == std::uint64_t(kRounds) + 1, "every frame end counted");
}

int RunSuite() {
    g_failed = 0;
    TestDoneOrder();
    TestLoadingLimit();
    TestLoadingLimitTurnOff();
    TestSubmitAttribution();
    TestWatch();
    TestCost();
    TestFormat();
    TestDescribe();
    TestOverlapWatch();
    TestTwoThreads();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_LOW_LATENCY_MUTANTS
    static const char* const names[] = {"none",
                                        "a done after turning it off overtakes a held one",
                                        "the loading limit ignores low latency",
                                        "hand-set or heap-forced waits blamed on low latency",
                                        "waits that happen anyway blamed on low latency",
                                        "frames with it off count as its frames",
                                        "the longest frame is never kept",
                                        "the longest frame carries into the next window",
                                        "a live change is not logged",
                                        "on and off described the wrong way round",
                                        "turning low latency off keeps the stale leak baseline",
                                        "a held done is reported before its present",
                                        "the loading limit ignores dones still held"};
    static_assert(std::size(names) == L::kMutants + 1);
    int survivors = 0;
    for (int m = 0; m <= L::kMutants; ++m) {
        L::g_mutant = m;
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("low-latency mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("low-latency mutants: mutant %d (%s) survived\n", m, names[m]);
            ++survivors;
        } else {
            std::printf("low-latency mutants: mutant %d (%s) caught by %d checks\n", m, names[m], found);
        }
    }
    if (survivors) return 1;
    std::printf("low-latency mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("low-latency: %d failures\n", g_failed);
        return 1;
    }
    std::printf("low-latency: all tests passed\n");
    return 0;
#endif
}
