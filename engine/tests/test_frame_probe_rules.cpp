// SPDX-License-Identifier: GPL-3.0-or-later
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>

#include "gpu/shadps4/video_core/renderer_vulkan/frame_probe_rules.h"

namespace {
namespace R = Vulkan::FrameProbeRules;
int g_failed = 0;

void Expect(bool ok, [[maybe_unused]] const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_FRAME_PROBE_MUTANTS
        std::printf("FAILED: %s\n", what);
#endif
    }
}

std::array<std::uint32_t, R::Words> Words(std::array<std::uint32_t, 3> nan, std::array<std::uint32_t, 3> inf,
                                          std::array<std::uint32_t, 3> big, std::array<float, 3> max,
                                          std::array<std::uint32_t, 3> mean, std::uint32_t samples,
                                          std::uint64_t frame) {
    std::array<std::uint32_t, R::Words> w{};
    for (int c = 0; c < 3; ++c) {
        w[std::size_t(c)] = nan[std::size_t(c)];
        w[std::size_t(3 + c)] = inf[std::size_t(c)];
        w[std::size_t(6 + c)] = big[std::size_t(c)];
        w[std::size_t(9 + c)] = std::bit_cast<std::uint32_t>(max[std::size_t(c)]);
        w[std::size_t(12 + c)] = mean[std::size_t(c)] * samples;
    }
    w[15] = std::uint32_t(frame + 1);
    return w;
}

void TestStride() {
    Expect(R::Stride(1, 1) == 1, "a 1x1 exposure target is read whole");
    Expect(R::Stride(512, 512) == 1, "a 512x512 target is read whole");
    Expect(R::Stride(1920, 1080) == 3, "a 1080p frame is read every third pixel");
    Expect(R::Samples(1920, 1080, R::Stride(1920, 1080)) <= R::MaxSamples, "never more samples than the cap");
    Expect(R::Stride(3840, 2160) == 6 && R::Samples(3840, 2160, 6) <= R::MaxSamples, "a 4K frame stays under the cap");
}

void TestJudge() {
    const auto clean = Words({0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {3.0f, 2.0f, 1.0f}, {40, 42, 45}, 1000, 7);
    Expect(R::Judge(R::Read(clean.data(), 1000), true) == 0, "an ordinary HDR target is clean");
    Expect(R::Judge(R::Read(clean.data(), 1000), false) == 0, "an ordinary frame is clean");
    const auto inf_blue = Words({0, 0, 0}, {0, 0, 12}, {0, 0, 0}, {3.0f, 2.0f, 1.0f}, {40, 42, 45}, 1000, 7);
    Expect(R::Judge(R::Read(inf_blue.data(), 1000), true) == (R::BadNonFinite << 2), "blue infinite is blue bad");
    const auto nan_red = Words({5, 0, 0}, {0, 0, 0}, {0, 0, 0}, {3.0f, 2.0f, 1.0f}, {40, 42, 45}, 1000, 7);
    Expect(R::Judge(R::Read(nan_red.data(), 1000), true) == R::BadNonFinite, "red NaN is red bad");
    const auto big = Words({0, 0, 0}, {0, 0, 0}, {3, 0, 3}, {65504.0f, 2.0f, 65504.0f}, {40, 42, 45}, 1000, 7);
    Expect(R::Judge(R::Read(big.data(), 1000), true) == ((R::BadBig << 0) | (R::BadBig << 2)),
           "red and blue at half's largest are red and blue past 60000");
    const auto magenta = Words({0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {1.0f, 0.3f, 0.95f}, {255, 65, 243}, 1000, 7);
    Expect(R::Judge(R::Read(magenta.data(), 1000), false) == ((R::BadTint << 0) | (R::BadTint << 2)),
           "the Yahar'gul magenta frame is red and blue tinted");
    const auto blue = Words({0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0.5f, 0.5f, 1.0f}, {60, 70, 200}, 1000, 7);
    Expect(R::Judge(R::Read(blue.data(), 1000), false) == (R::BadTint << 2), "the later blue frame is blue tinted");
    const auto warm = Words({0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {1.0f, 0.8f, 0.5f}, {110, 80, 60}, 1000, 7);
    Expect(R::Judge(R::Read(warm.data(), 1000), false) == 0, "a warm lamp-lit frame is not tinted");
    Expect(R::Mean255(R::Read(magenta.data(), 1000), 0) == 255, "the mean comes back per sample");
    Expect(R::Max(R::Read(big.data(), 1000), 0) == 65504.0f, "the max comes back as a float");
}

void TestFrames() {
    Expect(R::Landed(8, 7), "a set probed in frame 7 carries tag 8");
    Expect(!R::Landed(7, 7), "a set still holding an older frame's tag is skipped");
    Expect(R::SetOf(5) == 1 && R::SetOf(8) == 0, "frames cycle through four sets");
    Expect(R::SetOf(7) != R::SetOf(7 + R::Lag), "a frame read back is not the one being filled");
    Expect(R::Detail(0) && R::Detail(5) && !R::Detail(6) && R::Detail(60) && !R::Detail(61),
           "the first six frames of a bad stretch in full, then one a second");
}

int RunSuite() {
    g_failed = 0;
    TestStride();
    TestJudge();
    TestFrames();
    return g_failed;
}

}

int main() {
#ifdef LANTERN_FRAME_PROBE_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= R::kMutants; ++m) {
        R::g_mutant = m;
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("frame probe mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m && !found) {
            std::printf("frame probe mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) {
        return 1;
    }
    std::printf("frame probe mutants: all %d killed\n", R::kMutants);
    return 0;
#else
    const int failed = RunSuite();
    if (failed) {
        std::printf("frame-probe-test: %d checks failed\n", failed);
        return 1;
    }
    std::printf("frame-probe-test: ok\n");
    return 0;
#endif
}
