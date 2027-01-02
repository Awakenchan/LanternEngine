// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "gpu/shim/engine/vram_budget.h"

namespace {
using namespace BbEngine::VramBudget;

int failures = 0;

void Expect(bool ok, const std::string& what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what.c_str());
        ++failures;
    }
}

struct Case {
    bool budget_on = true;
    u64 vram_bytes = 0;
    bool integrated = false;
    std::string percent;
    std::string seconds;
    std::string line;
};

constexpr const char* kCasesPath = "tests/vram_budget_cases.txt";
constexpr const char* kNotSent = "-";
constexpr std::size_t kMinimumCases = 20;

std::vector<Case> ReadCases() {
    std::vector<Case> cases;
    std::ifstream file(kCasesPath);
    Expect(bool(file), std::string("the shared case table opens: ") + kCasesPath);
    std::string line;
    while (std::getline(file, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        std::istringstream fields(line);
        Case c;
        int budget = 0, integrated = 0;
        fields >> budget >> c.vram_bytes >> integrated >> c.percent >> c.seconds;
        Expect(bool(fields) && (budget == 0 || budget == 1) && (integrated == 0 || integrated == 1),
               "a case line reads: " + line);
        c.budget_on = budget == 1;
        c.integrated = integrated == 1;
        c.line = line;
        cases.push_back(c);
    }
    Expect(cases.size() >= kMinimumCases, "the case table has its rows");
    return cases;
}

const char* Sent(const std::string& value) {
    return value == kNotSent ? nullptr : value.c_str();
}

void TestTableMatchesChoice(const std::vector<Case>& cases) {
    for (const Case& c : cases) {
        const Choice choice = FromBudget(c.budget_on, c.vram_bytes, c.integrated);
        Expect(choice.percent_set == (c.percent != kNotSent), "percent sent or not as the launcher did: " + c.line);
        Expect(choice.seconds_set == (c.seconds != kNotSent), "seconds sent or not as the launcher did: " + c.line);
        if (choice.percent_set) Expect(std::to_string(choice.percent) == c.percent, "percent value as the launcher sent it: " + c.line);
        if (choice.seconds_set) Expect(std::to_string(choice.seconds) == c.seconds, "seconds value as the launcher sent it: " + c.line);
    }
}

void TestResolvedEqualsLauncherEnvironment(const std::vector<Case>& cases) {
    for (const Case& c : cases) {
        const Pressure launcher = Resolve(Choice{}, Sent(c.percent), Sent(c.seconds));
        const Pressure engine = Resolve(FromBudget(c.budget_on, c.vram_bytes, c.integrated), nullptr, nullptr);
        Expect(engine == launcher, "the engine's own choice gives the marks the launcher's variables gave: " + c.line);
    }
}

void TestOverridesWin(const std::vector<Case>& cases) {
    const char* overrides[][2] = {{"60", "3"}, {"0", "0"}, {"95", "20"}, {"85", "10"}};
    for (const Case& c : cases) {
        for (const auto& pair : overrides) {
            const Pressure launcher = Resolve(Choice{}, pair[0], pair[1]);
            const Pressure engine = Resolve(FromBudget(c.budget_on, c.vram_bytes, c.integrated), pair[0], pair[1]);
            Expect(engine == launcher, std::string("an extra variable still wins (") + pair[0] + ", " + pair[1] + "): " + c.line);
        }
        const Pressure percent_only = Resolve(FromBudget(c.budget_on, c.vram_bytes, c.integrated), "70", nullptr);
        Expect(percent_only.percent == 70, "a percent override alone wins: " + c.line);
        const Pressure empty = Resolve(FromBudget(c.budget_on, c.vram_bytes, c.integrated), "", "");
        const Pressure none = Resolve(FromBudget(c.budget_on, c.vram_bytes, c.integrated), nullptr, nullptr);
        Expect(empty == none, "an empty variable counts as not set: " + c.line);
    }
}

void TestUntouchedPlayers() {
    constexpr u64 kStep = (u64(1) << 30) / 4;
    constexpr u64 kTop = u64(48) << 30;
    bool same = true;
    for (u64 vram = 0; vram <= kTop; vram += kStep) {
        for (bool integrated : {false, true}) {
            same &= Resolve(FromBudget(true, vram, integrated), nullptr, nullptr) ==
                    Pressure{kDefaultPercent, kDefaultIdleSeconds};
            same &= Resolve(FromBudget(true, vram, integrated), nullptr, nullptr) ==
                    Resolve(Choice{}, nullptr, nullptr);
        }
    }
    Expect(same, "with the budget on (the default) every GPU keeps the engine's own 80% and 1 s, as with no variable");
}

void TestCaps() {
    Expect(Resolve(Choice{}, "200", "99") == Pressure{kMaxPercent, kMaxIdleSeconds}, "overrides stay inside 85% and 10 s");
    Expect(SmallDiscrete(kSmallDiscreteBytes, false) && !SmallDiscrete(kSmallDiscreteBytes + 1, false),
           "8 GB is the last small discrete size");
    Expect(!SmallDiscrete(0, false) && !SmallDiscrete(kSmallDiscreteBytes, true), "unknown and integrated are not small discrete");
}

int RunSuite() {
    failures = 0;
    const std::vector<Case> cases = ReadCases();
    TestTableMatchesChoice(cases);
    TestResolvedEqualsLauncherEnvironment(cases);
    TestOverridesWin(cases);
    TestUntouchedPlayers();
    TestCaps();
    return failures;
}
}

int main() {
#ifdef LANTERN_VRAM_BUDGET_MUTANTS
    int survivors = 0;
    for (int m = 0; m < static_cast<int>(Mutant::kCount); ++m) {
        selected_mutant = static_cast<Mutant>(m);
        const int found = RunSuite();
        if (m == static_cast<int>(Mutant::None)) {
            if (found) {
                std::printf("vram budget mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("vram budget mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("vram budget mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("vram budget mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("vram budget: %d failures\n", failures);
        return 1;
    }
    std::printf("vram budget: all tests passed\n");
    return 0;
#endif
}
