// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/clock_line.h"
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iterator>

namespace C = BbEngine::ClockLine;

namespace {
int g_failed = 0;

void Check(bool ok, const char* what) {
    if (ok) return;
    ++g_failed;
    std::printf("FAIL: %s\n", what);
}

bool Line(int hour, int minute, const char* want) {
    char text[C::kTextSize];
    std::memset(text, 'x', sizeof(text));
    const int n = C::Format(text, sizeof(text), hour, minute);
    return std::strcmp(text, want) == 0 && n == int(std::strlen(want));
}

void TestTimes() {
    Check(Line(0, 0, "00:00"), "midnight reads 00:00");
    Check(Line(9, 5, "09:05"), "single digits are padded");
    Check(Line(21, 45, "21:45"), "an evening time reads as is");
    Check(Line(23, 59, "23:59"), "the last minute of the day reads 23:59");
}

void TestRefused() {
    Check(Line(24, 0, ""), "hour 24 is refused and leaves an empty line");
    Check(Line(12, 60, ""), "minute 60 is refused");
    Check(Line(-1, 0, ""), "a negative hour is refused");
    Check(Line(0, -1, ""), "a negative minute is refused");
}

void TestShortBuffer() {
    char text[4];
    const int n = C::Format(text, sizeof(text), 12, 34);
    Check(n == 5 && std::strcmp(text, "12:") == 0, "a short buffer is cut and terminated");
    char none[1] = {'x'};
    Check(C::Format(none, 0, 25, 0) == 0 && none[0] == 'x', "a zero-size buffer is not written");
}

void TestNow() {
    const std::time_t now = std::time(nullptr);
    char text[C::kTextSize];
    const int n = C::FormatNow(text, sizeof(text), now);
    std::tm local{};
    const bool read = C::LocalTime(now, local);
    Check(read, "the local time can be read");
    Check(n == 5 && std::isdigit(static_cast<unsigned char>(text[0])) && std::isdigit(static_cast<unsigned char>(text[1])) &&
              text[2] == ':' && std::isdigit(static_cast<unsigned char>(text[3])) && std::isdigit(static_cast<unsigned char>(text[4])),
          "the clock reads HH:MM");
    char want[C::kTextSize];
    std::snprintf(want, sizeof(want), "%02d:%02d", local.tm_hour, local.tm_min);
    Check(read && std::strcmp(text, want) == 0, "the clock shows the local hour and minute");
    std::printf("  now %s\n", text);
}

int RunSuite() {
    g_failed = 0;
    TestTimes();
    TestRefused();
    TestShortBuffer();
    TestNow();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_CLOCK_LINE_MUTANTS
    const char* names[] = {"", "takes hour 24", "takes minute 60", "drops the hour's leading zero"};
    static_assert(std::size(names) == C::kMutants + 1);
    int survivors = 0;
    for (int m = 0; m <= C::kMutants; ++m) {
        C::g_mutant = m;
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("clock line mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("clock line mutants: mutant %d (%s) survived\n", m, names[m]);
            ++survivors;
        } else {
            std::printf("clock line mutants: mutant %d (%s) caught by %d checks\n", m, names[m], found);
        }
    }
    if (survivors) return 1;
    std::printf("clock line mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("clock line: %d failures\n", g_failed);
        return 1;
    }
    std::printf("clock line: all tests passed\n");
    return 0;
#endif
}
