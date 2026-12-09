// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include "rt_lamp_rules.h"

#ifdef LANTERN_PATH_LIGHT_RULES_MUTANTS
namespace Vulkan::PathLight {
inline int g_mutant = 0;
}
#define LANTERN_PATH_LIGHT_PICK(n, wrong, right) (::Vulkan::PathLight::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_PATH_LIGHT_PICK(n, wrong, right) (right)
#endif

namespace Vulkan::PathLight {

using Vec3 = std::array<float, 3>;

inline float Dot(const Vec3& a, const Vec3& b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

inline float Saturate(float v) {
    return std::clamp(v, 0.0f, 1.0f);
}

inline float Attenuation(float d2, float inv_r2) {
    if (!(d2 > 0.0f) || !(inv_r2 > 0.0f)) {
        return 0.0f;
    }
    return std::max(0.0f, 1.0f / d2 - LANTERN_PATH_LIGHT_PICK(1, 0.0f, inv_r2));
}

inline float Window(float d2, float inv_r2) {
    return 1.0f - Saturate(LANTERN_PATH_LIGHT_PICK(2, d2, d2 * inv_r2));
}

inline constexpr float GlossRange = 13.0f, SpecDamping = 0.0100021362f;

inline float SpecPower(float gloss, float narrow) {
    const float p = std::exp2(GlossRange * Saturate(gloss));
    if (!(narrow > 0.0f) || !std::isfinite(narrow)) {
        return LANTERN_PATH_LIGHT_PICK(3, 1.0f, p);
    }
    return std::max(1.0f, narrow * p / (SpecDamping * p + narrow));
}

inline float DiffuseTerm(float n_dot_l, float wrap) {
    if (wrap <= 0.0f) {
        return Saturate(n_dot_l);
    }
    return std::max(0.0f, n_dot_l + wrap) / (1.0f + LANTERN_PATH_LIGHT_PICK(4, 1.0f, 2.0f) * wrap);
}

inline constexpr float SpecularNlPower = 0.0999755859f;

struct Surface {
    Vec3 position{};
    Vec3 normal{};
    float gloss = 0.0f;
    float wrap = 0.0f;
    Vec3 f0{};
    float mask = 1.0f;
};

struct Light {
    Vec3 position{};
    float inv_r2 = 0.0f;
    Vec3 diffuse{};
    float narrow = 0.0f;
    Vec3 specular{};
};

struct Shade {
    Vec3 diffuse{};
    Vec3 specular{};
    [[nodiscard]] float Luminance() const {
        const Vec3 w{0.2126f, 0.7152f, 0.0722f};
        return Dot(diffuse, w) + Dot(specular, w);
    }
};

inline Vec3 Normalized(const Vec3& v) {
    const float len = std::sqrt(Dot(v, v));
    if (!(len > 1e-12f)) {
        return {0.0f, 0.0f, 0.0f};
    }
    return {v[0] / len, v[1] / len, v[2] / len};
}

inline Shade GameShade(const Surface& s, const Light& light, bool specular_nl) {
    Shade out;
    const Vec3 d{light.position[0] - s.position[0], light.position[1] - s.position[1],
                 light.position[2] - s.position[2]};
    const float d2 = Dot(d, d);
    const float atten = Attenuation(d2, light.inv_r2);
    if (!(atten > 0.0f)) {
        return out;
    }
    const Vec3 l = Normalized(d);
    const Vec3 v = Normalized({-s.position[0], -s.position[1], -s.position[2]});
    const Vec3 h = Normalized({l[0] + v[0], l[1] + v[1], l[2] + v[2]});
    const float n_dot_l = Dot(s.normal, l);
    const float dk = DiffuseTerm(n_dot_l, s.wrap);
    for (int i = 0; i < 3; ++i) {
        out.diffuse[i] = s.mask * light.diffuse[i] * atten * dk * (1.0f - 0.5f * s.f0[i]);
    }
    const float power = SpecPower(s.gloss, light.narrow);
    float spec = std::pow(Saturate(Dot(s.normal, h)), power) * Window(d2, light.inv_r2) * (power / 8.0f + 0.25f);
    if (LANTERN_PATH_LIGHT_PICK(5, !specular_nl, specular_nl)) {
        spec *= std::pow(Saturate(n_dot_l), SpecularNlPower);
    }
    for (int i = 0; i < 3; ++i) {
        out.specular[i] = s.mask * s.f0[i] * light.specular[i] * spec;
    }
    return out;
}

inline constexpr std::array<std::uint32_t, 7> ColourWords{4, 5, 6, 8, 9, 10, 12};

inline void Suppress(std::span<std::uint32_t> record) {
    for (const std::uint32_t word : ColourWords) {
        if (word < record.size() && LANTERN_PATH_LIGHT_PICK(6, word != 12, true)) {
            record[word] = 0;
        }
    }
}

struct Reservoir {
    std::uint32_t light = 0;
    float weight_sum = 0.0f;
    float target = 0.0f;
    float m = 0.0f;

    bool Update(std::uint32_t candidate, float candidate_target, float source_pdf, float u) {
        m += 1.0f;
        if (!(candidate_target > 0.0f) || !(source_pdf > 0.0f) || !std::isfinite(candidate_target)) {
            return false;
        }
        const float w = candidate_target / source_pdf;
        weight_sum += w;
        if (LANTERN_PATH_LIGHT_PICK(7, u * weight_sum < candidate_target, u * weight_sum < w)) {
            light = candidate;
            target = candidate_target;
            return true;
        }
        return false;
    }

    [[nodiscard]] float Weight() const {
        if (!(target > 0.0f) || !(m > 0.0f)) {
            return 0.0f;
        }
        const float w = weight_sum / (LANTERN_PATH_LIGHT_PICK(8, 1.0f, m) * target);
        return std::isfinite(w) ? w : 0.0f;
    }

    void CapHistory(float cap) {
        if (m > cap && LANTERN_PATH_LIGHT_PICK(9, false, cap > 0.0f)) {
            weight_sum *= cap / m;
            m = cap;
        }
    }

    bool Merge(const Reservoir& other, float target_here, float u) {
        const float before = m;
        const float w = target_here * other.Weight() * other.m;
        m = before + other.m;
        if (!(w > 0.0f) || !std::isfinite(w)) {
            return false;
        }
        weight_sum += w;
        if (u * weight_sum < w) {
            light = other.light;
            target = target_here;
            return true;
        }
        return false;
    }
};

inline constexpr float TemporalDepth = 0.03f, TemporalNormal = 0.9f;

inline bool TemporalValid(float depth, float previous_depth, const Vec3& normal, const Vec3& previous_normal,
                          bool on_screen) {
    if (!on_screen || !(depth > 0.0f) || !(previous_depth > 0.0f)) {
        return false;
    }
    if (std::abs(depth - previous_depth) > LANTERN_PATH_LIGHT_PICK(10, 0.3f, TemporalDepth) * depth) {
        return false;
    }
    return Dot(normal, previous_normal) > TemporalNormal;
}

struct Inputs {
    bool option = false;
    bool scene = false;
    bool pipelines = false;
    bool images = false;
    bool targets = false;
    bool records = false;
};

inline bool Substitute(const Inputs& in) {
    return in.option && in.scene && in.pipelines && in.images && in.targets &&
           LANTERN_PATH_LIGHT_PICK(11, true, in.records);
}

inline constexpr float ListedF0 = 0.04f;
inline constexpr float ListedNearMetres = 0.35f;

inline Vec3 ListedDiffuse(const Vec3& colour, float d2, float inv_r2, float n_dot_l) {
    const float near = LANTERN_PATH_LIGHT_PICK(28, 0.0f, ListedNearMetres * ListedNearMetres);
    const float k = Attenuation(std::max(d2, near), inv_r2) * DiffuseTerm(n_dot_l, 0.0f) *
                    (1.0f - 0.5f * LANTERN_PATH_LIGHT_PICK(12, 0.0f, ListedF0));
    return {colour[0] * k, colour[1] * k, colour[2] * k};
}

struct DirectPixel {
    Vec3 snap0{}, cur0{}, snap1{}, cur1{};
    float tile_weight = 0.0f;
    float tile_free = 0.0f;
    float tile_visible = 0.0f;
    Vec3 listed{};
    float listed_weight = 0.0f;
    float listed_visible = 0.0f;
    float fade = 1.0f;
};

struct DirectOut {
    Vec3 light0{}, light1{};
};

inline float VisibleShare(float visible, float weight) {
    if (!(weight > 0.0f)) {
        return 1.0f;
    }
    return Saturate(visible / weight);
}

inline DirectOut ShadowOnly(const DirectPixel& p) {
    DirectOut out;
    const float ratio = VisibleShare(p.tile_free + p.tile_visible + p.listed_visible, p.tile_weight + p.listed_weight);
    const float scale = 1.0f + (ratio - 1.0f) * p.fade;
    for (int i = 0; i < 3; ++i) {
        out.light0[i] = p.snap0[i] + std::max(p.cur0[i] - p.snap0[i], 0.0f) * scale;
        out.light1[i] = p.snap1[i] + std::max(p.cur1[i] - p.snap1[i], 0.0f) * scale;
    }
    return out;
}

inline DirectOut Direct(const DirectPixel& p) {
    DirectOut out;
    const float tile = VisibleShare(p.tile_free + p.tile_visible,
                                    p.tile_weight + LANTERN_PATH_LIGHT_PICK(13, p.listed_weight, 0.0f));
    const float tile_scale = 1.0f + (LANTERN_PATH_LIGHT_PICK(14, 1.0f, tile) - 1.0f) * p.fade;
    const float listed = VisibleShare(p.listed_visible, p.listed_weight);
    const float listed_scale = 1.0f + (listed - 1.0f) * LANTERN_PATH_LIGHT_PICK(15, 1.0f, p.fade);
    for (int i = 0; i < 3; ++i) {
        const float game0 = std::max(p.cur0[i] - p.snap0[i], 0.0f) * tile_scale;
        const float game1 = std::max(p.cur1[i] - p.snap1[i], 0.0f) * tile_scale;
        const float added = p.listed[i] * LANTERN_PATH_LIGHT_PICK(16, 1.0f, listed_scale);
        out.light0[i] = p.snap0[i] + game0 + added;
        out.light1[i] = p.snap1[i] + game1 + LANTERN_PATH_LIGHT_PICK(17, added, 0.0f);
    }
    return out;
}

inline bool DirectWanted(bool option, bool path_on, bool rays, bool game_lights) {
    return option && LANTERN_PATH_LIGHT_PICK(18, true, path_on) && rays && game_lights;
}

inline const char* DirectOff(bool option, bool path_on, bool rays, bool game_lights) {
    if (!path_on) {
        return "path tracing is off";
    }
    if (!option) {
        return "LANTERN_RT_PATH_DIRECT=0";
    }
    if (!rays) {
        return "the ray traced scene is not ready";
    }
    if (!game_lights) {
        return "the game's light list is off";
    }
    return nullptr;
}

inline const char* SunOff(bool option, bool path_on) {
    if (!path_on) {
        return "path tracing is off";
    }
    return option ? nullptr : "LANTERN_RT_PATH_SUN=0";
}

inline const char* BounceLightsOff(bool option, bool path_bounce, bool buffer) {
    if (!path_bounce) {
        return "the bounce is not in path mode (path tracing off or no ray traced scene)";
    }
    if (!option) {
        return "LANTERN_RT_PATH_BOUNCE_LIGHTS=0";
    }
    return buffer ? nullptr : "its light buffer could not be made";
}

struct ListedCount {
    std::uint32_t moving = 0, drawn_here = 0, drawn_before = 0, already = 0, dark = 0, added = 0, dropped = 0,
                  bounded = 0;
};

inline constexpr std::size_t ColourAt = 4;
inline constexpr float GameLightColourMost = 8.0f;

inline float BrightestChannel(const RtLamps::Record& record) {
    float most = 0.0f;
    for (std::size_t i = 0; i < 3; ++i) {
        const float v = RtLamps::Word(record, ColourAt + i);
        if (std::isfinite(v)) {
            most = std::max(most, v);
        }
    }
    return most;
}

inline float ListedColourMost(std::span<const RtLamps::Drawn> tile_lights) {
    float most = 0.0f;
    for (const RtLamps::Drawn& tile : tile_lights) {
        most = std::max(most, BrightestChannel(tile.record));
    }
    most = std::min(most, GameLightColourMost);
    return LANTERN_PATH_LIGHT_PICK(39, GameLightColourMost, most > 0.0f ? most : GameLightColourMost);
}

inline bool BoundColour(RtLamps::Record& record, float most) {
    std::array<float, 3> c{};
    bool changed = false;
    for (std::size_t i = 0; i < 3; ++i) {
        c[i] = RtLamps::Word(record, ColourAt + i);
        if (LANTERN_PATH_LIGHT_PICK(40, false, !std::isfinite(c[i]) || c[i] < 0.0f)) {
            c[i] = 0.0f;
            changed = true;
        }
    }
    const float peak = std::max({c[0], c[1], c[2]});
    if (peak > most) {
        const float scale = most / peak;
        for (float& v : c) {
            v = LANTERN_PATH_LIGHT_PICK(38, std::min(v, most), v * scale);
        }
        changed = true;
    }
    for (std::size_t i = 0; i < 3; ++i) {
        record[ColourAt + i] = std::bit_cast<std::uint32_t>(c[i]);
    }
    return changed;
}

inline bool Near(const std::array<float, 3>& a, const std::array<float, 3>& b, float tolerance_squared) {
    const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return dx * dx + dy * dy + dz * dz <= tolerance_squared;
}

struct LampTrace {
    std::uint32_t pick = 0;
    bool every_frame = false;
    bool soft = false;
};

inline constexpr float SoftLampRadiusMetres = 0.1f;
inline constexpr float SoftLampBlend = 0.15f;

inline constexpr std::uint32_t PathLampKeep = 3;

inline constexpr int QualityFast = 0, QualityHigh = 1, QualityEveryLamp = 2;

inline LampTrace LampTraceFor(bool direct, std::uint32_t lamp_pick, bool soft_option = true, int quality = QualityHigh) {
    if (!LANTERN_PATH_LIGHT_PICK(31, false, direct)) {
        return {lamp_pick, false, false};
    }
    if (LANTERN_PATH_LIGHT_PICK(42, false, quality <= QualityFast)) {
        return {lamp_pick, false, false};
    }
    if (LANTERN_PATH_LIGHT_PICK(43, false, quality >= QualityEveryLamp)) {
        return {0u, true, soft_option};
    }
    return {LANTERN_PATH_LIGHT_PICK(32, lamp_pick, lamp_pick == 0 ? 0u : PathLampKeep), LANTERN_PATH_LIGHT_PICK(33, false, true),
            LANTERN_PATH_LIGHT_PICK(34, true, soft_option)};
}

inline std::uint32_t LampSteps(const LampTrace& trace) {
    return trace.pick | (LANTERN_PATH_LIGHT_PICK(35, false, trace.soft) ? RtLamps::SoftBit : 0u);
}

inline const char* SoftLampsOff(bool option, bool direct, int quality = QualityHigh) {
    if (!direct) {
        return "path traced direct light is off";
    }
    if (!option) {
        return "LANTERN_RT_PATH_SOFT_LAMPS=0";
    }
    return quality <= QualityFast ? "path tracing quality is Fast (LANTERN_RT_PATH_QUALITY=0)" : nullptr;
}

inline bool ListedWholeReach(bool direct, bool every_tile) {
    return LANTERN_PATH_LIGHT_PICK(30, direct, direct || every_tile);
}

inline std::vector<RtLamps::Lamp> ListedOnce(std::span<const RtLamps::Placed> frame,
                                             std::span<const RtLamps::Drawn> tile_lights,
                                             const RtLamps::DrawnLights& drawn,
                                             std::span<const std::array<float, 3>> added_this_frame,
                                             const std::array<float, 12>& view_to_world, std::size_t limit,
                                             ListedCount& count) {
    struct Candidate {
        float importance;
        std::size_t index;
    };
    std::vector<Candidate> ranked;
    std::vector<RtLamps::Rect> rects;
    for (std::size_t i = 0; i < frame.size(); ++i) {
        const RtLamps::Placed& light = frame[i];
        if (LANTERN_PATH_LIGHT_PICK(29, false, (light.flags & RtLamps::LightMoving) != 0)) {
            ++count.moving;
            continue;
        }
        const float tolerance = light.tolerance > 0.0f ? light.tolerance : RtLamps::SameLightTolerance(light.record);
        if (std::ranges::any_of(tile_lights, [&](const RtLamps::Drawn& d) {
                return RtLamps::SameLight(light.record, d.record, tolerance);
            })) {
            ++count.drawn_here;
            continue;
        }
        const auto world =
            light.placed_in_world ? light.world : RtLamps::ViewToWorld(view_to_world, light.record).position;
        rects.clear();
        drawn.Near(world, tolerance, rects);
        if (LANTERN_PATH_LIGHT_PICK(25, false, !rects.empty())) {
            ++count.drawn_before;
            continue;
        }
        if (LANTERN_PATH_LIGHT_PICK(26, false, std::ranges::any_of(added_this_frame, [&](const auto& p) {
                return Near(p, world, tolerance);
            }))) {
            ++count.already;
            continue;
        }
        const float importance = RtLamps::Importance(light.record);
        if (!(importance > 0.0f)) {
            ++count.dark;
            continue;
        }
        ranked.push_back({importance, i});
    }
    std::ranges::sort(ranked, [](const Candidate& a, const Candidate& b) {
        return a.importance != b.importance ? a.importance > b.importance : a.index < b.index;
    });
    const std::size_t take = std::min(ranked.size(), limit);
    count.dropped += std::uint32_t(ranked.size() - take);
    count.added += std::uint32_t(take);
    const float most = ListedColourMost(tile_lights);
    std::vector<RtLamps::Lamp> out;
    out.reserve(take);
    for (std::size_t k = 0; k < take; ++k) {
        const RtLamps::Placed& light = frame[ranked[k].index];
        out.push_back({light.record, {LANTERN_PATH_LIGHT_PICK(27, light.rect.Clip({0, 0, 8, 8}), light.rect)}});
        if (LANTERN_PATH_LIGHT_PICK(37, false, true) && BoundColour(out.back().record, most)) {
            ++count.bounded;
        }
    }
    return out;
}

inline bool MoreSamples(bool option, int quality) {
    return option && LANTERN_PATH_LIGHT_PICK(44, true, quality >= QualityHigh);
}

inline const char* QualityName(int quality) {
    return quality <= QualityFast ? "fast" : quality >= QualityEveryLamp ? "every lamp" : "high";
}

inline constexpr float SunConeTan = 0.02f;
inline constexpr std::uint32_t PathSunRays = 2, PathSunRaysMore = 4;
inline constexpr Vec3 SunColour{1.0f, 0.95f, 0.85f};

struct SunTrace {
    std::uint32_t rays = 1;
    bool animate = false;
};

inline SunTrace Sun(bool path_sun, std::uint32_t rays, bool jittered, bool more = false) {
    if (!LANTERN_PATH_LIGHT_PICK(19, true, path_sun)) {
        return {rays, false};
    }
    const std::uint32_t path_rays = LANTERN_PATH_LIGHT_PICK(36, false, more) ? PathSunRaysMore : PathSunRays;
    return {std::max(rays, LANTERN_PATH_LIGHT_PICK(20, rays, path_rays)), LANTERN_PATH_LIGHT_PICK(21, true, jittered)};
}

inline constexpr std::uint32_t BounceHeadWords = 4, BounceLightWords = 8, BounceMaxLights = 1024;
inline constexpr std::uint32_t BounceShadowAt = 7;
inline constexpr std::uint32_t BounceCandidates = 8;
inline constexpr std::size_t BounceRecordWords = 7;

inline std::vector<std::uint32_t> PackBounceLights(std::span<const RtLamps::Placed> lights) {
    std::vector<std::uint32_t> out(BounceHeadWords, 0u);
    std::uint32_t count = 0;
    for (const RtLamps::Placed& light : lights) {
        if (count == LANTERN_PATH_LIGHT_PICK(23, ~0u, BounceMaxLights)) {
            break;
        }
        if (LANTERN_PATH_LIGHT_PICK(22, false, (light.flags & RtLamps::LightMoving) != 0)) {
            continue;
        }
        const std::size_t at = out.size();
        out.resize(at + BounceLightWords, 0u);
        RtLamps::Record record = light.record;
        if (LANTERN_PATH_LIGHT_PICK(41, false, true)) {
            BoundColour(record, GameLightColourMost);
        }
        std::copy_n(record.begin(), BounceRecordWords, out.data() + at);
        const bool shadowed = light.record[RtLamps::NoShadowAt] != RtLamps::NoShadowMark;
        out[at + BounceShadowAt] = LANTERN_PATH_LIGHT_PICK(24, !shadowed, shadowed) ? 1u : 0u;
        ++count;
    }
    out[0] = count;
    return out;
}

inline constexpr int kMutants = 44;

}
