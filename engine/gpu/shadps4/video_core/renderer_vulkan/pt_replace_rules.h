// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <span>
#include <vector>

#ifdef LANTERN_PT_REPLACE_MUTANTS
namespace Vulkan::PtReplace {
inline int g_mutant = 0;
}
#define LANTERN_PT_REPLACE_PICK(n, wrong, right) (::Vulkan::PtReplace::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_PT_REPLACE_PICK(n, wrong, right) (right)
#endif

namespace Vulkan::PtReplace {

using Rgb = std::array<float, 3>;

inline constexpr std::size_t CompositeImages = 12;
inline constexpr std::size_t AmbientSlot = 7;
inline constexpr std::size_t BakedSpecularSlot = 5;
inline constexpr std::uint32_t FogVec4PerGroup = 6;
inline constexpr std::uint32_t FogColourVec4 = 1;
inline constexpr std::uint32_t MaxGroups = 64;
inline constexpr std::uint32_t HeaderWords = 8;
inline constexpr std::uint32_t GroupWords = 4;
inline constexpr std::uint32_t TableWords = HeaderWords + MaxGroups * GroupWords;
inline constexpr std::uint32_t FlagSun = 1u;
inline constexpr std::uint32_t FlagSky = 2u;
inline constexpr std::uint32_t HistoryReplace = 64u;
inline constexpr std::uint32_t HistoryStable = 128u;
inline constexpr float SkyMost = 4.0f;
inline constexpr float SkyScale = 1.0f;
inline constexpr float SunLevel = 1.0f;
inline constexpr Rgb SunColour{1.0f, 0.95f, 0.85f};
inline constexpr Rgb FallbackSky{0.035f, 0.045f, 0.06f};
inline constexpr float HitAlbedo = 0.35f;
inline constexpr float InvPi = 0.31830989f;
inline constexpr float RadianceMost = 4.0f;
inline constexpr float AlbedoMost = 0.9f;
inline constexpr float LampClearance = 0.35f;
inline constexpr float FireflySigma = 8.0f;
inline constexpr float FireflyRelative = 3.0f;
inline constexpr float LumaSigma = 4.0f;
inline constexpr float LumaRelative = 1.0f;
inline constexpr float LumaEpsilon = 1e-4f;
inline constexpr float PlaneScale = 0.02f;
inline constexpr float PlaneFloor = 1e-3f;
inline constexpr float NormalPower = 16.0f;
inline constexpr int AtrousPasses = 4;
inline constexpr int AtrousLumaSpacing = 4;
inline constexpr float StableKeep = 0.85f;
inline constexpr std::array<float, 3> AtrousKernel{0.375f, 0.25f, 0.0625f};
inline constexpr int kMutants = 41;

inline bool On(bool replace_switch, bool path_on) {
    return LANTERN_PT_REPLACE_PICK(1, replace_switch || path_on, replace_switch && path_on);
}

inline bool Swap(bool on, bool have_result, std::size_t composite_images, std::uint32_t result_width,
                 std::uint32_t result_height, std::uint32_t scene_width, std::uint32_t scene_height) {
    if (!LANTERN_PT_REPLACE_PICK(2, true, on) || !LANTERN_PT_REPLACE_PICK(3, true, have_result)) {
        return false;
    }
    if (composite_images != LANTERN_PT_REPLACE_PICK(4, composite_images, CompositeImages)) {
        return false;
    }
    return result_width == scene_width && LANTERN_PT_REPLACE_PICK(5, true, result_height == scene_height) &&
           scene_width != 0 && scene_height != 0;
}

inline std::uint32_t GroupFromAlpha(float alpha) {
    if (!std::isfinite(alpha) || alpha <= 0.0f) {
        return 0;
    }
    return std::uint32_t(LANTERN_PT_REPLACE_PICK(6, std::round(255.0f * alpha), std::trunc(255.0f * alpha)));
}

inline std::uint32_t FogGroups(std::size_t words) {
    const std::size_t per = std::size_t(FogVec4PerGroup) * 4;
    const std::size_t groups = words / LANTERN_PT_REPLACE_PICK(7, std::size_t(4), per);
    return std::uint32_t(std::min<std::size_t>(groups, LANTERN_PT_REPLACE_PICK(8, std::size_t(MaxGroups) + 1, MaxGroups)));
}

inline bool SkyFromFog(std::span<const float> fog, std::uint32_t group, Rgb& sky) {
    sky = FallbackSky;
    if (group >= FogGroups(fog.size())) {
        return false;
    }
    const std::size_t at = (std::size_t(LANTERN_PT_REPLACE_PICK(9, 0u, FogColourVec4)) + std::size_t(group) * FogVec4PerGroup) * 4;
    Rgb c{fog[at], fog[at + 1], fog[at + LANTERN_PT_REPLACE_PICK(10, 1, 2)]};
    for (float& v : c) {
        if (!std::isfinite(v) || LANTERN_PT_REPLACE_PICK(11, false, v < 0.0f)) {
            return false;
        }
        v = std::min(v * SkyScale, LANTERN_PT_REPLACE_PICK(12, 1000.0f, SkyMost));
    }
    sky = c;
    return true;
}

struct Header {
    std::uint32_t sun_base = 0;
    bool sun = false;
};

inline std::vector<std::uint32_t> PackTable(std::span<const float> fog, const Header& header) {
    std::vector<std::uint32_t> w(TableWords, 0u);
    const std::uint32_t groups = FogGroups(fog.size());
    w[0] = groups;
    w[1] = (header.sun ? FlagSun : 0u) | (groups ? FlagSky : 0u);
    w[2] = LANTERN_PT_REPLACE_PICK(13, header.sun_base * 4u, header.sun_base);
    const Rgb sun{SunColour[0] * SunLevel, SunColour[1] * SunLevel, SunColour[2] * SunLevel};
    for (int c = 0; c < 3; ++c) {
        std::memcpy(&w[4 + c], &sun[c], 4);
    }
    const float scale = SkyScale;
    std::memcpy(&w[7], &scale, 4);
    for (std::uint32_t g = 0; g < LANTERN_PT_REPLACE_PICK(14, groups ? groups - 1 : 0u, groups); ++g) {
        Rgb sky;
        const bool ok = SkyFromFog(fog, g, sky);
        const std::size_t at = HeaderWords + std::size_t(g) * GroupWords;
        for (int c = 0; c < 3; ++c) {
            std::memcpy(&w[at + c], &sky[c], 4);
        }
        w[at + 3] = ok ? 1u : 0u;
    }
    return w;
}

inline Rgb SkyAt(std::span<const std::uint32_t> table, std::uint32_t group) {
    if (table.size() < TableWords || (table[1] & FlagSky) == 0u || group >= table[0]) {
        return FallbackSky;
    }
    const std::size_t at = HeaderWords + std::size_t(group) * GroupWords;
    if (table[at + 3] == 0u) {
        return FallbackSky;
    }
    Rgb c;
    for (int i = 0; i < 3; ++i) {
        std::memcpy(&c[i], &table[at + i], 4);
    }
    return c;
}

inline Rgb LampDiffuse(const Rgb& colour, float d2, float inv_r2, float n_dot_l) {
    const float atten = std::max(0.0f, 1.0f / LANTERN_PT_REPLACE_PICK(15, std::sqrt(d2), d2) - inv_r2);
    const float ndl = std::max(LANTERN_PT_REPLACE_PICK(16, std::fabs(n_dot_l), n_dot_l), 0.0f);
    return {colour[0] * atten * ndl, colour[1] * atten * ndl, colour[2] * atten * ndl};
}

inline Rgb SunAtHit(const Rgb& sun, float n_dot_l, bool visible) {
    if (!LANTERN_PT_REPLACE_PICK(17, true, visible) || !(n_dot_l > 0.0f)) {
        return {0.0f, 0.0f, 0.0f};
    }
    const float k = HitAlbedo * LANTERN_PT_REPLACE_PICK(18, 1.0f, InvPi) * n_dot_l;
    return {sun[0] * k, sun[1] * k, sun[2] * k};
}

inline Rgb BounceAlbedo(bool seen, const Rgb& albedo) {
    if (!LANTERN_PT_REPLACE_PICK(23, true, seen)) {
        return {HitAlbedo, HitAlbedo, HitAlbedo};
    }
    Rgb a;
    for (int c = 0; c < 3; ++c) {
        a[c] = std::isfinite(albedo[c]) ? std::clamp(albedo[c], 0.0f, LANTERN_PT_REPLACE_PICK(24, 1.5f, AlbedoMost)) : HitAlbedo;
    }
    return a;
}

inline bool FogTraced(bool replace_on, bool have_scene, bool pass_ready, bool classic) {
    return LANTERN_PT_REPLACE_PICK(25, true, replace_on) && LANTERN_PT_REPLACE_PICK(26, true, have_scene) &&
           LANTERN_PT_REPLACE_PICK(30, true, pass_ready) && LANTERN_PT_REPLACE_PICK(27, true, classic);
}

inline float FogShadowAt(float begin, float end, float along) {
    return LANTERN_PT_REPLACE_PICK(28, begin, std::clamp(along, begin, end));
}

inline float FogShadowReach(float dist) {
    return std::max(dist - LANTERN_PT_REPLACE_PICK(29, 0.0f, LampClearance), 0.0f);
}

inline Rgb MissRadiance(const Rgb& sky) {
    return sky;
}

inline Rgb Irradiance(const Rgb& sum, int rays) {
    if (rays <= 0) {
        return {0.0f, 0.0f, 0.0f};
    }
    Rgb r;
    for (int c = 0; c < 3; ++c) {
        const float v = sum[c] / float(LANTERN_PT_REPLACE_PICK(19, 1, rays));
        r[c] = std::isfinite(v) ? std::clamp(v, 0.0f, LANTERN_PT_REPLACE_PICK(20, 1e9f, RadianceMost)) : 0.0f;
    }
    return r;
}

inline std::uint32_t History(std::uint32_t history, bool replace, bool path) {
    return replace && LANTERN_PT_REPLACE_PICK(21, true, path) ? (history | HistoryReplace) : history;
}

inline bool SkipScreenComposite(std::uint32_t history) {
    return LANTERN_PT_REPLACE_PICK(22, false, (history & HistoryReplace) != 0u);
}

inline float Luma(const Rgb& c) {
    return 0.299f * c[0] + 0.587f * c[1] + 0.114f * c[2];
}

struct Moments {
    float w = 0.0f, m1 = 0.0f, m2 = 0.0f;
    void Add(float weight, float l) {
        w += weight;
        m1 += weight * l;
        m2 += weight * l * l;
    }
    [[nodiscard]] float Mean() const { return w > 1e-4f ? m1 / w : 0.0f; }
    [[nodiscard]] float Sd() const {
        if (!(w > 1e-4f)) {
            return 0.0f;
        }
        const float m = m1 / w;
        return std::sqrt(std::max(m2 / w - m * m, 0.0f));
    }
};

inline float FireflyLimit(const Moments& m) {
    if (!(m.w > 1e-4f)) {
        return std::numeric_limits<float>::infinity();
    }
    return m.Mean() * (1.0f + FireflyRelative) + LANTERN_PT_REPLACE_PICK(31, 0.0f, FireflySigma) * m.Sd();
}

inline Rgb ClampFirefly(const Rgb& c, float limit) {
    const float l = Luma(c);
    if (!LANTERN_PT_REPLACE_PICK(32, false, l > limit)) {
        return c;
    }
    if (LANTERN_PT_REPLACE_PICK(33, true, false)) {
        return {std::min(c[0], limit), std::min(c[1], limit), std::min(c[2], limit)};
    }
    const float k = limit / l;
    return {c[0] * k, c[1] * k, c[2] * k};
}

inline float GeometryWeight(float plane, float z, float n_dot) {
    if (!(z > 0.0f)) {
        return 0.0f;
    }
    const float g = std::exp(-plane / (PlaneScale * z + PlaneFloor)) * std::pow(std::max(n_dot, 0.0f), NormalPower);
    return LANTERN_PT_REPLACE_PICK(35, 1.0f, g);
}

inline float LumaWeight(float l, float centre, float sd) {
    const float w =
        std::exp(-std::fabs(l - centre) / (LumaSigma * sd + LumaRelative * std::max(l, centre) + LumaEpsilon));
    return LANTERN_PT_REPLACE_PICK(34, 1.0f, w);
}

inline bool AtrousLuma(int spacing) {
    return LANTERN_PT_REPLACE_PICK(41, true, spacing >= AtrousLumaSpacing);
}

inline int AtrousSpacing(int pass) {
    return LANTERN_PT_REPLACE_PICK(36, 1, 1 << pass);
}

inline Rgb ClipToBox(const Rgb& h, const Rgb& lo, const Rgb& hi) {
    if (LANTERN_PT_REPLACE_PICK(37, true, false)) {
        return h;
    }
    return {std::clamp(h[0], lo[0], hi[0]), std::clamp(h[1], lo[1], hi[1]), std::clamp(h[2], lo[2], hi[2])};
}

inline Rgb StableBlend(const Rgb& cur, const Rgb& hist, float conf) {
    const float k = LANTERN_PT_REPLACE_PICK(39, 0.0f, StableKeep) *
                    std::clamp(LANTERN_PT_REPLACE_PICK(38, 1.0f, conf), 0.0f, 1.0f);
    return {cur[0] + (hist[0] - cur[0]) * k, cur[1] + (hist[1] - cur[1]) * k, cur[2] + (hist[2] - cur[2]) * k};
}

inline std::uint32_t StableHistory(std::uint32_t history, bool replace, bool stable_valid) {
    return replace && LANTERN_PT_REPLACE_PICK(40, true, stable_valid) ? (history | HistoryStable) : history;
}

struct Surface {
    std::array<float, 3> n{}, p{};
    bool valid = false;
};

struct Plane {
    int w = 0, h = 0;
    std::vector<Surface> s;
    [[nodiscard]] bool Inside(int x, int y) const { return x >= 0 && y >= 0 && x < w && y < h; }
    [[nodiscard]] const Surface& At(int x, int y) const { return s[std::size_t(y) * std::size_t(w) + std::size_t(x)]; }
};

inline float PairWeight(const Surface& a, const Surface& b) {
    if (!a.valid || !b.valid) {
        return 0.0f;
    }
    const float plane =
        std::fabs(a.n[0] * (b.p[0] - a.p[0]) + a.n[1] * (b.p[1] - a.p[1]) + a.n[2] * (b.p[2] - a.p[2]));
    return GeometryWeight(plane, a.p[2], a.n[0] * b.n[0] + a.n[1] * b.n[1] + a.n[2] * b.n[2]);
}

inline Moments Around(const Plane& g, std::span<const Rgb> in, int x, int y, bool with_centre) {
    Moments m;
    const Surface& c = g.At(x, y);
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            if ((dx == 0 && dy == 0 && !with_centre) || !g.Inside(x + dx, y + dy)) {
                continue;
            }
            const float w = PairWeight(c, g.At(x + dx, y + dy));
            if (w > 0.0f) {
                m.Add(w, Luma(in[std::size_t(y + dy) * std::size_t(g.w) + std::size_t(x + dx)]));
            }
        }
    }
    return m;
}

inline std::vector<Rgb> Firefly(const Plane& g, std::span<const Rgb> in) {
    std::vector<Rgb> out(in.begin(), in.end());
    for (int y = 0; y < g.h; ++y) {
        for (int x = 0; x < g.w; ++x) {
            const std::size_t i = std::size_t(y) * std::size_t(g.w) + std::size_t(x);
            out[i] = g.s[i].valid ? ClampFirefly(in[i], FireflyLimit(Around(g, in, x, y, false))) : Rgb{0.0f, 0.0f, 0.0f};
        }
    }
    return out;
}

inline std::vector<Rgb> Atrous(const Plane& g, std::span<const Rgb> in, int spacing) {
    std::vector<Rgb> out(in.size(), Rgb{0.0f, 0.0f, 0.0f});
    for (int y = 0; y < g.h; ++y) {
        for (int x = 0; x < g.w; ++x) {
            const std::size_t i = std::size_t(y) * std::size_t(g.w) + std::size_t(x);
            const Surface& c = g.s[i];
            if (!c.valid) {
                continue;
            }
            const float lc = Luma(in[i]);
            const bool luma = AtrousLuma(spacing);
            const float sd = luma ? Around(g, in, x, y, true).Sd() : 0.0f;
            Rgb sum{0.0f, 0.0f, 0.0f};
            float wsum = 0.0f;
            for (int dy = -2; dy <= 2; ++dy) {
                for (int dx = -2; dx <= 2; ++dx) {
                    const int tx = x + dx * spacing, ty = y + dy * spacing;
                    if (!g.Inside(tx, ty)) {
                        continue;
                    }
                    const std::size_t t = std::size_t(ty) * std::size_t(g.w) + std::size_t(tx);
                    const float w = AtrousKernel[std::size_t(std::abs(dx))] * AtrousKernel[std::size_t(std::abs(dy))] *
                                    PairWeight(c, g.s[t]) * (luma ? LumaWeight(Luma(in[t]), lc, sd) : 1.0f);
                    for (int k = 0; k < 3; ++k) {
                        sum[k] += in[t][k] * w;
                    }
                    wsum += w;
                }
            }
            out[i] = wsum > 1e-5f ? Rgb{sum[0] / wsum, sum[1] / wsum, sum[2] / wsum} : in[i];
        }
    }
    return out;
}

inline std::vector<Rgb> Denoise(const Plane& g, std::span<const Rgb> in) {
    std::vector<Rgb> d = Firefly(g, in);
    for (int pass = 0; pass < AtrousPasses; ++pass) {
        d = Atrous(g, d, AtrousSpacing(pass));
    }
    return d;
}

inline std::vector<Rgb> Stable(const Plane& g, std::span<const Rgb> cur, std::span<const Rgb> prev, bool prev_valid) {
    std::vector<Rgb> out(cur.begin(), cur.end());
    if (!prev_valid) {
        return out;
    }
    for (int y = 0; y < g.h; ++y) {
        for (int x = 0; x < g.w; ++x) {
            const std::size_t i = std::size_t(y) * std::size_t(g.w) + std::size_t(x);
            if (!g.s[i].valid) {
                continue;
            }
            Rgb lo = cur[i], hi = cur[i];
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    if (!g.Inside(x + dx, y + dy) || !g.At(x + dx, y + dy).valid) {
                        continue;
                    }
                    const Rgb& n = cur[std::size_t(y + dy) * std::size_t(g.w) + std::size_t(x + dx)];
                    for (int k = 0; k < 3; ++k) {
                        lo[k] = std::min(lo[k], n[k]);
                        hi[k] = std::max(hi[k], n[k]);
                    }
                }
            }
            out[i] = StableBlend(cur[i], ClipToBox(prev[i], lo, hi), 1.0f);
        }
    }
    return out;
}

}
