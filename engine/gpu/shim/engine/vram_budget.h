// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdlib>

namespace BbEngine::VramBudget {
using u64 = std::uint64_t;

inline constexpr u64 kSmallDiscreteBytes = u64(8) << 30;
inline constexpr u64 kDefaultPercent = 80;
inline constexpr u64 kMaxPercent = 85;
inline constexpr u64 kDefaultIdleSeconds = 1;
inline constexpr u64 kMaxIdleSeconds = 10;
inline constexpr u64 kOffPercent = 0;
inline constexpr u64 kOffIdleSeconds = 0;

struct Choice {
    bool percent_set = false;
    u64 percent = 0;
    bool seconds_set = false;
    u64 seconds = 0;
    bool operator==(const Choice&) const = default;
};

struct Pressure {
    u64 percent = kDefaultPercent;
    u64 idle_seconds = kDefaultIdleSeconds;
    bool operator==(const Pressure&) const = default;
};

#ifdef LANTERN_VRAM_BUDGET_MUTANTS
enum class Mutant : std::uint8_t {
    None, SmallBelowLimit, IntegratedCountsSmall, UnknownSizeSmall, BudgetOnSendsSeconds, SmallSendsPercent,
    OverrideIgnored, PercentUncapped, SecondsUncapped, kCount
};
inline Mutant selected_mutant = Mutant::None;
inline bool Mutated(Mutant mutant) {
    return selected_mutant == mutant;
}
#endif

inline bool SmallDiscrete(u64 vram_bytes, bool integrated) {
    bool within = vram_bytes <= kSmallDiscreteBytes;
    bool known = vram_bytes > 0;
#ifdef LANTERN_VRAM_BUDGET_MUTANTS
    if (Mutated(Mutant::SmallBelowLimit)) within = vram_bytes < kSmallDiscreteBytes;
    if (Mutated(Mutant::IntegratedCountsSmall)) integrated = false;
    if (Mutated(Mutant::UnknownSizeSmall)) known = true;
#endif
    return !integrated && known && within;
}

inline Choice FromBudget(bool budget_on, u64 vram_bytes, bool integrated) {
    Choice choice;
#ifdef LANTERN_VRAM_BUDGET_MUTANTS
    if (Mutated(Mutant::BudgetOnSendsSeconds) && budget_on) {
        choice.seconds_set = true;
        return choice;
    }
#endif
    if (budget_on) {
        return choice;
    }
    choice.seconds_set = true;
    choice.seconds = kOffIdleSeconds;
    bool keep_percent = SmallDiscrete(vram_bytes, integrated);
#ifdef LANTERN_VRAM_BUDGET_MUTANTS
    if (Mutated(Mutant::SmallSendsPercent)) keep_percent = false;
#endif
    if (!keep_percent) {
        choice.percent_set = true;
        choice.percent = kOffPercent;
    }
    return choice;
}

inline bool Given(const char* text) {
    return text != nullptr && text[0] != '\0';
}

inline Pressure Resolve(const Choice& derived, const char* percent_override, const char* seconds_override) {
    bool overridden = true;
    u64 percent_cap = kMaxPercent;
    u64 seconds_cap = kMaxIdleSeconds;
#ifdef LANTERN_VRAM_BUDGET_MUTANTS
    if (Mutated(Mutant::OverrideIgnored)) overridden = false;
    if (Mutated(Mutant::PercentUncapped)) percent_cap = ~u64(0);
    if (Mutated(Mutant::SecondsUncapped)) seconds_cap = ~u64(0);
#endif
    const u64 percent = overridden && Given(percent_override) ? std::strtoull(percent_override, nullptr, 10)
                        : derived.percent_set                   ? derived.percent
                                                                : kDefaultPercent;
    const u64 seconds = overridden && Given(seconds_override) ? std::strtoull(seconds_override, nullptr, 10)
                        : derived.seconds_set                   ? derived.seconds
                                                                : kDefaultIdleSeconds;
    return {std::min(percent, percent_cap), std::min(seconds, seconds_cap)};
}

}
