// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/loading_rules.h"
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <vector>

namespace R = BbEngine::LoadingRules;

namespace {
int g_failed = 0;

void Check(bool ok, const char* what) {
    if (ok) return;
    ++g_failed;
#ifndef LANTERN_LOADING_RULES_MUTANTS
    std::printf("FAIL: %s\n", what);
#else
    (void)what;
#endif
}

struct Request {
    int id = 0;
    bool unshown = false;
};

constexpr std::int64_t kMs = 1000000;

void TestTarget() {
    Check(R::Target(false, 0) == R::kGamePace, "the default loading pace is the game's 1/30");
    Check(R::Target(true, 0) == 0.0f, "unpaced loading writes a target of 0");
    Check(R::Target(true, 20) == 0.02f, "an explicit pace wins over unpaced");
    Check(R::Target(false, 20) == 0.02f, "an explicit pace in ms");
    Check(R::Target(false, -5) == R::kGamePace, "a negative pace keeps the game's");
    Check(R::Target(false, 5000) == R::kGamePace, "a pace over a second keeps the game's");
}

void TestShowHz() {
    Check(R::ShowHz(60, 144) == 60, "the frame limit sets the period when there is one");
    Check(R::ShowHz(0, 144) == 144, "uncapped uses the display's refresh");
    Check(R::ShowHz(0, 0) == R::kFallbackHz, "an unknown refresh falls back to 60");
    Check(R::ShowHz(0, 20) == R::kFallbackHz, "a refresh under 30 falls back to 60");
    Check(R::ShowHz(30, 60) == 30, "a 30 limit is kept");
}

int ShownAfterFirst(int flips_per_second, std::uint32_t hz, int seconds) {
    R::ShowGate gate;
    int shown = 0;
    const std::int64_t step = 1000 * kMs / flips_per_second;
    for (std::int64_t t = 0; t < seconds * 1000 * kMs; t += step) shown += R::Due(gate, t, hz) ? 1 : 0;
    return shown - 1;
}

void TestDue() {
    R::ShowGate gate;
    Check(R::Due(gate, 0, 60), "the first loading frame is shown");
    Check(!R::Due(gate, 5 * kMs, 60), "a frame 5 ms later at 60 Hz is not shown");
    Check(R::Due(gate, 15 * kMs, 60), "a frame 15 ms later is shown (an eighth of slack)");
    Check(!R::Due(gate, 28 * kMs, 60), "13 ms after the last shown is not due");
    Check(R::Due(gate, 32 * kMs, 60), "17 ms after the last shown is due");
    R::ShowGate fresh;
    Check(R::Due(fresh, 1000 * kMs, 60) && !R::Due(fresh, 1001 * kMs, 60), "the gate starts on the first frame it sees");
    R::ShowGate fast;
    int shown = 0;
    for (std::int64_t t = 0; t < 1000 * kMs; t += 2 * kMs) shown += R::Due(fast, t, 60) ? 1 : 0;
    Check(shown >= 58 && shown <= 64, "500 flips a second at 60 Hz show about 60");
    for (const int flips_per_second : {120, 300, 600, 1000}) {
        Check(ShownAfterFirst(flips_per_second, 60, 10) <= 10 * 60, "a 60 limit never shows more than 60 a second");
        Check(ShownAfterFirst(flips_per_second, 60, 10) >= 10 * 60 - 1, "a 60 limit still shows 60 a second");
    }
    R::ShowGate late;
    R::Due(late, 0, 60);
    Check(R::Due(late, 100 * kMs, 60) && !R::Due(late, 101 * kMs, 60) && !R::Due(late, 110 * kMs, 60),
          "after a stall the schedule starts again from the late frame instead of catching up");
}

void TestUnshown() {
    R::ShowGate gate;
    Check(!R::Unshown(false, true, false, gate, 0, 60), "the switch off shows every flip");
    Check(!gate.started, "the switch off leaves the gate alone");
    Check(!R::Unshown(true, false, false, gate, 0, 60), "outside a fast load every flip is shown");
    Check(!gate.started, "outside a fast load the gate is left alone");
    Check(!R::Unshown(true, true, false, gate, 0, 60), "the first loading flip is shown");
    Check(R::Unshown(true, true, false, gate, 1 * kMs, 60), "the next one inside the period is not");
    Check(!R::Unshown(true, true, true, gate, 2 * kMs, 60), "a blank flip is always shown");
    Check(!R::Unshown(true, true, false, gate, 17 * kMs, 60), "after the period one is shown again");
}

void TestQueue() {
    std::vector<int> done;
    const auto complete = [&](const Request& r) { done.push_back(r.id); };

    R::FlipQueue<Request> off(false);
    Check(off.Arrive({1, false}), "without counting every flip queues");
    Check(off.InFlight() == 0, "without counting nothing is in flight");
    Check(off.Done(complete) == 0 && done.empty(), "without counting Done drains nothing");

    R::FlipQueue<Request> q(true);
    Check(!q.Arrive({1, true}), "an unshown flip with nothing in flight completes at once");
    Check(q.empty() && q.InFlight() == 0, "it is not queued");
    Check(q.Arrive({2, false}), "a shown flip queues");
    Check(q.Arrive({3, true}), "an unshown flip behind a shown one queues");
    Check(q.Arrive({4, true}), "another unshown flip queues");
    Check(q.Arrive({5, false}), "a second shown flip queues");
    Check(q.Arrive({6, true}), "an unshown flip behind the second shown one queues");
    Check(q.InFlight() == 5, "five flips in flight");
    Request taken;
    Check(q.Take(taken) && taken.id == 2, "the first shown flip is taken first");
    done.push_back(taken.id);
    Check(q.Done(complete) == 2, "its done drains the two unshown flips behind it");
    Check(q.size() == 2, "the second shown flip and its unshown one stay");
    Check(q.InFlight() == 2, "two in flight after the drain");
    Check(q.Take(taken) && taken.id == 5, "the second shown flip is next");
    done.push_back(taken.id);
    Check(q.Done(complete) == 1, "its done drains the last unshown flip");
    Check(q.InFlight() == 0 && q.empty(), "nothing in flight at the end");
    const std::vector<int> order{2, 3, 4, 5, 6};
    Check(done == order, "flips complete in the order they arrived");
    Check(!q.Arrive({7, true}), "after the drain an unshown flip completes at once again");

    R::FlipQueue<Request> held(true);
    Check(held.Arrive({1, false}), "a shown flip queues");
    Check(held.Take(taken), "and is taken");
    Check(held.Arrive({2, true}), "an unshown flip waits while a taken one is not done");
    Check(held.InFlight() == 2, "both in flight");
    done.clear();
    Check(held.Done(complete) == 1 && done.size() == 1 && done[0] == 2, "the taken flip's done completes it");
}

void TestPeriodTake() {
    std::vector<int> done;
    const auto complete = [&](const Request& r) { done.push_back(r.id); };
    const std::int64_t period = R::PeriodNs(60);
    Request taken;

    R::FlipQueue<Request> q(true);
    Check(q.Arrive({1, false}), "a shown flip queues");
    Check(q.Take(taken, 0, period, complete) && taken.id == 1, "the first loading flip is taken at once");
    done.push_back(taken.id);
    q.Done(complete);
    Check(q.Arrive({2, false}) && q.Arrive({3, true}) && q.Arrive({4, false}) && q.Arrive({5, true}),
          "flips queue while the period runs");
    Check(q.Held(10 * kMs, period), "10 ms after a take at 60 Hz the queue is held");
    Check(!q.Takeable(10 * kMs, period), "a held queue is not takeable");
    Check(!q.Take(taken, 10 * kMs, period, complete), "a flip sooner than one period after the last is not taken");
    Check(q.size() == 4 && done.size() == 1, "a held flip stays queued and nothing completes");
    Check(q.Take(taken, 17 * kMs, period, complete) && taken.id == 4, "after the period the newest image is taken");
    const std::vector<int> merged{1, 2, 3};
    Check(done == merged, "the older flips complete in order as merged");
    Check(q.InFlight() == 2, "the taken flip and the unshown one behind it stay in flight");
    done.push_back(taken.id);
    Check(q.Done(complete) == 1 && q.empty() && q.InFlight() == 0, "its done drains the unshown flip behind it");
    const std::vector<int> order{1, 2, 3, 4, 5};
    Check(done == order, "every flip completes once, in arrival order");

    R::FlipQueue<Request> outside(true);
    outside.Arrive({1, false});
    outside.Arrive({2, false});
    Check(outside.Take(taken, 0, 0, complete) && taken.id == 1, "outside loading the front flip is taken");
    Check(outside.Take(taken, 1, 0, complete) && taken.id == 2, "outside loading nothing holds the next flip");

    R::FlipQueue<Request> plain(false);
    plain.Arrive({1, false});
    plain.Arrive({2, false});
    Check(plain.Take(taken, 0, period, complete) && plain.Take(taken, 1, period, complete) && taken.id == 2,
          "without the loading limit no period applies");
}

void TestModelRun() {
    R::ShowGate gate;
    R::FlipQueue<Request> q(true);
    std::vector<int> completed;
    const auto complete = [&](const Request& r) { completed.push_back(r.id); };
    int presents = 0, id = 0;
    bool holding = false;
    Request taken;
    for (std::int64_t t = 0; t < 2000 * kMs; t += 3 * kMs) {
        const bool unshown = R::Unshown(true, true, false, gate, t, 60);
        if (!q.Arrive({++id, unshown})) completed.push_back(id);
        if (!holding && q.Take(taken, t, R::PeriodNs(60), complete)) holding = true;
        if (holding && (t / kMs) % 9 == 0) {
            ++presents;
            completed.push_back(taken.id);
            holding = false;
            q.Done(complete);
        }
    }
    if (holding) {
        completed.push_back(taken.id);
        q.Done(complete);
    }
    bool ordered = true;
    for (std::size_t i = 0; i < completed.size(); ++i) ordered &= completed[i] == int(i + 1);
    Check(ordered, "a model load at 333 flips a second completes every flip in order");
    Check(int(completed.size()) == id, "no flip is lost");
    Check(presents <= 2 * 64, "at most about one present a 60 Hz period");
}

int RunSuite() {
    g_failed = 0;
    TestTarget();
    TestShowHz();
    TestDue();
    TestUnshown();
    TestQueue();
    TestPeriodTake();
    TestModelRun();
    return g_failed;
}

#ifndef LANTERN_LOADING_RULES_MUTANTS
void Bench() {
    for (const int flips_per_second : {30, 120, 300, 600}) {
        for (const std::uint32_t limit : {60u, 0u}) {
            const std::uint32_t hz = R::ShowHz(limit, 144);
            const int shown = ShownAfterFirst(flips_per_second, hz, 10);
            std::printf("loading-rules bench (model, not the game): %d flips/s, limit %u, %u Hz shows %.1f/s, "
                        "%.0f%% of flips not presented\n",
                        flips_per_second, limit, hz, shown / 10.0, 100.0 - 100.0 * shown / (flips_per_second * 10.0));
        }
    }
}
#endif
}

int main() {
#ifdef LANTERN_LOADING_RULES_MUTANTS
    const char* names[] = {"",
                           "unpaced ignored",
                           "frame limit ignored",
                           "no floor on the refresh",
                           "no slack on the period",
                           "the gate never starts",
                           "every flip counts as a fast load",
                           "unshown completes with flips in flight",
                           "the drain takes shown flips",
                           "the drain keeps its flips in flight",
                           "the period gate is dropped",
                           "the gate measures from now, not the schedule"};
    static_assert(std::size(names) == R::kMutants + 1);
    int survivors = 0;
    for (int m = 0; m <= R::kMutants; ++m) {
        R::g_mutant = m;
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("loading-rules mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("loading-rules mutants: mutant %d (%s) survived\n", m, names[m]);
            ++survivors;
        } else {
            std::printf("loading-rules mutants: mutant %d (%s) caught by %d checks\n", m, names[m], found);
        }
    }
    if (survivors) return 1;
    std::printf("loading-rules mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("loading-rules: %d failures\n", g_failed);
        return 1;
    }
    Bench();
    std::printf("loading-rules: all tests passed\n");
    return 0;
#endif
}
