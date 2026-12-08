// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "gpu/shadps4/video_core/renderer_vulkan/path_trace_rules.h"
#include "gpu/shadps4/video_core/renderer_vulkan/pt_replace_rules.h"

#ifdef _WIN32
#include <process.h>
#define LANTERN_PID _getpid()
#else
#include <unistd.h>
#define LANTERN_PID getpid()
#endif

namespace {
namespace R = Vulkan::PtReplace;
namespace P = Vulkan::PathTrace;
int g_failed = 0;

void Expect(bool ok, [[maybe_unused]] const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_PT_REPLACE_MUTANTS
        std::printf("FAILED: %s\n", what);
#endif
    }
}

bool Near(float a, float b, float eps = 1e-5f) {
    return std::fabs(a - b) <= eps;
}

std::vector<float> Fog(std::uint32_t groups) {
    std::vector<float> f(std::size_t(groups) * R::FogVec4PerGroup * 4, 0.0f);
    for (std::uint32_t g = 0; g < groups; ++g) {
        for (std::uint32_t k = 0; k < R::FogVec4PerGroup; ++k) {
            for (int c = 0; c < 4; ++c) {
                f[(std::size_t(g) * R::FogVec4PerGroup + k) * 4 + c] = 0.01f * float(g + 1) + 0.1f * float(k) + 0.001f * float(c);
            }
        }
    }
    return f;
}

void TestOn() {
    Expect(R::On(true, true), "the replace switch with path tracing on replaces");
    Expect(!R::On(true, false), "the replace switch alone does nothing while path tracing is off");
    Expect(!R::On(false, true), "path tracing without the replace switch keeps the game's ambient");
    Expect(!R::On(false, false), "everything off stays off");
}

void TestSwap() {
    Expect(R::Swap(true, true, 12, 1920, 1080, 1920, 1080), "a ready result of the scene's size swaps the composite slots");
    Expect(!R::Swap(false, true, 12, 1920, 1080, 1920, 1080), "replace off never swaps (picture byte-identical)");
    Expect(!R::Swap(true, false, 12, 1920, 1080, 1920, 1080), "no traced result this frame keeps the game's lightmap");
    Expect(!R::Swap(true, true, 11, 1920, 1080, 1920, 1080), "a composite with another image count is left alone");
    Expect(!R::Swap(true, true, 12, 1280, 1080, 1920, 1080), "a result of another width is not sampled");
    Expect(!R::Swap(true, true, 12, 1920, 720, 1920, 1080), "a result of another height is not sampled");
    Expect(!R::Swap(true, true, 12, 0, 0, 0, 0), "an empty scene never swaps");
    Expect(R::AmbientSlot == 7 && R::BakedSpecularSlot == 5, "slot 7 is the lightmap (binding 9), slot 5 the baked specular (binding 7)");
}

void TestGroup() {
    Expect(R::GroupFromAlpha(0.0f) == 0, "alpha 0 is group 0");
    Expect(R::GroupFromAlpha(3.0f / 255.0f) == 3, "an exact byte gives its group");
    Expect(R::GroupFromAlpha(3.9f / 255.0f) == 3, "the group truncates like the game's ConvertFToS");
    Expect(R::GroupFromAlpha(std::numeric_limits<float>::quiet_NaN()) == 0, "a NaN alpha is group 0");
    Expect(R::GroupFromAlpha(-1.0f) == 0, "a negative alpha is group 0");
}

void TestFogGroups() {
    Expect(R::FogGroups(24) == 1 && R::FogGroups(47) == 1 && R::FogGroups(48) == 2, "24 words make one fog group");
    Expect(R::FogGroups(23) == 0, "a short table has no group");
    Expect(R::FogGroups(24 * 500) == R::MaxGroups, "the group count is capped");
}

void TestSky() {
    const auto fog = Fog(4);
    R::Rgb sky;
    Expect(R::SkyFromFog(fog, 2, sky), "a group in the table gives its sky");
    const std::size_t at = (1 + 2 * 6) * 4;
    Expect(Near(sky[0], fog[at]) && Near(sky[1], fog[at + 1]) && Near(sky[2], fog[at + 2]),
           "the sky is fog colour 1 (vec4 1 of 6) of the pixel's group");
    Expect(!R::SkyFromFog(fog, 4, sky) && sky == R::FallbackSky, "a group past the table falls back to the dim sky");
    auto bad = fog;
    bad[at + 1] = std::numeric_limits<float>::infinity();
    Expect(!R::SkyFromFog(bad, 2, sky) && sky == R::FallbackSky, "a non-finite fog colour falls back");
    bad = fog;
    bad[at] = -0.5f;
    Expect(!R::SkyFromFog(bad, 2, sky) && sky == R::FallbackSky, "a negative fog colour falls back");
    bad = fog;
    bad[at + 2] = 500.0f;
    Expect(R::SkyFromFog(bad, 2, sky) && sky[2] == R::SkyMost, "a huge fog colour is capped so exposure stays sane");
}

void TestTable() {
    const auto fog = Fog(3);
    const auto t = R::PackTable(fog, {.sun_base = 5, .sun = true});
    Expect(t.size() == R::TableWords, "the table has its fixed size");
    Expect(t[0] == 3 && (t[1] & R::FlagSky) && (t[1] & R::FlagSun) && t[2] == 5, "the header carries groups, flags and the sun's dword base");
    for (std::uint32_t g = 0; g < 3; ++g) {
        R::Rgb want;
        R::SkyFromFog(fog, g, want);
        const auto got = R::SkyAt(t, g);
        Expect(got == want, "every group's sky is packed, the last one too");
    }
    Expect(R::SkyAt(t, 3) == R::FallbackSky, "a group past the packed ones reads the fallback");
    const auto empty = R::PackTable({}, {});
    Expect(empty[0] == 0 && (empty[1] & R::FlagSky) == 0 && (empty[1] & R::FlagSun) == 0, "no fog read: no sky flag, no sun");
    Expect(R::SkyAt(empty, 0) == R::FallbackSky, "no fog read: every pixel takes the dim fallback sky, never black");
}

void TestShading() {
    const R::Rgb c{2.0f, 1.0f, 0.5f};
    const auto near = R::LampDiffuse(c, 1.0f, 1.0f / 16.0f, 1.0f);
    Expect(Near(near[0], 2.0f * (1.0f - 1.0f / 16.0f)), "a lamp follows the game's 1/d^2 - 1/r^2 falloff");
    const auto far = R::LampDiffuse(c, 4.0f, 1.0f / 16.0f, 1.0f);
    Expect(Near(far[0], 2.0f * (0.25f - 1.0f / 16.0f)), "light falls with distance squared");
    Expect(R::LampDiffuse(c, 20.0f, 1.0f / 16.0f, 1.0f)[0] == 0.0f, "past its radius a lamp adds nothing");
    Expect(R::LampDiffuse(c, 1.0f, 0.0f, -0.5f)[0] == 0.0f, "a face turned away from the lamp gets nothing");
    const auto half = R::LampDiffuse(c, 1.0f, 0.0f, 0.5f);
    Expect(Near(half[1], 0.5f), "lamp light scales with N.L");

    const auto sun = R::SunAtHit({1.0f, 1.0f, 1.0f}, 1.0f, true);
    Expect(Near(sun[0], R::HitAlbedo * R::InvPi), "a lit bounce hit reflects albedo/pi of the sun");
    Expect(R::SunAtHit({1.0f, 1.0f, 1.0f}, 1.0f, false)[0] == 0.0f, "a hit in the sun's shadow bounces no sun");
    Expect(R::SunAtHit({1.0f, 1.0f, 1.0f}, -0.2f, true)[0] == 0.0f, "a hit facing away from the sun bounces none");

    const auto e = R::Irradiance({4.0f, 2.0f, 1.0f}, 4);
    Expect(Near(e[0], 1.0f) && Near(e[1], 0.5f), "irradiance is the mean of the ray samples");
    const auto hot = R::Irradiance({1000.0f, 0.0f, 0.0f}, 4);
    Expect(hot[0] == R::RadianceMost, "a firefly is capped");
    const auto nan = R::Irradiance({std::numeric_limits<float>::quiet_NaN(), -1.0f, 0.0f}, 4);
    Expect(nan[0] == 0.0f && nan[1] == 0.0f, "NaN and negatives never reach the light target (no pink, no black holes)");
    Expect(R::Irradiance({1.0f, 1.0f, 1.0f}, 0)[0] == 0.0f, "no rays, no light");

    const auto seen = R::BounceAlbedo(true, {0.6f, 0.3f, 0.1f});
    Expect(Near(seen[0], 0.6f) && Near(seen[1], 0.3f) && Near(seen[2], 0.1f), "a bounce hit on screen takes the game's albedo there");
    const auto unseen = R::BounceAlbedo(false, {0.6f, 0.3f, 0.1f});
    Expect(unseen[0] == R::HitAlbedo && unseen[2] == R::HitAlbedo, "a hit off screen or behind another surface takes the grey stand-in");
    const auto white = R::BounceAlbedo(true, {1.4f, 1.0f, std::numeric_limits<float>::quiet_NaN()});
    Expect(white[0] == R::AlbedoMost && white[1] == R::AlbedoMost && white[2] == R::HitAlbedo,
           "albedo stays under 1 so the bounce feedback cannot run away, and a NaN takes the stand-in");
}

void TestFogShadow() {
    Expect(R::FogTraced(true, true, true, true), "replace on, a ray scene and the traced pass: lamp fog is shadowed");
    Expect(!R::FogTraced(false, true, true, true), "replace off: lamp fog stays the unshadowed classic");
    Expect(!R::FogTraced(true, false, true, true), "no ray scene this frame: the unshadowed classic");
    Expect(!R::FogTraced(true, true, false, true), "the traced pass could not be made: the unshadowed classic");
    Expect(!R::FogTraced(true, true, true, false), "the inverse-square falloff keeps its own pass, unshadowed");
    Expect(R::FogShadowAt(2.0f, 9.0f, 5.0f) == 5.0f, "the shadow ray leaves from the chord's point nearest the lamp");
    Expect(R::FogShadowAt(2.0f, 9.0f, -1.0f) == 2.0f && R::FogShadowAt(2.0f, 9.0f, 12.0f) == 9.0f,
           "a lamp off the visible chord: the shadow ray leaves from the chord's nearer end");
    Expect(Near(R::FogShadowReach(1.0f), 1.0f - R::LampClearance), "the shadow ray stops at the lamp's clearance, not in its fixture");
    Expect(R::FogShadowReach(0.2f) == 0.0f, "inside the clearance the fog is lit");
}

void TestHistoryAndOff() {
    for (std::uint32_t h : {0u, 1u, 9u, 25u, 57u}) {
        Expect(R::History(h, false, true) == h, "replace off leaves the bounce's history bits byte-identical");
        Expect(R::History(h, true, false) == h, "replace without the path bounce changes nothing");
        Expect(R::History(h, true, true) == (h | R::HistoryReplace), "replace sets its own bit");
        Expect(!R::SkipScreenComposite(h), "without the replace bit the screen composite still runs");
    }
    Expect(R::SkipScreenComposite(R::HistoryReplace | 9u), "replace skips adding the bounce on top of the screen");
    Expect((R::HistoryReplace & (P::HistoryValid | P::HistoryMotion | P::HistoryPath | P::HistoryLights | P::HistoryMoreRays | 2u)) == 0,
           "the replace bit collides with no other bounce bit");
    const auto a = P::Choose(true, true, true, true, 6.0f, true, false);
    Expect(R::History(a.history, false, a.path) == a.history, "PT on, replace off: the bounce the shader gets is unchanged");
}

void TestDenoiseRules() {
    R::Moments m;
    m.Add(1.0f, 1.0f);
    m.Add(1.0f, 3.0f);
    Expect(Near(m.Mean(), 2.0f) && Near(m.Sd(), 1.0f), "neighbourhood moments give the weighted mean and spread");
    Expect(std::isinf(R::FireflyLimit(R::Moments{})), "a pixel with no neighbour on its surface is never clamped");
    Expect(Near(R::FireflyLimit(m), 2.0f * (1.0f + R::FireflyRelative) + R::FireflySigma * 1.0f),
           "the firefly limit is the neighbours' mean plus a margin and 2.5 spreads");
    R::Moments flat;
    for (int i = 0; i < 8; ++i) {
        flat.Add(1.0f, i % 2 ? 0.8f : 1.2f);
    }
    Expect(R::FireflyLimit(flat) > 3.0f, "ordinary noise on a surface is left to the blur, not clipped");
    const auto spike = R::ClampFirefly({10.0f, 5.0f, 2.5f}, 1.0f);
    Expect(Near(R::Luma(spike), 1.0f, 1e-4f), "a firefly is brought down to the limit");
    Expect(Near(spike[0] / spike[1], 2.0f, 1e-4f) && Near(spike[1] / spike[2], 2.0f, 1e-4f),
           "clamping a firefly keeps its colour");
    const auto calm = R::ClampFirefly({0.3f, 0.2f, 0.1f}, 1.0f);
    Expect(calm[0] == 0.3f && calm[1] == 0.2f && calm[2] == 0.1f, "a pixel under the limit is untouched");

    Expect(Near(R::GeometryWeight(0.0f, 10.0f, 1.0f), 1.0f), "the same plane and normal: full weight");
    Expect(R::GeometryWeight(1.0f, 5.0f, 1.0f) < 1e-3f, "a pixel a metre off the plane (another surface) gets no weight");
    Expect(R::GeometryWeight(0.0f, 5.0f, 0.0f) == 0.0f, "a pixel at a right angle (wall against floor) gets no weight");
    Expect(R::GeometryWeight(0.0f, 0.0f, 1.0f) == 0.0f, "sky or no depth gets no weight");
    Expect(Near(R::LumaWeight(0.4f, 0.4f, 0.0f), 1.0f), "equal brightness: full weight");
    Expect(R::LumaWeight(1.0f, 0.01f, 0.0f) < 0.5f, "a light edge far beyond the local spread is blurred across less");
    Expect(R::LumaWeight(0.12f, 0.1f, 0.02f) > 0.8f, "a step inside the local spread is noise and is blurred");
    Expect(Near(R::LumaWeight(0.5f, 0.05f, 0.01f), R::LumaWeight(0.05f, 0.5f, 0.01f)),
           "the brightness weight is symmetric, so a dim pixel does not shut out a bright one (keeps the level)");
    Expect(!R::AtrousLuma(1) && !R::AtrousLuma(2) && R::AtrousLuma(4) && R::AtrousLuma(8),
           "the first two passes blur by geometry only; brightness stops the wide ones");
    Expect(R::AtrousSpacing(0) == 1 && R::AtrousSpacing(1) == 2 && R::AtrousSpacing(2) == 4 && R::AtrousSpacing(3) == 8,
           "the a-trous passes step 1, 2, 4, 8 pixels");
    Expect(R::AtrousPasses == 4, "four a-trous passes");

    const auto clipped = R::ClipToBox({5.0f, -1.0f, 0.5f}, {0.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f});
    Expect(clipped[0] == 1.0f && clipped[1] == 0.0f && clipped[2] == 0.5f,
           "history is clipped into the box of this frame's neighbourhood (a light that went out cannot ghost)");
    const auto kept = R::StableBlend({0.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f}, 1.0f);
    Expect(Near(kept[0], R::StableKeep), "a sure history keeps its share");
    const auto lost = R::StableBlend({0.2f, 0.2f, 0.2f}, {1.0f, 1.0f, 1.0f}, 0.0f);
    Expect(lost[0] == 0.2f, "history that does not reproject is dropped");
    Expect(R::StableHistory(9u, true, true) == (9u | R::HistoryStable), "a valid steady history sets its bit");
    Expect(R::StableHistory(9u, true, false) == 9u, "after a reset, a resize or a cut the steady pass starts fresh");
    Expect(R::StableHistory(9u, false, true) == 9u, "without the denoiser nothing changes");
    Expect((R::HistoryStable & (R::HistoryReplace | P::HistoryValid | P::HistoryMotion | P::HistoryPath | P::HistoryLights |
                                P::HistoryMoreRays | 2u)) == 0,
           "the steady bit collides with no other bounce bit");
}

float ShaderConst(const std::string& text, const char* name) {
    const std::string key = std::string("const float ") + name + " = ";
    const auto at = text.find(key);
    if (at == std::string::npos) {
        return std::numeric_limits<float>::quiet_NaN();
    }
    return std::strtof(text.c_str() + at + key.size(), nullptr);
}

void TestShaderMirror() {
    std::string text;
    if (FILE* f = std::fopen("gpu/shadps4/video_core/host_shaders/pt_replace_denoise.comp", "rb")) {
        char buf[4096];
        std::size_t n;
        while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
            text.append(buf, n);
        }
        std::fclose(f);
    }
    Expect(!text.empty(), "the denoise shader source is readable from engine/");
    const std::pair<const char*, float> pairs[] = {
        {"FIREFLY_SIGMA", R::FireflySigma}, {"FIREFLY_RELATIVE", R::FireflyRelative}, {"LUMA_SIGMA", R::LumaSigma},
        {"LUMA_RELATIVE", R::LumaRelative}, {"LUMA_EPSILON", R::LumaEpsilon},     {"PLANE_SCALE", R::PlaneScale},
        {"PLANE_FLOOR", R::PlaneFloor},     {"NORMAL_POWER", R::NormalPower},     {"STABLE_KEEP", R::StableKeep},
        {"LUMA_FROM_SPACING", float(R::AtrousLumaSpacing)},
    };
    for (const auto& [name, value] : pairs) {
        Expect(Near(ShaderConst(text, name), value, 1e-7f), "the denoise shader uses the rules' constants");
    }
    Expect(text.find("float[3](0.375, 0.25, 0.0625)") != std::string::npos && Near(R::AtrousKernel[0], 0.375f) &&
               Near(R::AtrousKernel[1], 0.25f) && Near(R::AtrousKernel[2], 0.0625f),
           "the shader's a-trous kernel is the rules' kernel");
    Expect(text.find("const uint STABLE_HISTORY = 128u;") != std::string::npos && R::HistoryStable == 128u,
           "the shader's steady bit is the rules' bit");
}

int RunSuite() {
    g_failed = 0;
    TestOn();
    TestSwap();
    TestGroup();
    TestFogGroups();
    TestSky();
    TestTable();
    TestShading();
    TestFogShadow();
    TestHistoryAndOff();
    TestDenoiseRules();
    TestShaderMirror();
    return g_failed;
}

struct V {
    float x, y, z;
};
V operator+(V a, V b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V operator-(V a, V b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V operator*(V a, float k) { return {a.x * k, a.y * k, a.z * k}; }
float Dot(V a, V b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V Norm(V a) { return a * (1.0f / std::sqrt(Dot(a, a))); }
V Cross(V a, V b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }

struct Box {
    V lo, hi;
    float albedo;
};

const Box kScene[] = {
    {{-20.0f, -1.0f, -2.0f}, {20.0f, 0.0f, 40.0f}, 0.45f},
    {{-3.0f, 0.0f, -2.0f}, {-2.0f, 8.0f, 40.0f}, 0.4f},
    {{2.0f, 0.0f, -2.0f}, {3.0f, 8.0f, 40.0f}, 0.4f},
    {{-2.0f, 7.0f, 14.0f}, {2.0f, 8.0f, 40.0f}, 0.4f},
    {{-0.4f, 0.0f, 9.0f}, {0.4f, 3.0f, 9.8f}, 0.5f},
};
const V kLamp{-1.7f, 2.6f, 10.5f};
const R::Rgb kLampColour{6.0f, 3.6f, 1.6f};
const float kLampInvR2 = 1.0f / (8.0f * 8.0f);
const V kSun = Norm({0.5f, 0.6f, 0.62f});
bool g_pillar = true;

bool HitBox(const Box& b, V o, V d, float tmax, float& t, V& n) {
    float t0 = 1e-4f, t1 = tmax;
    V nn{0, 0, 0};
    const float os[3] = {o.x, o.y, o.z}, ds[3] = {d.x, d.y, d.z};
    const float lo[3] = {b.lo.x, b.lo.y, b.lo.z}, hi[3] = {b.hi.x, b.hi.y, b.hi.z};
    for (int a = 0; a < 3; ++a) {
        if (std::fabs(ds[a]) < 1e-8f) {
            if (os[a] < lo[a] || os[a] > hi[a]) {
                return false;
            }
            continue;
        }
        float ta = (lo[a] - os[a]) / ds[a], tb = (hi[a] - os[a]) / ds[a];
        float sign = -1.0f;
        if (ta > tb) {
            std::swap(ta, tb);
            sign = 1.0f;
        }
        if (ta > t0) {
            t0 = ta;
            nn = {a == 0 ? sign : 0.0f, a == 1 ? sign : 0.0f, a == 2 ? sign : 0.0f};
        }
        t1 = std::min(t1, tb);
        if (t0 > t1) {
            return false;
        }
    }
    if (nn.x == 0 && nn.y == 0 && nn.z == 0) {
        return false;
    }
    t = t0;
    n = nn;
    return true;
}

bool Trace(V o, V d, float tmax, float& t, V& n, float& albedo) {
    bool any = false;
    t = tmax;
    for (const Box& b : kScene) {
        if (!g_pillar && &b == &kScene[4]) {
            continue;
        }
        float bt;
        V bn;
        if (HitBox(b, o, d, t, bt, bn)) {
            any = true;
            t = bt;
            n = bn;
            albedo = b.albedo;
        }
    }
    return any;
}

bool Visible(V p, V to, float dist) {
    float t, a;
    V n;
    return !Trace(p, to, dist, t, n, a);
}

float Rand(std::uint32_t& s) {
    s = s * 747796405u + 2891336453u;
    const std::uint32_t m = ((s >> ((s >> 28u) + 4u)) ^ s) * 277803737u;
    return float((m >> 22u) ^ m) * (1.0f / 4294967296.0f);
}

R::Rgb Lamp(V p, V n) {
    const V to = kLamp - p;
    const float d2 = std::max(Dot(to, to), 0.35f * 0.35f);
    const float d = std::sqrt(d2);
    const V l = to * (1.0f / d);
    if (!Visible(p + n * 0.01f, l, d - 0.05f)) {
        return {0, 0, 0};
    }
    return R::LampDiffuse(kLampColour, d2, kLampInvR2, Dot(n, l));
}

R::Rgb ReplaceAmbient(V p, V n, std::uint32_t& seed, const R::Rgb& sky, int rays = 48) {
    const V tng = Norm(std::fabs(n.y) < 0.9f ? Cross(n, {0, 1, 0}) : Cross(n, {1, 0, 0}));
    const V btg = Cross(n, tng);
    R::Rgb sum{0, 0, 0};
    for (int i = 0; i < rays; ++i) {
        const float u = Rand(seed), a = 6.2831853f * Rand(seed);
        const float s = std::sqrt(u);
        const V d = Norm(tng * (s * std::cos(a)) + btg * (s * std::sin(a)) + n * std::sqrt(std::max(1.0f - u, 0.0f)));
        float t, alb;
        V hn;
        R::Rgb add;
        if (!Trace(p + n * 0.01f, d, 60.0f, t, hn, alb)) {
            add = R::MissRadiance(sky);
        } else {
            const V h = p + n * 0.01f + d * t;
            const auto sun = R::SunAtHit({1.0f, 0.95f, 0.85f}, Dot(hn, kSun), Visible(h + hn * 0.01f, kSun, 200.0f));
            const auto lamp = Lamp(h, hn);
            const auto a = R::BounceAlbedo(true, {alb, alb, alb});
            add = {(sun[0] / R::HitAlbedo + lamp[0]) * a[0], (sun[1] / R::HitAlbedo + lamp[1]) * a[1],
                   (sun[2] / R::HitAlbedo + lamp[2]) * a[2]};
        }
        for (int c = 0; c < 3; ++c) {
            sum[c] += add[c];
        }
    }
    return R::Irradiance(sum, rays);
}

enum class Mode { Game, CurrentPt, Replace };

struct Look {
    float mean = 0, covered = 0, fill_blue_red = 0, patch = 0, contact = 0, lamp_wall = 0, far_wall = 0, flat = 0;
};

struct Lab {
    Look look[3];
    float under_pillar = 0, no_pillar = 0;
    float fog_open = 0, fog_open_traced = 0, fog_hidden = 0, fog_hidden_traced = 0;
    bool finite = true;
};

float Luma(const R::Rgb& c) {
    return 0.299f * c[0] + 0.587f * c[1] + 0.114f * c[2];
}

std::uint8_t Tone(float c) {
    const float v = c / (1.0f + c);
    return std::uint8_t(std::pow(std::clamp(v, 0.0f, 1.0f), 1.0f / 2.2f) * 255.0f + 0.5f);
}

void WritePpm(const std::filesystem::path& path, int w, int h, const std::vector<R::Rgb>& px) {
    FILE* f = std::fopen(path.string().c_str(), "wb");
    if (!f) {
        return;
    }
    std::fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (const auto& c : px) {
        for (int i = 0; i < 3; ++i) {
            std::fputc(Tone(c[i]), f);
        }
    }
    std::fclose(f);
}

constexpr float kFlat = 0.35f;
constexpr R::Rgb kFlatTint{1.0f, 0.85f, 0.6f};
constexpr float kPatch = 0.9f;
constexpr float kScreenReach = 6.0f;
constexpr float kScreenClamp = 1.5f;
constexpr float kScreenSky = 0.6f;

R::Rgb GameAmbient(V p) {
    const bool baked_patch = p.y < 0.01f && p.z > 16.0f && p.z < 24.0f && std::fabs(p.x) < 1.6f;
    const float flat = kFlat + (baked_patch ? kPatch : 0.0f);
    return {flat * kFlatTint[0], flat * kFlatTint[1], flat * kFlatTint[2]};
}

R::Rgb GameLamp(V p, V n) {
    const V to = kLamp - p;
    const float d2 = std::max(Dot(to, to), 0.35f * 0.35f);
    return R::LampDiffuse(kLampColour, d2, kLampInvR2, Dot(n, to * (1.0f / std::sqrt(d2))));
}

R::Rgb ScreenBounce(V p, V n, std::uint32_t& seed, const R::Rgb& sky) {
    const V tng = Norm(std::fabs(n.y) < 0.9f ? Cross(n, {0, 1, 0}) : Cross(n, {1, 0, 0}));
    const V btg = Cross(n, tng);
    R::Rgb sum{0, 0, 0};
    const int rays = 32;
    for (int i = 0; i < rays; ++i) {
        const float u = Rand(seed), a = 6.2831853f * Rand(seed);
        const float s = std::sqrt(u);
        const V d = Norm(tng * (s * std::cos(a)) + btg * (s * std::sin(a)) + n * std::sqrt(std::max(1.0f - u, 0.0f)));
        float t, alb;
        V hn;
        R::Rgb add{0, 0, 0};
        if (!Trace(p + n * 0.01f, d, kScreenReach, t, hn, alb)) {
            if (!Trace(p + n * 0.01f, d, 200.0f, t, hn, alb)) {
                add = {sky[0] * kScreenSky, sky[1] * kScreenSky, sky[2] * kScreenSky};
            }
        } else {
            const V h = p + n * 0.01f + d * t;
            const auto amb = GameAmbient(h);
            const auto lamp = Lamp(h, hn);
            const float r = t / kScreenReach;
            for (int c = 0; c < 3; ++c) {
                add[c] = std::min((amb[c] + lamp[c]) * alb, kScreenClamp) * (1.0f - r * r);
            }
        }
        for (int c = 0; c < 3; ++c) {
            sum[c] += add[c];
        }
    }
    return R::Irradiance(sum, rays);
}

R::Rgb Fill(Mode mode, V p, V n, std::uint32_t& seed, const R::Rgb& sky) {
    if (mode == Mode::Replace) {
        return ReplaceAmbient(p, n, seed, sky);
    }
    auto a = GameAmbient(p);
    if (mode == Mode::CurrentPt) {
        const auto b = ScreenBounce(p, n, seed, sky);
        for (int c = 0; c < 3; ++c) {
            a[c] += b[c];
        }
    }
    return a;
}

R::Rgb ShadeAt(Mode mode, V p, V n, float albedo, std::uint32_t& seed, const R::Rgb& sky) {
    const auto lamp = mode == Mode::Game ? GameLamp(p, n) : Lamp(p, n);
    const auto fill = Fill(mode, p, n, seed, sky);
    return {(lamp[0] + fill[0]) * albedo, (lamp[1] + fill[1]) * albedo, (lamp[2] + fill[2]) * albedo};
}

R::Rgb LabSky() {
    std::vector<float> fog = Fog(1);
    fog[4] = 0.06f;
    fog[5] = 0.075f;
    fog[6] = 0.11f;
    R::Rgb sky;
    R::SkyFromFog(fog, 0, sky);
    return sky;
}

Look Measure(Mode mode, const R::Rgb& sky, float mean) {
    Look k;
    k.mean = mean;
    std::uint32_t seed = 77u;
    const auto probe = [&](V p, V n) { return Luma(ShadeAt(mode, p, n, 0.45f, seed, sky)); };
    k.covered = probe({0.0f, 0.0f, 30.0f}, {0, 1, 0});
    k.lamp_wall = probe({-2.0f, 2.0f, 10.5f}, {1, 0, 0});
    k.far_wall = probe({-2.0f, 2.0f, 30.0f}, {1, 0, 0});
    seed = 13u;
    const auto open = Fill(mode, {8.0f, 0.0f, 2.0f}, {0, 1, 0}, seed, sky);
    k.fill_blue_red = open[2] / std::max(open[0], 1e-6f);
    seed = 17u;
    const float in_patch = probe({0.0f, 0.0f, 20.0f}, {0, 1, 0});
    seed = 17u;
    const float beside = probe({0.0f, 0.0f, 25.0f}, {0, 1, 0});
    k.patch = in_patch / std::max(beside, 1e-6f);
    seed = 91u;
    const float at = Luma(Fill(mode, {0.0f, 0.0f, 8.95f}, {0, 1, 0}, seed, sky));
    g_pillar = false;
    seed = 91u;
    const float without = Luma(Fill(mode, {0.0f, 0.0f, 8.95f}, {0, 1, 0}, seed, sky));
    g_pillar = true;
    k.contact = at / std::max(without, 1e-6f);
    const auto flat = mode == Mode::Replace ? R::Rgb{0, 0, 0} : GameAmbient({0.0f, 1.0f, 30.0f});
    seed = 5u;
    const float all = Luma(Fill(mode, {0.0f, 0.0f, 30.0f}, {0, 1, 0}, seed, sky));
    k.flat = all > 0.0f ? Luma(flat) / all : 0.0f;
    return k;
}

float FogHalf(V eye, V ray, float radius, float begin, float end) {
    static const float x[3] = {0.1127016654f, 0.5f, 0.8872983346f};
    static const float wt[3] = {0.2777777778f, 0.4444444444f, 0.2777777778f};
    float energy = 0.0f;
    for (int i = 0; i < 3; ++i) {
        const float t = begin + (end - begin) * x[i];
        const V p = eye + ray * t - kLamp;
        const float falloff = std::max(0.0f, 1.0f - std::sqrt(Dot(p, p)) / radius);
        energy += wt[i] * falloff * falloff * std::exp(-0.025f * t);
    }
    return energy * 0.025f * (end - begin);
}

float LampFog(V eye, V target, bool traced) {
    const V ray = Norm(target - eye);
    float limit, alb;
    V hn;
    if (!Trace(eye, ray, 100.0f, limit, hn, alb)) {
        limit = 100.0f;
    }
    const float radius = 1.0f / std::sqrt(kLampInvR2);
    const V centre = kLamp - eye;
    const float along = Dot(centre, ray);
    const V perpendicular = centre - ray * along;
    const float discriminant = radius * radius - Dot(perpendicular, perpendicular);
    if (!(discriminant > 0.0f)) {
        return 0.0f;
    }
    const float half = std::sqrt(discriminant);
    const float begin = std::max(0.0f, along - half), end = std::min(limit, along + half);
    if (!(end > begin)) {
        return 0.0f;
    }
    const float nearest = std::clamp(along, begin, end);
    const float energy = FogHalf(eye, ray, radius, begin, nearest) + FogHalf(eye, ray, radius, nearest, end);
    if (!R::FogTraced(traced, true, true, true)) {
        return energy;
    }
    const V from = eye + ray * R::FogShadowAt(begin, end, along);
    const V to = kLamp - from;
    const float dist = std::sqrt(Dot(to, to));
    const float reach = R::FogShadowReach(dist);
    return reach <= 0.0f || Visible(from, to * (1.0f / dist), reach) ? energy : 0.0f;
}

constexpr int kLabW = 160, kLabH = 90;
constexpr int kDenoiseFrames = 8;
constexpr int kRaysPerFrame = 4;
constexpr float kBounceTemporal = 1.0f / 16.0f;

struct Camera {
    V eye{0.0f, 1.7f, 0.0f};
    V fwd = Norm({0.0f, -0.05f, 1.0f});
    V right = Norm(Cross({0, 1, 0}, Norm({0.0f, -0.05f, 1.0f})));
    V up = Cross(Norm({0.0f, -0.05f, 1.0f}), Norm(Cross({0, 1, 0}, Norm({0.0f, -0.05f, 1.0f}))));
    [[nodiscard]] V Ray(int x, int y) const {
        const float u = (float(x) + 0.5f) / float(kLabW) * 2.0f - 1.0f;
        const float v = 1.0f - (float(y) + 0.5f) / float(kLabH) * 2.0f;
        return Norm(fwd + right * (u * 0.9f) + up * (v * 0.5f));
    }
    [[nodiscard]] std::array<float, 3> View(V p) const { return {Dot(p, right), Dot(p, up), Dot(p, fwd)}; }
};

struct DenoiseLab {
    R::Plane plane;
    std::vector<V> world;
    std::vector<float> albedo;
    std::vector<R::Rgb> lamp;
    std::vector<R::Rgb> acc[3];
};

const DenoiseLab& RawDenoiseLab(const R::Rgb& sky) {
    static DenoiseLab lab;
    static bool made = false;
    if (made) {
        return lab;
    }
    made = true;
    const Camera cam;
    const std::size_t n = std::size_t(kLabW) * kLabH;
    lab.plane.w = kLabW;
    lab.plane.h = kLabH;
    lab.plane.s.assign(n, R::Surface{});
    lab.world.assign(n, V{0, 0, 0});
    lab.albedo.assign(n, 0.0f);
    lab.lamp.assign(n, R::Rgb{0, 0, 0});
    std::vector<V> normal(n, V{0, 0, 0});
    for (int y = 0; y < kLabH; ++y) {
        for (int x = 0; x < kLabW; ++x) {
            const std::size_t i = std::size_t(y) * kLabW + std::size_t(x);
            const V d = cam.Ray(x, y);
            float t, alb;
            V nn;
            if (!Trace(cam.eye, d, 200.0f, t, nn, alb)) {
                continue;
            }
            const V p = cam.eye + d * t;
            lab.world[i] = p;
            normal[i] = nn;
            lab.albedo[i] = alb;
            lab.lamp[i] = Lamp(p, nn);
            lab.plane.s[i] = {cam.View(nn), cam.View(p - cam.eye), true};
        }
    }
    std::vector<R::Rgb> acc(n, R::Rgb{0, 0, 0});
    for (int f = 0; f < kDenoiseFrames; ++f) {
        for (std::size_t i = 0; i < n; ++i) {
            if (!lab.plane.s[i].valid) {
                continue;
            }
            const int x = int(i % kLabW), y = int(i / kLabW);
            std::uint32_t seed = (std::uint32_t(x) * 1973u + std::uint32_t(y) * 9277u + std::uint32_t(f) * 26699u) | 1u;
            const R::Rgb s = ReplaceAmbient(lab.world[i], normal[i], seed, sky, kRaysPerFrame);
            for (int c = 0; c < 3; ++c) {
                acc[i][c] = f == 0 ? s[c] : acc[i][c] + (s[c] - acc[i][c]) * kBounceTemporal;
            }
        }
        if (f >= kDenoiseFrames - 3) {
            lab.acc[f - (kDenoiseFrames - 3)] = acc;
        }
    }
    return lab;
}

struct DenoiseLook {
    float grain_raw = 0, grain_dn = 0, energy = 0, contact_raw = 0, contact_dn = 0, flicker_raw = 0, flicker_dn = 0,
          lamp_off = 0;
    int fireflies_raw = 0, fireflies_dn = 0;
    std::vector<R::Rgb> raw_shaded, dn_shaded;
};

float Grain(const R::Plane& g, const std::vector<R::Rgb>& img) {
    double diff = 0, sum = 0;
    for (int y = 0; y < g.h; ++y) {
        for (int x = 0; x + 1 < g.w; ++x) {
            if (R::PairWeight(g.At(x, y), g.At(x + 1, y)) < 0.9f) {
                continue;
            }
            const float a = Luma(img[std::size_t(y) * g.w + x]), b = Luma(img[std::size_t(y) * g.w + x + 1]);
            diff += std::fabs(a - b);
            sum += 0.5 * (a + b);
        }
    }
    return sum > 0 ? float(diff / sum) : 0.0f;
}

int Fireflies(const R::Plane& g, const std::vector<R::Rgb>& img) {
    int count = 0;
    for (int y = 1; y + 1 < g.h; ++y) {
        for (int x = 1; x + 1 < g.w; ++x) {
            std::vector<float> around;
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    if ((dx || dy) && R::PairWeight(g.At(x, y), g.At(x + dx, y + dy)) > 0.5f) {
                        around.push_back(Luma(img[std::size_t(y + dy) * g.w + x + dx]));
                    }
                }
            }
            if (around.size() < 4) {
                continue;
            }
            std::nth_element(around.begin(), around.begin() + around.size() / 2, around.end());
            const float l = Luma(img[std::size_t(y) * g.w + x]);
            count += l > 0.01f && l > 3.0f * around[around.size() / 2];
        }
    }
    return count;
}

float MeanLuma(const R::Plane& g, const std::vector<R::Rgb>& img) {
    double sum = 0;
    int n = 0;
    for (std::size_t i = 0; i < img.size(); ++i) {
        if (g.s[i].valid) {
            sum += Luma(img[i]);
            ++n;
        }
    }
    return n ? float(sum / n) : 0.0f;
}

float MeanChange(const R::Plane& g, const std::vector<R::Rgb>& a, const std::vector<R::Rgb>& b) {
    double sum = 0;
    int n = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (g.s[i].valid) {
            sum += std::fabs(Luma(a[i]) - Luma(b[i]));
            ++n;
        }
    }
    return n ? float(sum / n) : 0.0f;
}

std::size_t NearestPixel(const DenoiseLab& lab, V at) {
    std::size_t best = 0;
    float best_d = 1e30f;
    for (std::size_t i = 0; i < lab.world.size(); ++i) {
        if (!lab.plane.s[i].valid || lab.world[i].z > at.z || lab.world[i].y > 0.01f) {
            continue;
        }
        const V d = lab.world[i] - at;
        if (Dot(d, d) < best_d) {
            best_d = Dot(d, d);
            best = i;
        }
    }
    return best;
}

std::vector<R::Rgb> Shade(const DenoiseLab& lab, const std::vector<R::Rgb>& fill, const R::Rgb& sky) {
    std::vector<R::Rgb> out(fill.size(), sky);
    for (std::size_t i = 0; i < fill.size(); ++i) {
        if (lab.plane.s[i].valid) {
            for (int c = 0; c < 3; ++c) {
                out[i][c] = (lab.lamp[i][c] + fill[i][c]) * lab.albedo[i];
            }
        }
    }
    return out;
}

DenoiseLook RunDenoiseLab(const R::Rgb& sky, float no_pillar) {
    const DenoiseLab& lab = RawDenoiseLab(sky);
    const R::Plane& g = lab.plane;
    DenoiseLook k;
    const auto d5 = R::Denoise(g, lab.acc[0]);
    const auto d6 = R::Denoise(g, lab.acc[1]);
    const auto d7 = R::Denoise(g, lab.acc[2]);
    const auto s5 = R::Stable(g, d5, d5, false);
    const auto s6 = R::Stable(g, d6, s5, true);
    const auto s7 = R::Stable(g, d7, s6, true);
    k.grain_raw = Grain(g, lab.acc[2]);
    k.grain_dn = Grain(g, s7);
    k.fireflies_raw = Fireflies(g, lab.acc[2]);
    k.fireflies_dn = Fireflies(g, s7);
    k.energy = MeanLuma(g, s7) / std::max(MeanLuma(g, lab.acc[2]), 1e-6f);
    const std::size_t base = NearestPixel(lab, {0.0f, 0.0f, 8.95f});
    k.contact_raw = Luma(lab.acc[2][base]) / std::max(no_pillar, 1e-6f);
    k.contact_dn = Luma(s7[base]) / std::max(no_pillar, 1e-6f);
    k.flicker_raw = MeanChange(g, d7, d6);
    k.flicker_dn = MeanChange(g, s7, s6);
    std::vector<R::Rgb> dark(d7);
    for (auto& c : dark) {
        for (float& v : c) {
            v *= 0.25f;
        }
    }
    k.lamp_off = MeanLuma(g, R::Stable(g, dark, s7, true)) / std::max(MeanLuma(g, dark), 1e-6f);
    k.raw_shaded = Shade(lab, lab.acc[2], sky);
    k.dn_shaded = Shade(lab, s7, sky);
    return k;
}

Lab RunLab(const std::filesystem::path* dir, DenoiseLook& dn) {
    const int w = 160, h = 90;
    const R::Rgb sky = LabSky();
    const V eye{0.0f, 1.7f, 0.0f};
    const V fwd = Norm({0.0f, -0.05f, 1.0f});
    const V right = Norm(Cross({0, 1, 0}, fwd));
    const V up = Cross(fwd, right);
    Lab lab;
    std::vector<R::Rgb> img[3], strip(std::size_t(w) * 3 * h);
    for (int m = 0; m < 3; ++m) {
        const Mode mode = Mode(m);
        img[m].assign(std::size_t(w) * h, sky);
        double sum = 0;
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const float u = (float(x) + 0.5f) / float(w) * 2.0f - 1.0f;
                const float v = 1.0f - (float(y) + 0.5f) / float(h) * 2.0f;
                const V d = Norm(fwd + right * (u * 0.9f) + up * (v * 0.5f));
                float t, alb;
                V n;
                std::uint32_t seed = std::uint32_t(x * 1973 + y * 9277) | 1u;
                R::Rgb c = sky;
                if (Trace(eye, d, 200.0f, t, n, alb)) {
                    c = ShadeAt(mode, eye + d * t, n, alb, seed, sky);
                }
                for (int i = 0; i < 3; ++i) {
                    lab.finite &= std::isfinite(c[i]) && c[i] >= 0.0f;
                }
                img[m][std::size_t(y) * w + x] = c;
                strip[std::size_t(y) * w * 3 + std::size_t(m) * w + x] = c;
                sum += Luma(c);
            }
        }
        lab.look[m] = Measure(mode, sky, float(sum / (w * h)));
    }
    std::uint32_t seed = 91u;
    lab.under_pillar = Luma(ReplaceAmbient({0.0f, 0.0f, 8.95f}, {0, 1, 0}, seed, sky));
    g_pillar = false;
    seed = 91u;
    lab.no_pillar = Luma(ReplaceAmbient({0.0f, 0.0f, 8.95f}, {0, 1, 0}, seed, sky));
    g_pillar = true;
    const V open_eye{0.0f, 1.7f, 0.0f}, open_at{-1.0f, 2.6f, 10.5f};
    const V hidden_eye{-0.56f, 2.0f, 5.97f}, hidden_at{1.2f, 2.0f, 8.4f};
    lab.fog_open = LampFog(open_eye, open_at, false);
    lab.fog_open_traced = LampFog(open_eye, open_at, true);
    lab.fog_hidden = LampFog(hidden_eye, hidden_at, false);
    lab.fog_hidden_traced = LampFog(hidden_eye, hidden_at, true);
    dn = RunDenoiseLab(sky, lab.no_pillar);
    if (dir) {
        WritePpm(*dir / "lab-game.ppm", w, h, img[0]);
        WritePpm(*dir / "lab-current-pt.ppm", w, h, img[1]);
        WritePpm(*dir / "lab-replace.ppm", w, h, img[2]);
        WritePpm(*dir / "lab-game-current-replace.ppm", w * 3, h, strip);
        std::vector<R::Rgb> four(std::size_t(w) * 4 * h);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const std::size_t i = std::size_t(y) * w + x;
                const std::size_t row = std::size_t(y) * w * 4 + x;
                four[row] = img[0][i];
                four[row + w] = img[1][i];
                four[row + 2 * std::size_t(w)] = dn.raw_shaded[i];
                four[row + 3 * std::size_t(w)] = dn.dn_shaded[i];
            }
        }
        WritePpm(*dir / "lab-replace-raw.ppm", w, h, dn.raw_shaded);
        WritePpm(*dir / "lab-replace-denoised.ppm", w, h, dn.dn_shaded);
        WritePpm(*dir / "lab-step5.ppm", w * 4, h, four);
    }
    return lab;
}

void TestLab(const std::filesystem::path* dir) {
    DenoiseLook dn;
    const Lab lab = RunLab(dir, dn);
    const Look& game = lab.look[0];
    const Look& now = lab.look[1];
    const Look& repl = lab.look[2];
    Expect(lab.finite, "the lab render has no NaN, infinity or negative light");
    Expect(repl.mean < game.mean && repl.mean < now.mean, "replace is darker than the game and than the added PT of today (target shots 1-3)");
    Expect(repl.mean > 0.002f, "replace is not a black screen");
    Expect(repl.flat == 0.0f && now.flat > 0.5f, "replace has no flat ambient; the PT of today keeps the game's");
    Expect(repl.covered < 0.25f * now.covered, "a covered alley falls near black under replace, not under the PT of today");
    Expect(repl.fill_blue_red > 1.2f && now.fill_blue_red < 1.0f, "the fill under the open sky is cool under replace, warm under the PT of today");
    Expect(repl.patch < 1.1f && now.patch > 1.5f, "the baked warm sun patch is gone under replace, kept under the PT of today");
    Expect(lab.under_pillar < 0.85f * lab.no_pillar && repl.contact < 0.85f,
           "the floor at the pillar's base is darker than the same floor without the pillar (ambient contact shadow, not only the lamp's)");
    Expect(repl.contact < now.contact, "the contact shadow of replace is deeper than the PT of today");
    Expect(repl.lamp_wall > 4.0f * repl.far_wall, "the wall at the lamp is far brighter than the far wall (falloff)");
    Expect(lab.fog_open > 0.0f && lab.fog_open_traced == lab.fog_open, "lamp fog the lamp can see stays whole when traced");
    Expect(lab.fog_hidden > 0.0f && lab.fog_hidden_traced < 0.1f * lab.fog_hidden,
           "lamp fog behind the pillar from the lamp goes dark when traced; the classic glows through the pillar");
    Expect(dn.grain_dn < 0.35f * dn.grain_raw, "the denoiser takes most of the grain off a surface");
    Expect(dn.fireflies_raw >= 3 && dn.fireflies_dn * 10 <= dn.fireflies_raw, "the denoiser removes the fireflies");
    Expect(dn.energy > 0.9f && dn.energy < 1.05f, "the denoiser keeps the light's level (firefly clamp costs little)");
    Expect(dn.contact_dn < 0.85f, "the pillar's contact shadow survives the denoiser");
    Expect(dn.flicker_dn < 0.7f * dn.flicker_raw, "the steady pass calms frame-to-frame flicker");
    Expect(dn.lamp_off < 1.3f, "when a light goes out the steady history follows within a frame (no ghost)");
#ifndef LANTERN_PT_REPLACE_MUTANTS
    if (dir) {
        static const char* names[3] = {"game PT off", "PT today", "PT replace"};
        std::printf("pt replace lab (target: dark, light only from real sources, cool sky fill, deep soft shadows):\n");
        std::printf("  %-12s %8s %8s %8s %8s %8s %8s %8s %8s\n", "", "mean", "flat", "covered", "fill B/R", "patch", "contact",
                    "lampwall", "farwall");
        for (int m = 0; m < 3; ++m) {
            const Look& k = lab.look[m];
            std::printf("  %-12s %8.4f %8.3f %8.4f %8.2f %8.2f %8.2f %8.4f %8.4f\n", names[m], k.mean, k.flat, k.covered,
                        k.fill_blue_red, k.patch, k.contact, k.lamp_wall, k.far_wall);
        }
        std::printf("  lamp fog: in clear air %.5f, traced %.5f; behind the pillar %.5f, traced %.5f\n", lab.fog_open,
                    lab.fog_open_traced, lab.fog_hidden, lab.fog_hidden_traced);
        std::printf("  denoiser: grain %.4f -> %.4f, fireflies %d -> %d, level %.3f, contact %.2f -> %.2f, "
                    "flicker %.5f -> %.5f, a light going out keeps %.2f of the new level\n",
                    dn.grain_raw, dn.grain_dn, dn.fireflies_raw, dn.fireflies_dn, dn.energy, dn.contact_raw,
                    dn.contact_dn, dn.flicker_raw, dn.flicker_dn, dn.lamp_off);
        std::printf("  images in %s\n", dir->string().c_str());
    }
#endif
}
}

int main() {
#ifdef LANTERN_PT_REPLACE_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= R::kMutants; ++m) {
        R::g_mutant = m;
        RunSuite();
        TestLab(nullptr);
        const int found = g_failed;
        if (m == 0 && found) {
            std::printf("pt replace rules mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m && !found) {
            std::printf("pt replace rules mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) {
        return 1;
    }
    std::printf("pt replace rules mutants: every mutant caught\n");
    return 0;
#else
    const std::filesystem::path dir =
        std::filesystem::path("out") / "test-tmp" / ("pt-replace-lab-" + std::to_string(LANTERN_PID));
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec || !std::filesystem::is_directory(dir)) {
        std::printf("FAIL: pt replace lab: could not make %s\n", dir.string().c_str());
        return 1;
    }
    RunSuite();
    TestLab(&dir);
    if (g_failed) {
        std::printf("pt replace rules: %d checks failed\n", g_failed);
        return 1;
    }
    std::printf("pt replace rules: all checks passed\n");
    return 0;
#endif
}
