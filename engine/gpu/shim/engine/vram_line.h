// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace BbEngine::VramLine {
inline constexpr std::int64_t kReadMs = 1000;
inline constexpr std::size_t kTextSize = 96;

struct Clock {
    bool read = false;
    std::int64_t at_ms = 0;
};

inline bool Due(Clock& clock, std::int64_t now_ms) {
    if (clock.read && now_ms - clock.at_ms < kReadMs) return false;
    clock.read = true;
    clock.at_ms = now_ms;
    return true;
}

inline double Gb(std::uint64_t bytes) { return double(bytes) / double(std::uint64_t(1) << 30); }

inline int Format(char* out, std::size_t size, std::uint64_t vram, std::uint64_t cache, std::uint64_t shared) {
    return std::snprintf(out, size, "VRAM %.1f GB (%.1f cache)  Shared %.1f GB", Gb(vram), Gb(std::min(cache, vram)),
                         Gb(shared));
}
}
