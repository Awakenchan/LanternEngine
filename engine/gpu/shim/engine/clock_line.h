// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdio>
#include <ctime>

#ifdef LANTERN_CLOCK_LINE_MUTANTS
namespace BbEngine::ClockLine {
inline int g_mutant = 0;
}
#define LANTERN_CLOCK_LINE_PICK(n, wrong, right) (::BbEngine::ClockLine::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_CLOCK_LINE_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::ClockLine {
inline constexpr int kMutants = 3;
inline constexpr std::size_t kTextSize = 8;
inline constexpr int kHoursPerDay = 24;
inline constexpr int kMinutesPerHour = 60;

inline int Format(char* out, std::size_t size, int hour, int minute) {
    if (hour < 0 || hour >= LANTERN_CLOCK_LINE_PICK(1, kHoursPerDay + 1, kHoursPerDay) || minute < 0 ||
        minute >= LANTERN_CLOCK_LINE_PICK(2, kMinutesPerHour + 1, kMinutesPerHour)) {
        if (size) out[0] = '\0';
        return 0;
    }
    return std::snprintf(out, size, LANTERN_CLOCK_LINE_PICK(3, "%d:%02d", "%02d:%02d"), hour, minute);
}

inline bool LocalTime(std::time_t now, std::tm& local) {
#ifdef _WIN32
    return localtime_s(&local, &now) == 0;
#else
    return localtime_r(&now, &local) != nullptr;
#endif
}

inline int FormatNow(char* out, std::size_t size, std::time_t now) {
    std::tm local{};
    if (!LocalTime(now, local)) {
        if (size) out[0] = '\0';
        return 0;
    }
    return Format(out, size, local.tm_hour, local.tm_min);
}
}
