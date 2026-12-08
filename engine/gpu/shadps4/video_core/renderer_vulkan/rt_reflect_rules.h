// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cmath>
#include <cstddef>
#include <array>
#include <cstdint>
#include <cstring>
#include <span>

#ifdef LANTERN_RT_REFLECT_MUTANTS
namespace Vulkan::RtReflect {
inline int g_mutant = 0;
inline constexpr int kMutants = 17;
}
#define LANTERN_RT_REFLECT_PICK(n, wrong, right) (::Vulkan::RtReflect::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_RT_REFLECT_PICK(n, wrong, right) (right)
#endif

namespace Vulkan::RtReflect {

inline constexpr std::uint32_t FlagHistory = 1u;
inline constexpr std::uint32_t FlagSun = 2u;
inline constexpr std::uint32_t FlagFallback = 4u;
inline constexpr float RoughCut = 0.5f;
inline constexpr float MaxDistance = 60.0f;
inline constexpr float HistoryBlend = 1.0f;
inline constexpr float SkyScale = 1.0f;
inline constexpr float GlossPowerScale = 13.0f;
inline constexpr std::size_t CompositeImages = 12;
inline constexpr std::size_t CompositeReflectionSlot = 6;
inline constexpr std::size_t SsrDrawImages = 6;
inline constexpr std::uint64_t WaterLogHashes[] = {0xe3021062, 0xd79de945};

struct Push {
    std::uint32_t buf_off = 0;
    std::uint32_t frame = 0;
    float size[2]{};
    std::uint32_t sun_off = 0;
    float sun_scale = 0.0f;
    float pad[2]{};
    float sun_color[4]{};
    float rough_cut = RoughCut;
    float max_distance = MaxDistance;
    float blend = HistoryBlend;
    std::uint32_t flags = 0;
};
static_assert(sizeof(Push) == 64);

inline bool Wanted(bool ray_scene_wanted, bool switch_on) {
    return LANTERN_RT_REFLECT_PICK(1, ray_scene_wanted, ray_scene_wanted && switch_on);
}

inline float Roughness(float gloss) {
    const float g = std::fmin(std::fmax(gloss, 0.0f), 1.0f);
    const float power = std::exp2(LANTERN_RT_REFLECT_PICK(2, 8.0f, GlossPowerScale) * g);
    return std::sqrt(2.0f / (power + 2.0f));
}

inline bool Traced(float gloss, float rough_cut) {
    return LANTERN_RT_REFLECT_PICK(3, Roughness(gloss) < rough_cut, Roughness(gloss) <= rough_cut);
}

inline std::uint32_t Flags(bool history, bool sun, bool fallback) {
    return (history ? FlagHistory : 0u) | (LANTERN_RT_REFLECT_PICK(4, false, sun) ? FlagSun : 0u) |
           (fallback ? FlagFallback : 0u);
}

struct Inputs {
    bool wanted = false;
    bool scene = false;
    bool pipelines = false;
    bool constants = false;
    bool normals = false;
    bool color = false;
    bool depth = false;
    bool gloss = false;
    bool spec = false;
    bool sizes_match = false;
};

inline bool Run(const Inputs& in) {
    return in.wanted && in.scene && in.pipelines && in.constants && in.normals && in.color && in.depth &&
           LANTERN_RT_REFLECT_PICK(5, true, in.gloss) && LANTERN_RT_REFLECT_PICK(6, true, in.spec) &&
           LANTERN_RT_REFLECT_PICK(7, true, in.sizes_match);
}

inline bool History(bool had_history, bool same_size, bool camera_valid) {
    return had_history && LANTERN_RT_REFLECT_PICK(8, true, same_size) && camera_valid;
}

inline bool Swap(bool result_this_frame, std::size_t image_count) {
    return result_this_frame && LANTERN_RT_REFLECT_PICK(9, image_count >= CompositeImages, image_count == CompositeImages);
}

inline bool SunUsable(bool switch_on, bool constants_this_frame) {
    return switch_on && LANTERN_RT_REFLECT_PICK(10, true, constants_this_frame);
}

inline bool GBufferUsable(std::uint32_t width, std::uint32_t height, std::uint32_t need_width,
                          std::uint32_t need_height) {
    return LANTERN_RT_REFLECT_PICK(11, width >= need_width, width >= need_width && height >= need_height);
}

inline std::uint32_t ConstantOffset(std::uint32_t packed_offset_bytes) {
    return LANTERN_RT_REFLECT_PICK(12, packed_offset_bytes, packed_offset_bytes & 0xffu);
}

struct PassSite {
    std::size_t offset;
    std::size_t bytes;
    std::array<std::uint8_t, 8> original;
    std::array<std::uint8_t, 8> patched;
};

inline constexpr PassSite PassSites[] = {
    {0x22c4fd0, 8, {0x41, 0xc6, 0x85, 0x77, 0x29, 0x00, 0x00, 0x01}, {0x41, 0xc6, 0x85, 0x74, 0x29, 0x00, 0x00, 0x01}},
    {0x22c3d2f, 2, {0x74, 0x53}, {0x66, 0x90}},
    {0x22c428d, 4, {0xd1, 0xee, 0xd1, 0xea}, {0x0f, 0x1f, 0x40, 0x00}},
    {0x22b8d80, 4, {0xc5, 0xf8, 0x28, 0xd9}, {0xc5, 0xf8, 0x28, 0xd8}},
    {0x4929c8c, 8, {0x00, 0x00, 0x80, 0xbf, 0x0a, 0xd7, 0x23, 0x3c}, {0x00, 0x00, 0xc8, 0xc2, 0x00, 0x00, 0x80, 0x3f}},
    {0x36bc008, 4, {0x00, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x00, 0x40}},
    {0xea99e1, 4, {0xbf, 0xf7, 0x9f, 0x03}, {0x23, 0x26, 0x81, 0x02}},
};
inline constexpr std::size_t PatchAddressBase = 0x400000;
inline constexpr std::size_t PassSiteCount = sizeof(PassSites) / sizeof(PassSites[0]);

enum class SiteState : std::uint8_t { Original, Patched, Other };

inline SiteState Classify(const PassSite& site, std::span<const std::uint8_t> now) {
    if (now.size() < site.bytes) {
        return SiteState::Other;
    }
    if (std::memcmp(now.data(), site.original.data(), LANTERN_RT_REFLECT_PICK(13, site.bytes - 1, site.bytes)) == 0) {
        return SiteState::Original;
    }
    if (std::memcmp(now.data(), site.patched.data(), site.bytes) == 0) {
        return SiteState::Patched;
    }
    return SiteState::Other;
}

enum class BootPlan : std::uint8_t { Leave, Write, AlreadyOn, Refuse };

inline bool PassWanted(bool setting, bool ray_scene) {
    return LANTERN_RT_REFLECT_PICK(14, setting, setting && ray_scene);
}

inline BootPlan Plan(bool wanted, std::span<const SiteState> states) {
    if (!wanted) {
        return BootPlan::Leave;
    }
    bool all_patched = true;
    for (const SiteState state : states) {
        if (state == SiteState::Other) {
            return LANTERN_RT_REFLECT_PICK(15, BootPlan::Write, BootPlan::Refuse);
        }
        all_patched = all_patched && LANTERN_RT_REFLECT_PICK(16, true, state == SiteState::Patched);
    }
    return all_patched ? BootPlan::AlreadyOn : BootPlan::Write;
}

inline bool WriteSite(SiteState state) {
    return LANTERN_RT_REFLECT_PICK(17, state != SiteState::Other, state == SiteState::Original);
}

}
