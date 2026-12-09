// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/vram_line.h"
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace V = BbEngine::VramLine;

namespace {
int g_failed = 0;
constexpr std::uint64_t kMiB = std::uint64_t(1) << 20;
constexpr std::uint64_t kGiB = std::uint64_t(1) << 30;

void Check(bool ok, const char* what) {
    if (ok) return;
    ++g_failed;
    std::printf("FAIL: %s\n", what);
}

bool Line(std::uint64_t vram, std::uint64_t cache, std::uint64_t shared, const char* want) {
    char text[V::kTextSize];
    const int n = V::Format(text, sizeof(text), vram, cache, shared);
    std::printf("  %s\n", text);
    return n > 0 && std::size_t(n) < sizeof(text) && std::strcmp(text, want) == 0;
}

void TestOwnersScreenshot() {
    Check(Line(5018 * kMiB, 1946 * kMiB, 6246 * kMiB, "VRAM 4.9 GB (1.9 cache)  Shared 6.1 GB"),
          "the owner's screenshot reads back with one decimal per number");
}

void TestRounding() {
    Check(Line(kGiB + 51 * kMiB, 0, 0, "VRAM 1.0 GB (0.0 cache)  Shared 0.0 GB"), "1.0498 GB rounds down to 1.0");
    Check(Line(kGiB + 52 * kMiB, 0, 0, "VRAM 1.1 GB (0.0 cache)  Shared 0.0 GB"), "1.0508 GB rounds up to 1.1");
    Check(Line(8 * kGiB - kMiB, 0, 0, "VRAM 8.0 GB (0.0 cache)  Shared 0.0 GB"), "a MiB under 8 GB shows 8.0");
}

void TestZero() {
    Check(Line(0, 0, 0, "VRAM 0.0 GB (0.0 cache)  Shared 0.0 GB"), "nothing in use shows zeros, not a blank");
    Check(Line(0, 3 * kGiB, 0, "VRAM 0.0 GB (0.0 cache)  Shared 0.0 GB"), "a cache with no VRAM reported shows 0.0");
}

void TestCacheShare() {
    Check(Line(4 * kGiB, 6 * kGiB, kGiB, "VRAM 4.0 GB (4.0 cache)  Shared 1.0 GB"),
          "the cache share never reads more than the VRAM it is part of");
    Check(Line(4 * kGiB, 4 * kGiB, kGiB, "VRAM 4.0 GB (4.0 cache)  Shared 1.0 GB"), "all of VRAM cache reads equal");
}

void TestLarge() {
    Check(Line(128 * kGiB + 400 * kMiB, 100 * kGiB, 250 * kGiB, "VRAM 128.4 GB (100.0 cache)  Shared 250.0 GB"),
          "over 100 GB keeps one decimal and is not cut");
    Check(Line(~std::uint64_t(0), ~std::uint64_t(0), ~std::uint64_t(0),
               "VRAM 17179869184.0 GB (17179869184.0 cache)  Shared 17179869184.0 GB"),
          "the largest count still fits the overlay's buffer");
}

void TestSmallBuffer() {
    char text[8];
    const int n = V::Format(text, sizeof(text), 5 * kGiB, kGiB, kGiB);
    Check(n > int(sizeof(text)) && std::strlen(text) == sizeof(text) - 1, "a short buffer is cut and terminated");
}

void TestClock() {
    V::Clock clock;
    Check(V::Due(clock, 0), "the first frame reads at once, even at time zero");
    Check(!V::Due(clock, 16), "the next frame does not read again");
    Check(!V::Due(clock, 999), "nor one just under a second later");
    Check(V::Due(clock, 1000), "a second later it reads");
    Check(!V::Due(clock, 1500), "and waits another second");
    Check(V::Due(clock, 5000), "a long pause reads at the next frame");
    int reads = 0;
    V::Clock frames;
    for (std::int64_t ms = 0; ms < 10000; ms += 7) reads += V::Due(frames, ms) ? 1 : 0;
    Check(reads == 10, "ten seconds of frames read ten times");
}
}

int main() {
    TestOwnersScreenshot();
    TestRounding();
    TestZero();
    TestCacheShare();
    TestLarge();
    TestSmallBuffer();
    TestClock();
    if (g_failed) {
        std::printf("vram line: %d failures\n", g_failed);
        return 1;
    }
    std::printf("vram line: all tests passed\n");
    return 0;
}
