// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstdint>

#ifdef LANTERN_SCISSOR_AREA_MUTANTS
namespace BbEngine::ScissorArea {
inline int g_mutant = 0;
}
#define LANTERN_SCISSOR_AREA_PICK(n, wrong, right) (::BbEngine::ScissorArea::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_SCISSOR_AREA_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::ScissorArea {

inline constexpr int kMutants = 5;

struct Rect {
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

inline Rect Clamp(const Rect& scissor, std::uint32_t area_width, std::uint32_t area_height) {
    const std::int64_t right_limit = LANTERN_SCISSOR_AREA_PICK(1, INT32_MAX, std::int64_t(area_width));
    const std::int64_t bottom_limit = LANTERN_SCISSOR_AREA_PICK(2, INT32_MAX, std::int64_t(area_height));
    const std::int64_t x0 = std::clamp<std::int64_t>(scissor.x, LANTERN_SCISSOR_AREA_PICK(3, INT32_MIN, 0), right_limit);
    const std::int64_t y0 = std::clamp<std::int64_t>(scissor.y, LANTERN_SCISSOR_AREA_PICK(3, INT32_MIN, 0), bottom_limit);
    const std::int64_t x1 = std::clamp<std::int64_t>(std::int64_t(scissor.x) + scissor.width, x0, right_limit);
    const std::int64_t y1 = std::clamp<std::int64_t>(std::int64_t(scissor.y) + scissor.height, y0, bottom_limit);
    return {std::int32_t(x0), std::int32_t(y0), std::uint32_t(LANTERN_SCISSOR_AREA_PICK(4, right_limit - x0, x1 - x0)),
            std::uint32_t(LANTERN_SCISSOR_AREA_PICK(5, std::int64_t(scissor.height), y1 - y0))};
}

}
