// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

#ifdef LANTERN_RT_REGION_MUTANTS
namespace VideoCore::RtRegionRules {
inline int g_mutant = 0;
inline constexpr int kMutants = 10;
}
#define LANTERN_RT_REGION_PICK(n, wrong, right) (::VideoCore::RtRegionRules::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_RT_REGION_PICK(n, wrong, right) (right)
#endif

namespace VideoCore::RtRegionRules {

struct Shape {
    std::uint64_t base = 0;
    std::uint32_t width = 0, height = 0, depth = 1;
    std::uint32_t levels = 1, layers = 1, samples = 1;
    std::uint32_t format = 0;
    bool is_depth = false;
};

struct Use {
    bool texture = true;
    std::uint32_t view_level = 0, view_layer = 0;
    bool gpu_written = true;
};

inline bool SamplesTopLeft(const Shape& asked, const Shape& served, const Use& use) {
    if (!LANTERN_RT_REGION_PICK(1, true, use.texture) || !LANTERN_RT_REGION_PICK(2, true, use.gpu_written)) {
        return false;
    }
    if (LANTERN_RT_REGION_PICK(3, false, asked.base != served.base) ||
        LANTERN_RT_REGION_PICK(4, false, use.view_level != 0 || use.view_layer != 0)) {
        return false;
    }
    if (LANTERN_RT_REGION_PICK(5, false, asked.format != served.format) || asked.is_depth || served.is_depth) {
        return false;
    }
    if (asked.samples != 1 || served.samples != 1 || asked.depth != 1 || served.depth != 1 ||
        LANTERN_RT_REGION_PICK(6, false, asked.layers != 1 || served.layers != 1) ||
        LANTERN_RT_REGION_PICK(7, false, asked.levels != 1)) {
        return false;
    }
    if (LANTERN_RT_REGION_PICK(8, asked.width < served.width, asked.width > served.width) ||
        LANTERN_RT_REGION_PICK(9, false, asked.height > served.height)) {
        return false;
    }
    return LANTERN_RT_REGION_PICK(10, true, asked.width != served.width || asked.height != served.height);
}

struct Key {
    std::uint64_t base = 0;
    std::uint32_t width = 0, height = 0, format = 0;
    bool operator==(const Key&) const = default;
};

inline Key KeyOf(const Shape& asked) {
    return {asked.base, asked.width, asked.height, asked.format};
}

inline bool KeepRegion(std::uint64_t made_for_uid, std::uint64_t source_uid) {
    return made_for_uid == source_uid;
}

inline constexpr std::uint32_t MaxRegions = 256;

}
