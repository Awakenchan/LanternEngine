// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>

#ifdef LANTERN_FRAME_PROBE_MUTANTS
namespace Vulkan::FrameProbeRules {
inline int g_mutant = 0;
inline constexpr int kMutants = 6;
}
#define LANTERN_FRAME_PROBE_PICK(n, wrong, right) (::Vulkan::FrameProbeRules::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_FRAME_PROBE_PICK(n, wrong, right) (right)
#endif

namespace Vulkan::FrameProbeRules {

inline constexpr std::uint32_t Words = 16;
inline constexpr std::uint32_t MaxSamples = 262144;
inline constexpr std::uint32_t Sets = 4;
inline constexpr std::uint32_t Lag = 3;
inline constexpr float Big = 60000.0f;
inline constexpr std::uint32_t TintLevels = 60;
inline constexpr std::uint32_t BadNonFinite = 1u, BadBig = 8u, BadTint = 64u;

struct Stats {
    std::array<std::uint32_t, 3> nan{}, inf{}, big{}, max_bits{}, sum{};
    std::uint32_t samples = 0;
};

inline std::uint32_t Stride(std::uint32_t w, std::uint32_t h) {
    std::uint32_t s = 1;
    while (std::uint64_t((w + s - 1) / s) * ((h + s - 1) / s) > LANTERN_FRAME_PROBE_PICK(1, 1u << 30, MaxSamples)) {
        ++s;
    }
    return s;
}

inline std::uint32_t Samples(std::uint32_t w, std::uint32_t h, std::uint32_t stride) {
    return ((w + stride - 1) / stride) * ((h + stride - 1) / stride);
}

inline Stats Read(const std::uint32_t* words, std::uint32_t samples) {
    Stats s;
    for (int c = 0; c < 3; ++c) {
        s.nan[c] = words[c];
        s.inf[c] = words[3 + c];
        s.big[c] = words[6 + c];
        s.max_bits[c] = words[9 + c];
        s.sum[c] = words[12 + c];
    }
    s.samples = samples;
    return s;
}

inline float Max(const Stats& s, int c) {
    return std::bit_cast<float>(s.max_bits[c]);
}

inline std::uint32_t Mean255(const Stats& s, int c) {
    return s.samples ? (s.sum[c] + s.samples / 2) / s.samples : 0u;
}

inline std::uint32_t Judge(const Stats& s, bool hdr) {
    std::uint32_t bad = 0;
    for (int c = 0; c < 3; ++c) {
        if (s.nan[c] + LANTERN_FRAME_PROBE_PICK(2, 0u, s.inf[c]) != 0u) {
            bad |= BadNonFinite << c;
        }
        if (hdr && s.big[c] != 0u) {
            bad |= BadBig << c;
        }
        const std::uint32_t mean = Mean255(s, c);
        const std::uint32_t others = std::min(Mean255(s, (c + 1) % 3), Mean255(s, (c + 2) % 3));
        if (!hdr && mean > others + LANTERN_FRAME_PROBE_PICK(3, 0u, TintLevels)) {
            bad |= BadTint << c;
        }
    }
    return bad;
}

inline bool Landed(std::uint32_t marker, std::uint64_t frame) {
    return marker == LANTERN_FRAME_PROBE_PICK(4, std::uint32_t(frame), std::uint32_t(frame + 1));
}

inline std::uint32_t SetOf(std::uint64_t frame) {
    return std::uint32_t(frame % LANTERN_FRAME_PROBE_PICK(5, Sets - 1, Sets));
}

inline bool Detail(std::uint32_t episode_frames) {
    return episode_frames < 6 || episode_frames % LANTERN_FRAME_PROBE_PICK(6, 1u, 60u) == 0;
}

}
