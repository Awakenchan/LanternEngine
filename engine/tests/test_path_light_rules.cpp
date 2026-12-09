// SPDX-License-Identifier: GPL-3.0-or-later
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <random>
#include <string>
#include <vector>

#include "gpu/shadps4/video_core/renderer_vulkan/path_light_rules.h"
#include "gpu/shadps4/video_core/renderer_vulkan/rt_lamp_rules.h"

namespace {
namespace P = Vulkan::PathLight;
namespace L = Vulkan::RtLamps;
int g_failed = 0;

void Expect(bool ok, [[maybe_unused]] const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_PATH_LIGHT_RULES_MUTANTS
        std::printf("FAILED: %s\n", what);
#endif
    }
}

bool Near(float a, float b, float tolerance = 1e-5f) {
    return std::abs(a - b) <= tolerance * std::max(1.0f, std::abs(b));
}

void TestAttenuation() {
    const float inv_r2 = 1.0f / 16.0f;
    Expect(Near(P::Attenuation(4.0f, inv_r2), 0.25f - inv_r2), "inside the radius it is 1/d2 - 1/r2");
    Expect(P::Attenuation(16.0f, inv_r2) == 0.0f && P::Attenuation(25.0f, inv_r2) == 0.0f, "at and past the radius it is 0");
    Expect(P::Attenuation(0.0f, inv_r2) == 0.0f && P::Attenuation(1.0f, 0.0f) == 0.0f, "no distance or no radius gives 0");
    float last = 1e9f;
    bool falling = true;
    for (float d2 = 0.5f; d2 < 20.0f; d2 += 0.5f) {
        const float a = P::Attenuation(d2, inv_r2);
        falling = falling && a <= last;
        last = a;
    }
    Expect(falling, "it never rises with distance");
    Expect(Near(P::Window(4.0f, inv_r2), 0.75f) && P::Window(32.0f, inv_r2) == 0.0f && P::Window(0.0f, inv_r2) == 1.0f,
           "the window is 1 - d2/r2 clamped");
}

void TestSpecPower() {
    Expect(Near(P::SpecPower(1.0f, 0.0f), 8192.0f), "without narrowing the power is 2^(13 gloss)");
    Expect(Near(P::SpecPower(0.5f, 1e9f), std::exp2(6.5f), 1e-3f), "a huge narrowing leaves the power alone");
    Expect(P::SpecPower(0.0f, 1e-3f) >= 1.0f, "the power is at least 1");
    Expect(Near(P::SpecPower(1.0f, 20.0f), 20.0f * 8192.0f / (P::SpecDamping * 8192.0f + 20.0f), 1e-4f),
           "word 7 narrows the power as the game does");
    Expect(P::DiffuseTerm(-0.2f, 0.0f) == 0.0f && Near(P::DiffuseTerm(0.5f, 0.0f), 0.5f), "no wrap is a clamped N.L");
    Expect(Near(P::DiffuseTerm(-0.2f, 0.5f), 0.3f / 2.0f), "wrap lights past the terminator");
}

P::Surface Floor() {
    P::Surface s;
    s.position = {0.0f, -1.0f, 4.0f};
    s.normal = {0.0f, 1.0f, 0.0f};
    s.gloss = 0.4f;
    s.f0 = {0.04f, 0.04f, 0.04f};
    return s;
}

void TestShade() {
    P::Light l;
    l.position = {0.0f, 1.0f, 4.0f};
    l.inv_r2 = 1.0f / 36.0f;
    l.diffuse = {2.0f, 1.0f, 0.5f};
    l.specular = {1.0f, 1.0f, 1.0f};
    const auto lit = P::GameShade(Floor(), l, true);
    const float atten = 0.25f - 1.0f / 36.0f;
    Expect(Near(lit.diffuse[0], 2.0f * atten * (1.0f - 0.02f), 1e-4f), "diffuse is colour x falloff x N.L x (1 - F0/2)");
    Expect(lit.specular[0] > 0.0f, "a light above a glossy floor gives specular");
    P::Surface masked = Floor();
    masked.mask = 0.0f;
    Expect(P::GameShade(masked, l, true).Luminance() == 0.0f, "the occlusion mask scales everything");
    l.position = {0.0f, -3.0f, 4.0f};
    Expect(P::GameShade(Floor(), l, true).diffuse[0] == 0.0f, "a light under the floor gives no diffuse");
    l.position = {3.0f, -0.9f, 4.0f};
    const auto with_nl = P::GameShade(Floor(), l, true);
    const auto without_nl = P::GameShade(Floor(), l, false);
    Expect(with_nl.specular[0] < without_nl.specular[0], "the one-light family weights specular by N.L^0.1");
}

void TestSuppress() {
    std::array<std::uint32_t, 16> record{};
    for (std::uint32_t i = 0; i < record.size(); ++i) {
        record[i] = i + 100;
    }
    P::Suppress(record);
    bool ok = true;
    for (std::uint32_t i = 0; i < record.size(); ++i) {
        const bool colour = i == 4 || i == 5 || i == 6 || i == 8 || i == 9 || i == 10 || i == 12;
        ok = ok && (colour ? record[i] == 0 : record[i] == i + 100);
    }
    Expect(ok, "only the diffuse, specular and translucency colours are zeroed");
}

void TestReservoir() {
    P::Reservoir one;
    Expect(one.Update(7, 2.0f, 0.5f, 0.99f), "the first candidate is always kept");
    Expect(one.light == 7 && Near(one.Weight(), 2.0f), "one candidate: weight 1/pdf");
    const std::vector<float> targets{1.0f, 3.0f, 0.0f, 6.0f};
    std::mt19937 rng(5);
    std::uniform_real_distribution<float> uni(0.0f, 1.0f);
    std::array<int, 4> picked{};
    double estimate = 0.0;
    constexpr int Trials = 40000;
    for (int t = 0; t < Trials; ++t) {
        P::Reservoir r;
        for (std::uint32_t i = 0; i < targets.size(); ++i) {
            r.Update(i, targets[i], 1.0f / 4.0f, uni(rng));
        }
        ++picked[r.light];
        estimate += r.target * r.Weight();
    }
    Expect(picked[2] == 0, "a candidate with no light is never kept");
    Expect(std::abs(double(picked[3]) / Trials - 0.6) < 0.02, "candidates are kept in proportion to their light");
    Expect(std::abs(estimate / Trials - 10.0) < 0.2, "the estimate is the sum of the light on average");
    P::Reservoir capped;
    capped.Update(1, 1.0f, 1.0f, 0.0f);
    capped.m = 400.0f;
    capped.weight_sum = 400.0f;
    capped.CapHistory(20.0f);
    Expect(capped.m == 20.0f && Near(capped.weight_sum, 20.0f), "the history is capped keeping its mean");
    P::Reservoir bad;
    Expect(!bad.Update(1, std::nanf(""), 1.0f, 0.0f) && bad.Weight() == 0.0f, "a NaN target is refused");
    P::Reservoir a, b;
    a.Update(1, 1.0f, 1.0f, 0.0f);
    b.Update(2, 4.0f, 1.0f, 0.0f);
    a.Merge(b, 4.0f, 0.5f);
    Expect(a.m == 2.0f && a.light == 2, "merging adds the counts and can take the neighbour's light");
}

void TestTemporal() {
    const P::Vec3 up{0, 1, 0}, tilted{0, 0.8f, 0.6f};
    Expect(P::TemporalValid(10.0f, 10.2f, up, up, true), "a small depth change keeps history");
    Expect(!P::TemporalValid(10.0f, 10.5f, up, up, true), "a depth jump over 3% drops it");
    Expect(!P::TemporalValid(10.0f, 10.0f, up, tilted, true), "a normal turned past 0.9 drops it");
    Expect(!P::TemporalValid(10.0f, 10.0f, up, up, false), "off screen drops it");
}

void TestSubstitute() {
    P::Inputs all{true, true, true, true, true, true};
    Expect(P::Substitute(all), "every precondition met substitutes");
    for (int i = 0; i < 6; ++i) {
        P::Inputs in = all;
        bool* flags[] = {&in.option, &in.scene, &in.pipelines, &in.images, &in.targets, &in.records};
        *flags[i] = false;
        Expect(!P::Substitute(in), "any missing precondition keeps the game's light");
    }
}

bool Same(const P::Vec3& a, const P::Vec3& b, float tolerance = 1e-5f) {
    return Near(a[0], b[0], tolerance) && Near(a[1], b[1], tolerance) && Near(a[2], b[2], tolerance);
}

void TestListedDiffuse() {
    P::Light l;
    l.position = {0.0f, 1.0f, 4.0f};
    l.inv_r2 = 1.0f / 36.0f;
    l.diffuse = {2.0f, 1.0f, 0.5f};
    P::Surface s = Floor();
    s.f0 = {P::ListedF0, P::ListedF0, P::ListedF0};
    const auto game = P::GameShade(s, l, true);
    const P::Vec3 to{l.position[0] - s.position[0], l.position[1] - s.position[1], l.position[2] - s.position[2]};
    const float d2 = P::Dot(to, to);
    const auto listed = P::ListedDiffuse(l.diffuse, d2, l.inv_r2, P::Dot(s.normal, P::Normalized(to)));
    Expect(Same(listed, game.diffuse), "a listed light lights a surface as the game's tile shader would");
    Expect(P::ListedDiffuse(l.diffuse, 40.0f, l.inv_r2, 1.0f)[0] == 0.0f, "past its radius a listed light adds nothing");
    Expect(P::ListedDiffuse(l.diffuse, d2, l.inv_r2, -0.5f)[0] == 0.0f, "a listed light behind the surface adds nothing");
}

L::Record ViewLight(float x, float y, float z, float radius) {
    L::Record out{};
    const std::array<float, 7> v{x, y, z, 1.0f / (radius * radius), 1.0f, 1.0f, 1.0f};
    for (std::size_t i = 0; i < v.size(); ++i) {
        out[i] = std::bit_cast<std::uint32_t>(v[i]);
    }
    return out;
}

std::size_t ListedLights(bool drawn_by_the_game) {
    const float f = 1.0f / std::tan(0.5f), aspect = 1920.0f / 1080.0f, n = 0.1f, far = 500.0f;
    const std::array<float, 16> proj{f / aspect, 0, 0, 0, 0, f, 0, 0, 0, 0, far / (far - n), -far * n / (far - n), 0, 0, 1, 0};
    const std::array<float, 12> identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    const std::vector<L::WorldLight> world{{{0, 0, 10}, 4, {1, 1, 1}, 1}};
    const auto frame = L::FrameLights(world, identity, proj, 1920, 1080);
    std::vector<L::Drawn> tiles;
    if (drawn_by_the_game) {
        tiles.push_back({ViewLight(0.05f, 0.02f, 10.05f, 4), {0, 0, 1920, 1080}});
    }
    const std::vector<L::Rect> whole{{0, 0, 1920, 1080}};
    L::BatchCount count;
    const L::DrawnLights none;
    return L::ForBatch(frame, tiles, none, identity, whole, 16, count).size();
}

P::DirectPixel GameLit() {
    P::DirectPixel p;
    p.snap0 = {0.1f, 0.1f, 0.1f};
    p.cur0 = {1.1f, 0.6f, 0.3f};
    p.snap1 = {0.0f, 0.0f, 0.0f};
    p.cur1 = {0.2f, 0.2f, 0.2f};
    p.tile_weight = 1.0f;
    p.tile_visible = 1.0f;
    return p;
}

void TestDirect() {
    Expect(ListedLights(true) == 0, "a light the game's tile draws is not listed again");
    Expect(ListedLights(false) == 1, "a light no tile draws is listed");
    const auto once = P::Direct(GameLit());
    Expect(Same(once.light0, GameLit().cur0) && Same(once.light1, GameLit().cur1),
           "a lit light drawn by the game counts once: the game's colour, nothing added");
    auto hidden = GameLit();
    hidden.tile_visible = 0.0f;
    const auto zeroed = P::Direct(hidden);
    Expect(Same(zeroed.light0, hidden.snap0) && Same(zeroed.light1, hidden.snap1),
           "a hidden traced light leaves none of the game's tile colour");
    auto added = GameLit();
    added.listed = {0.5f, 0.4f, 0.3f};
    added.listed_weight = 3.0f;
    added.listed_visible = 3.0f;
    const auto with_list = P::Direct(added);
    Expect(Same(with_list.light0, {1.6f, 1.0f, 0.6f}) && Same(with_list.light1, added.cur1),
           "a visible listed light adds its diffuse once and no specular");
    added.listed_visible = 0.0f;
    const auto shadowed = P::Direct(added);
    Expect(Same(shadowed.light0, added.cur0), "a listed light in shadow adds nothing and takes nothing from the tile");
    Expect(P::ShadowOnly(added).light0[0] < added.cur0[0], "the shadow-only pass let listed weight dim the game's light");
    added.listed_visible = 1.5f;
    Expect(Same(P::Direct(added).light0, {1.35f, 0.8f, 0.45f}), "half the listed weight visible adds half its light");
    added.listed_visible = 0.0f;
    added.fade = 0.0f;
    hidden.fade = 0.0f;
    Expect(Same(P::Direct(added).light0, {1.6f, 1.0f, 0.6f}) && Same(P::Direct(hidden).light0, hidden.cur0),
           "past the fade nothing is shadowed and listed light is still added");
    auto free = GameLit();
    free.tile_weight = 2.0f;
    free.tile_free = 1.0f;
    free.tile_visible = 0.0f;
    Expect(Same(P::Direct(free).light0, {0.6f, 0.35f, 0.2f}), "a light the game leaves unshadowed keeps its share");
    for (const auto& p : {GameLit(), hidden, free}) {
        const auto a = P::Direct(p), b = P::ShadowOnly(p);
        Expect(Same(a.light0, b.light0) && Same(a.light1, b.light1), "with nothing listed the pass matches the shadow-only pass");
    }
    Expect(P::DirectWanted(true, true, true, true), "path tracing with rays and the list runs the direct pass");
    Expect(!P::DirectWanted(true, false, true, true) && !P::DirectWanted(false, true, true, true) &&
               !P::DirectWanted(true, true, false, true) && !P::DirectWanted(true, true, true, false),
           "without path tracing, the switch, rays or the list the frame stays as it was");
}

void TestSunTrace() {
    const auto off = P::Sun(false, 1, true);
    Expect(off.rays == 1 && !off.animate, "without path tracing the sun keeps its rays and still noise");
    const auto on = P::Sun(true, 1, true);
    Expect(on.rays == P::PathSunRays && on.animate, "path tracing traces the sun cone with more rays that move each frame");
    Expect(P::Sun(true, 4, true).rays == 4, "a higher ray setting is kept");
    Expect(P::Sun(true, 1, true, true).rays == P::PathSunRaysMore && P::Sun(false, 1, true, true).rays == 1,
           "LANTERN_RT_PATH_SAMPLES gives the path traced sun more rays and leaves ray tracing alone");
    Expect(!P::Sun(true, 1, false).animate, "without an upscaler's jitter the cone's noise stays still");
    Expect(!P::MoreSamples(true, P::QualityFast) && P::MoreSamples(true, P::QualityHigh) &&
               P::MoreSamples(true, P::QualityEveryLamp) && !P::MoreSamples(false, P::QualityHigh),
           "Fast keeps 2 sun rays and 4 bounce rays; High and above take the LANTERN_RT_PATH_SAMPLES counts");
    Expect(P::Sun(true, 1, true, P::MoreSamples(true, P::QualityFast)).rays == P::PathSunRays,
           "Fast traces the path traced sun with 2 rays a pixel");
}

P::Vec3 Cross(const P::Vec3& a, const P::Vec3& b) {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}

float WordAt(const std::vector<std::uint32_t>& words, std::size_t i) {
    return std::bit_cast<float>(words[i]);
}

void TestPackBounceLights() {
    std::vector<L::Placed> lights(3);
    lights[0].record = ViewLight(1.0f, 2.0f, 3.0f, 4.0f);
    lights[1].record = ViewLight(-1.0f, 0.5f, 9.0f, 2.0f);
    lights[1].record[L::NoShadowAt] = L::NoShadowMark;
    lights[2].record = ViewLight(0.0f, 0.0f, 1.0f, 3.0f);
    lights[2].flags = L::LightMoving;
    const auto words = P::PackBounceLights(lights);
    Expect(words.size() == P::BounceHeadWords + 2 * P::BounceLightWords && words[0] == 2,
           "the bounce buffer holds a count and one block a light, without the light that moves with the hunter");
    const std::size_t second = P::BounceHeadWords + P::BounceLightWords;
    Expect(WordAt(words, P::BounceHeadWords + 2) == 3.0f && WordAt(words, second + 3) == 0.25f &&
               WordAt(words, second + 4) == 1.0f,
           "each light keeps its view position, inverse radius squared and colour");
    Expect(words[P::BounceHeadWords + P::BounceShadowAt] == 1u && words[second + P::BounceShadowAt] == 0u,
           "a light the game does not shadow is lit at the hit without a ray");
    std::vector<L::Placed> many(P::BounceMaxLights + 76);
    Expect(P::PackBounceLights(many)[0] == P::BounceMaxLights, "the buffer holds at most its limit");
}

void TestNearLight() {
    const P::Vec3 c{1.0f, 1.0f, 1.0f};
    const float at_floor = P::ListedDiffuse(c, P::ListedNearMetres * P::ListedNearMetres, 0.01f, 1.0f)[0];
    Expect(P::ListedDiffuse(c, 0.0001f, 0.01f, 1.0f)[0] == at_floor,
           "a light a centimetre away lights no more than one at 35 cm");
    Expect(P::ListedDiffuse(c, 1.0f, 0.01f, 1.0f)[0] < at_floor, "farther than 35 cm the falloff is the game's");
}

std::array<float, 16> StreetProjection();

void TestListedSkipsMoving() {
    const auto proj = StreetProjection();
    const std::array<float, 12> identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    const std::vector<L::WorldLight> world{{{0, 0, 3}, 2, {1, 1, 1}, 1, L::LightMoving}, {{2, 0, 12}, 3, {1, 1, 1}, 1}};
    const auto frame = L::FrameLights(world, identity, proj, 1920, 1080);
    const L::DrawnLights none;
    P::ListedCount count;
    const auto lamps = P::ListedOnce(frame, {}, none, {}, identity, 64, count);
    Expect(lamps.size() == 1 && count.moving == 1, "a light that moves with the hunter is never added as a lamp");
}

void TestBounceSampling() {
    const std::vector<float> targets{0.5f, 0.0f, 2.0f, 1.0f, 0.0f, 4.5f};
    const float source = 1.0f / float(targets.size());
    std::mt19937 rng(11);
    std::uniform_real_distribution<float> uni(0.0f, 1.0f);
    std::uniform_int_distribution<std::size_t> pick(0, targets.size() - 1);
    double estimate = 0.0;
    bool dark_never = true;
    constexpr int Trials = 60000;
    for (int t = 0; t < Trials; ++t) {
        P::Reservoir r;
        for (std::uint32_t k = 0; k < P::BounceCandidates; ++k) {
            const std::size_t i = pick(rng);
            r.Update(std::uint32_t(i), targets[i], source, uni(rng));
        }
        if (r.target > 0.0f) {
            dark_never = dark_never && targets[r.light] > 0.0f;
            estimate += r.target * r.Weight();
        }
    }
    Expect(dark_never, "the bounce never samples a light that gives nothing");
    Expect(std::abs(estimate / Trials - 8.0) < 0.15, "eight candidates out of more lights still give the whole light on average");
}

std::array<float, 12> LookAt(const P::Vec3& eye, const P::Vec3& target) {
    const P::Vec3 f = P::Normalized({target[0] - eye[0], target[1] - eye[1], target[2] - eye[2]});
    const P::Vec3 r = P::Normalized(Cross({0.0f, 1.0f, 0.0f}, f));
    const P::Vec3 u = Cross(f, r);
    return {r[0], r[1], r[2], -P::Dot(r, eye), u[0], u[1], u[2], -P::Dot(u, eye),
            f[0], f[1], f[2], -P::Dot(f, eye)};
}

P::Vec3 Apply(const std::array<float, 12>& m, const P::Vec3& p, float w) {
    return {m[0] * p[0] + m[1] * p[1] + m[2] * p[2] + m[3] * w, m[4] * p[0] + m[5] * p[1] + m[6] * p[2] + m[7] * w,
            m[8] * p[0] + m[9] * p[1] + m[10] * p[2] + m[11] * w};
}

std::array<float, 16> StreetProjection() {
    const float f = 1.0f / std::tan(0.5f), aspect = 1920.0f / 1080.0f, n = 0.1f, far = 500.0f;
    return {f / aspect, 0, 0, 0, 0, f, 0, 0, 0, 0, far / (far - n), -far * n / (far - n), 0, 0, 1, 0};
}

void TestListedSameFromEveryView() {
    const P::Vec3 spot{0.0f, 0.0f, 0.0f}, up{0.0f, 1.0f, 0.0f};
    const std::vector<L::WorldLight> world{{{0.5f, 1.5f, 0.2f}, 4.0f, {1.0f, 0.8f, 0.6f}, 2.0f}};
    const std::array<float, 12> identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    const auto proj = StreetProjection();
    float first = -1.0f;
    bool same = true, once = true, covered = true;
    for (int k = 0; k < 8; ++k) {
        const float a = 6.2831853f * float(k) / 8.0f;
        const auto view = LookAt({3.0f * std::cos(a), 1.5f, 3.0f * std::sin(a)}, spot);
        const auto frame = L::FrameLights(world, view, proj, 1920, 1080);
        P::ListedCount count;
        const L::DrawnLights none;
        const auto lamps = P::ListedOnce(frame, {}, none, {}, identity, 64, count);
        once = once && lamps.size() == 1 && lamps[0].cells.size() == 1;
        if (lamps.size() != 1) {
            continue;
        }
        const P::Vec3 at = Apply(view, spot, 1.0f), n = Apply(view, up, 0.0f);
        L::Record spot_record{};
        for (int i = 0; i < 3; ++i) {
            spot_record[i] = std::bit_cast<std::uint32_t>(at[i]);
        }
        std::array<float, 2> pixel{};
        covered = covered && L::ScreenPoint(proj, spot_record, 1920, 1080, pixel) &&
                  pixel[0] >= float(lamps[0].cells[0].x0) && pixel[0] < float(lamps[0].cells[0].x1) &&
                  pixel[1] >= float(lamps[0].cells[0].y0) && pixel[1] < float(lamps[0].cells[0].y1);
        const auto& r = lamps[0].record;
        const P::Vec3 to{L::Word(r, 0) - at[0], L::Word(r, 1) - at[1], L::Word(r, 2) - at[2]};
        const float d2 = P::Dot(to, to);
        const auto lit = P::ListedDiffuse({L::Word(r, 4), L::Word(r, 5), L::Word(r, 6)}, d2, L::Word(r, 3),
                                          P::Dot(n, P::Normalized(to)));
        if (first < 0.0f) {
            first = lit[0];
        }
        same = same && Near(lit[0], first, 1e-4f) && lit[0] > 0.0f;
    }
    Expect(once, "from every one of 8 views the light is listed once, in one cell");
    Expect(covered, "from every view the listed light's cell covers the lit spot");
    Expect(same && first > 0.0f, "the listed light on a fixed spot is the same from 8 view directions");
}

bool Covers(const L::Rect& r, const std::array<float, 2>& pixel) {
    const int x = int(std::floor(pixel[0])), y = int(std::floor(pixel[1]));
    return r.x0 <= x && x < r.x1 && r.y0 <= y && y < r.y1;
}

struct SpotLight {
    int rows = 0;
    float diffuse = 0.0f;
};

SpotLight LitSpot(bool direct, bool use_rule, int view_index, bool drawn_by_tile) {
    const P::Vec3 spot{0.0f, 0.0f, 0.0f}, up{0.0f, 1.0f, 0.0f};
    const L::WorldLight listed{{0.5f, 1.5f, 0.2f}, 4.0f, {1.0f, 0.8f, 0.6f}, 2.0f};
    const std::vector<L::WorldLight> game{{{1.6f, 0.5f, 0.0f}, 1.2f, {1.0f, 1.0f, 1.0f}, 1.0f},
                                          {{-0.4f, 0.3f, 0.9f}, 1.5f, {1.0f, 1.0f, 1.0f}, 1.0f}};
    const std::array<float, 12> identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    const auto proj = StreetProjection();
    const float a = 6.2831853f * float(view_index) / 8.0f;
    const auto view = LookAt({3.0f * std::cos(a), 1.5f, 3.0f * std::sin(a)}, spot);
    const auto frame = L::FrameLights(std::vector<L::WorldLight>{listed}, view, proj, 1920, 1080);
    const auto drawn_lamps = L::FrameLights(game, view, proj, 1920, 1080);
    std::vector<L::Drawn> tiles;
    std::vector<L::Rect> unknown;
    for (const auto& lamp : drawn_lamps) {
        tiles.push_back({lamp.record, lamp.rect});
        unknown.push_back(lamp.rect);
    }
    if (drawn_by_tile && !frame.empty()) {
        tiles.push_back({frame[0].record, frame[0].rect});
        unknown.push_back(frame[0].rect);
    }
    const L::DrawnLights none;
    std::vector<L::Lamp> lamps;
    if (use_rule && P::ListedWholeReach(direct, true)) {
        P::ListedCount count;
        lamps = P::ListedOnce(frame, tiles, none, {}, identity, 64, count);
    } else {
        L::BatchCount count;
        lamps = L::ForBatch(frame, tiles, none, identity, unknown, 64, count);
    }
    const P::Vec3 at = Apply(view, spot, 1.0f), n = Apply(view, up, 0.0f);
    L::Record spot_record{};
    for (int i = 0; i < 3; ++i) {
        spot_record[i] = std::bit_cast<std::uint32_t>(at[i]);
    }
    std::array<float, 2> pixel{};
    SpotLight out;
    if (frame.empty() || !L::ScreenPoint(proj, spot_record, 1920, 1080, pixel)) {
        return out;
    }
    const auto& r = frame[0].record;
    P::Light light;
    light.position = {L::Word(r, 0), L::Word(r, 1), L::Word(r, 2)};
    light.inv_r2 = L::Word(r, 3);
    light.diffuse = {L::Word(r, 4), L::Word(r, 5), L::Word(r, 6)};
    P::Surface surface;
    surface.position = at;
    surface.normal = n;
    surface.f0 = {P::ListedF0, P::ListedF0, P::ListedF0};
    const P::Vec3 to{light.position[0] - at[0], light.position[1] - at[1], light.position[2] - at[2]};
    const float game_lit = P::GameShade(surface, light, true).diffuse[0];
    const float list_lit =
        P::ListedDiffuse(light.diffuse, P::Dot(to, to), light.inv_r2, P::Dot(n, P::Normalized(to)))[0];
    if (drawn_by_tile && Covers(frame[0].rect, pixel)) {
        ++out.rows;
        out.diffuse += game_lit;
    }
    for (const auto& lamp : lamps) {
        for (const auto& cell : lamp.cells) {
            if (Covers(cell, pixel)) {
                ++out.rows;
                out.diffuse += list_lit;
            }
        }
    }
    return out;
}

void TestListedHandoff() {
    for (const bool direct : {false, true}) {
        bool once = true, same = true, old_differs = false;
        float first = -1.0f;
        for (int k = 0; k < 8; ++k) {
            const bool drawn = k % 2 == 0;
            const auto lit = LitSpot(direct, true, k, drawn);
            once = once && lit.rows == 1;
            if (first < 0.0f) {
                first = lit.diffuse;
            }
            same = same && Near(lit.diffuse, first, 1e-4f) && lit.diffuse > 0.0f;
            old_differs = old_differs || LitSpot(direct, false, k, drawn).rows != 1;
        }
        Expect(once, direct ? "path traced: the light counts exactly once at the spot, drawn by a tile or listed"
                            : "ray traced: the light weighs exactly once at the spot, drawn by a tile or listed");
        Expect(same, direct ? "path traced: the spot gets the same light from 8 views while tile and list hand off"
                            : "ray traced: the spot gets the same light from 8 views while tile and list hand off");
        Expect(old_differs, "per-tile cells count the light more or less than once from some view");
    }
    Expect(!P::ListedWholeReach(false, false), "with the list only in unrecognised tiles the per-tile cells stay");
}

float LampShadowBehindHunter(bool use_rule) {
    const auto proj = StreetProjection();
    const std::array<float, 12> identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    const L::WorldLight lamp{{0.0f, 1.5f, 7.0f}, 6.0f, {1.0f, 0.8f, 0.5f}, 1.0f};
    const L::WorldLight lantern{{0.15f, -0.1f, 3.7f}, 3.0f, {0.6f, 0.5f, 0.4f}, 1.0f, L::LightMoving};
    const auto drawn = L::FrameLights(std::vector<L::WorldLight>{lamp}, identity, proj, 1920, 1080);
    const auto frame = L::FrameLights(std::vector<L::WorldLight>{lantern}, identity, proj, 1920, 1080);
    if (drawn.empty() || frame.empty()) {
        return -1.0f;
    }
    const std::vector<L::Drawn> tiles{{drawn[0].record, drawn[0].rect}};
    const std::vector<L::Rect> every_tile{drawn[0].rect};
    const L::DrawnLights none;
    std::vector<L::Lamp> listed;
    if (use_rule && P::ListedWholeReach(false, true)) {
        P::ListedCount count;
        listed = P::ListedOnce(frame, tiles, none, {}, identity, 64, count);
    } else {
        L::BatchCount count;
        listed = L::ForBatch(frame, tiles, none, identity, every_tile, 64, count);
    }
    const P::Vec3 ground{0.0f, -1.0f, 4.0f};
    const auto weight = [&](const L::Record& r) {
        const P::Vec3 to{L::Word(r, 0) - ground[0], L::Word(r, 1) - ground[1], L::Word(r, 2) - ground[2]};
        const float luma = 0.299f * L::Word(r, 4) + 0.587f * L::Word(r, 5) + 0.114f * L::Word(r, 6);
        return P::Attenuation(P::Dot(to, to), L::Word(r, 3)) * luma;
    };
    const float lamp_w = weight(drawn[0].record);
    float listed_w = 0.0f;
    for (const auto& light : listed) {
        listed_w += weight(light.record) * float(light.cells.size());
    }
    const float lamp_seen = 0.0f, lantern_seen = 1.0f;
    return (lamp_w * lamp_seen + listed_w * lantern_seen) / (lamp_w + listed_w);
}

void TestHunterLanternKeepsLampShadow() {
    Expect(LampShadowBehindHunter(true) == 0.0f,
           "ray traced: the hunter's own lantern from the list does not fill in his shadow from a lamp");
    Expect(LampShadowBehindHunter(false) > 0.5f, "the per-tile list let the hunter's lantern wash his lamp shadow out");
}

void TestLampTrace() {
    const auto rt = P::LampTraceFor(false, 1);
    const auto pt = P::LampTraceFor(true, 1);
    Expect(rt.pick == 1 && !rt.every_frame, "ray tracing keeps the game's lamp pick and its 1-in-4 refresh of still blocks");
    Expect(pt.pick == P::PathLampKeep && pt.pick > rt.pick && pt.every_frame,
           "path tracing traces a pixel's strongest 3 lamps and one picked from the rest, every frame");
    Expect(P::LampTraceFor(true, 0).pick == 0, "LANTERN_RT_LAMPS_EXACT=1 keeps every lamp traced under path tracing");
    Expect(pt.soft && (P::LampSteps(pt) & L::SoftBit) != 0, "path tracing samples each lamp as a small sphere");
    const auto hard = P::LampTraceFor(true, 1, false);
    Expect(!hard.soft && P::LampSteps(hard) == P::PathLampKeep, "LANTERN_RT_PATH_SOFT_LAMPS=0 keeps path traced lamp shadows hard");
    Expect(!rt.soft && P::LampSteps(rt) == 1, "ray tracing keeps hard lamp shadows");
    Expect(P::SoftLampsOff(true, true) == nullptr && P::SoftLampsOff(false, true) != nullptr &&
               P::SoftLampsOff(true, false) != nullptr,
           "soft lamp shadows name a reason exactly when they are off");
    const auto fast = P::LampTraceFor(true, 2, true, P::QualityFast);
    const auto rt_two = P::LampTraceFor(false, 2);
    Expect(fast.pick == rt_two.pick && !fast.every_frame && !fast.soft && P::LampSteps(fast) == P::LampSteps(rt_two),
           "Fast path tracing traces lamp shadows as ray tracing does: the game's pick, still blocks one frame in four, hard");
    const auto high = P::LampTraceFor(true, 2, true, P::QualityHigh);
    Expect(high.pick == P::PathLampKeep && high.every_frame && high.soft, "High path tracing keeps the strongest 3 and one picked, soft, every frame");
    const auto every = P::LampTraceFor(true, 2, true, P::QualityEveryLamp);
    Expect(every.pick == 0 && every.every_frame && every.soft, "quality 2 traces every lamp every frame");
    Expect(!P::LampTraceFor(false, 2, true, P::QualityEveryLamp).every_frame && P::LampTraceFor(false, 2, true, P::QualityEveryLamp).pick == 2,
           "ray tracing ignores the path tracing quality");
    Expect(P::SoftLampsOff(true, true, P::QualityFast) != nullptr && P::SoftLampsOff(true, true, P::QualityHigh) == nullptr,
           "Fast names itself as the reason the lamp shadows are hard");
    Expect(std::string(P::QualityName(P::QualityFast)) == "fast" && std::string(P::QualityName(P::QualityHigh)) == "high" &&
               std::string(P::QualityName(P::QualityEveryLamp)) == "every lamp",
           "each quality level has its name");
}

void TestListedOnce() {
    const auto proj = StreetProjection();
    const std::array<float, 12> identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    const std::vector<L::WorldLight> world{{{0, 0, 10}, 4, {1, 1, 1}, 1}, {{2, 0, 12}, 3, {1, 1, 1}, 1}};
    const auto frame = L::FrameLights(world, identity, proj, 1920, 1080);
    const L::DrawnLights none;
    P::ListedCount count;
    const std::vector<L::Drawn> tiles{{ViewLight(0.05f, 0.02f, 10.05f, 4), {0, 0, 64, 64}}};
    const auto here = P::ListedOnce(frame, tiles, none, {}, identity, 64, count);
    Expect(here.size() == 1 && count.drawn_here == 1, "a light a tile of this batch draws anywhere on screen is not listed");
    L::DrawnLights before;
    before.Add({{0, 0, 10}, 4, {1, 1, 1}, 1}, {0, 0, 8, 8});
    before.Roll();
    P::ListedCount count2;
    Expect(P::ListedOnce(frame, {}, before, {}, identity, 64, count2).size() == 1 && count2.drawn_before == 1,
           "a light a tile drew last frame is not listed");
    const std::vector<std::array<float, 3>> added{{2.0f, 0.0f, 12.0f}};
    P::ListedCount count3;
    const auto again = P::ListedOnce(frame, {}, none, added, identity, 64, count3);
    Expect(again.size() == 1 && count3.already == 1, "a light an earlier batch added this frame is not added again");
    P::ListedCount count4;
    const auto all = P::ListedOnce(frame, {}, none, {}, identity, 64, count4);
    Expect(all.size() == 2 && all[0].cells.size() == 1 && all[0].cells[0] == frame[0].rect,
           "a listed light's one cell is its whole reach on screen");
}

bool ColourInRange(const L::Record& r, float most) {
    for (std::size_t i = 0; i < 3; ++i) {
        const float v = L::Word(r, P::ColourAt + i);
        if (!std::isfinite(v) || v < 0.0f || v > most * (1.0f + 1e-6f)) {
            return false;
        }
    }
    return true;
}

void TestRedMoonLight() {
    const auto proj = StreetProjection();
    const std::array<float, 12> identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    const L::WorldLight moon{{0, 40, 300}, 900, {3.0f, 0.2f, 2.5f}, 40};
    const auto frame = L::FrameLights(std::vector<L::WorldLight>{moon}, identity, proj, 1920, 1080);
    Expect(frame.size() == 1 && L::Word(frame[0].record, 4) > 100.0f,
           "a red moon light from the list reaches the whole view at hundreds of times a lamp's colour");
    const L::DrawnLights none;
    const L::Record lamp = ViewLight(0.5f, 0.0f, 6.0f, 4.0f);
    const std::vector<L::Drawn> tiles{{lamp, {0, 0, 64, 64}}};
    P::ListedCount count;
    const auto lamps = P::ListedOnce(frame, tiles, none, {}, identity, 64, count);
    Expect(lamps.size() == 1 && count.bounded == 1, "the red moon light is added once and counted as bounded");
    if (lamps.size() != 1) {
        return;
    }
    const L::Record& r = lamps[0].record;
    Expect(ColourInRange(r, P::BrightestChannel(lamp)),
           "an added light is no brighter than the game's brightest lamp in the batch");
    const float red = L::Word(r, 4), green = L::Word(r, 5), blue = L::Word(r, 6);
    Expect(Near(red / blue, 9.0f / 6.25f, 1e-4f) && Near(green / red, 0.04f / 9.0f, 1e-3f),
           "the bound keeps the light's hue instead of clipping its strong channels to the same value");
    float most_lit = 0.0f;
    bool finite = true;
    for (float d = 0.01f; d < 900.0f; d *= 1.5f) {
        const P::Vec3 lit = P::ListedDiffuse({red, green, blue}, d * d, L::Word(r, 3), 1.0f);
        for (const float v : lit) {
            finite = finite && std::isfinite(v) && v >= 0.0f;
            most_lit = std::max(most_lit, v);
        }
    }
    Expect(finite && most_lit <= P::BrightestChannel(lamp) / (P::ListedNearMetres * P::ListedNearMetres),
           "at any distance the bounded light stays finite and within a lamp's light at 35 cm");

    P::ListedCount alone;
    const auto unmatched = P::ListedOnce(frame, {}, none, {}, identity, 64, alone);
    Expect(unmatched.size() == 1 && ColourInRange(unmatched[0].record, P::GameLightColourMost),
           "with no lamp in the batch an added light is held under the fixed bound");
    L::Record strong = lamp;
    for (std::size_t i = 0; i < 3; ++i) {
        strong[P::ColourAt + i] = std::bit_cast<std::uint32_t>(1000.0f);
    }
    const std::vector<L::Drawn> strong_tiles{{strong, {0, 0, 64, 64}}};
    P::ListedCount bright;
    const auto capped = P::ListedOnce(frame, strong_tiles, none, {}, identity, 64, bright);
    Expect(capped.size() == 1 && ColourInRange(capped[0].record, P::GameLightColourMost),
           "an absurd tile colour does not lift the bound past the fixed one");
}

void TestBounceLightRange() {
    std::vector<L::Placed> lights(3);
    lights[0].record = ViewLight(0.0f, 0.0f, 5.0f, 400.0f);
    lights[0].record[4] = std::bit_cast<std::uint32_t>(360.0f);
    lights[0].record[5] = std::bit_cast<std::uint32_t>(1.6f);
    lights[0].record[6] = std::bit_cast<std::uint32_t>(250.0f);
    lights[1].record = ViewLight(1.0f, 0.0f, 5.0f, 2.0f);
    lights[1].record[4] = std::bit_cast<std::uint32_t>(std::numeric_limits<float>::quiet_NaN());
    lights[1].record[5] = std::bit_cast<std::uint32_t>(std::numeric_limits<float>::infinity());
    lights[1].record[6] = std::bit_cast<std::uint32_t>(-3.0f);
    lights[2].record = ViewLight(2.0f, 0.0f, 5.0f, 2.0f);
    const auto words = P::PackBounceLights(lights);
    bool in_range = words.size() == P::BounceHeadWords + 3 * P::BounceLightWords;
    for (std::size_t k = 0; in_range && k < 3; ++k) {
        for (std::size_t i = 0; i < 3; ++i) {
            const float v = WordAt(words, P::BounceHeadWords + k * P::BounceLightWords + P::ColourAt + i);
            in_range = in_range && std::isfinite(v) && v >= 0.0f && v <= P::GameLightColourMost;
        }
    }
    Expect(in_range, "every bounce light colour is finite, not negative and within the fixed bound");
    if (!in_range) {
        return;
    }
    const std::size_t first = P::BounceHeadWords + P::ColourAt;
    Expect(Near(WordAt(words, first) / WordAt(words, first + 2), 360.0f / 250.0f, 1e-4f),
           "a bright bounce light keeps its hue");
    const std::size_t torn = P::BounceHeadWords + P::BounceLightWords + P::ColourAt;
    Expect(WordAt(words, torn) == 0.0f && WordAt(words, torn + 1) == 0.0f && WordAt(words, torn + 2) == 0.0f,
           "a torn colour lights nothing");
    const std::size_t plain = P::BounceHeadWords + 2 * P::BounceLightWords + P::ColourAt;
    Expect(WordAt(words, plain) == 1.0f && WordAt(words, plain + 2) == 1.0f, "a lamp inside the bound keeps its colour");
}

void TestPartReasons() {
    bool agree = true;
    for (int bits = 0; bits < 16; ++bits) {
        const bool option = bits & 1, path = bits & 2, rays = bits & 4, list = bits & 8;
        agree = agree && ((P::DirectOff(option, path, rays, list) == nullptr) == P::DirectWanted(option, path, rays, list));
    }
    Expect(agree, "the direct light names a reason exactly when it is off");
    Expect(P::SunOff(true, true) == nullptr && P::SunOff(false, true) != nullptr && P::SunOff(true, false) != nullptr,
           "the sun names a reason exactly when it is off");
    Expect(P::BounceLightsOff(true, true, true) == nullptr && P::BounceLightsOff(true, false, true) != nullptr &&
               P::BounceLightsOff(false, true, true) != nullptr && P::BounceLightsOff(true, true, false) != nullptr,
           "the bounce lights name a reason exactly when they are off");
}

int RunSuite() {
    g_failed = 0;
    TestAttenuation();
    TestSpecPower();
    TestShade();
    TestSuppress();
    TestReservoir();
    TestTemporal();
    TestSubstitute();
    TestListedDiffuse();
    TestDirect();
    TestSunTrace();
    TestPackBounceLights();
    TestBounceSampling();
    TestListedSameFromEveryView();
    TestListedHandoff();
    TestHunterLanternKeepsLampShadow();
    TestLampTrace();
    TestListedOnce();
    TestNearLight();
    TestListedSkipsMoving();
    TestRedMoonLight();
    TestBounceLightRange();
    TestPartReasons();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_PATH_LIGHT_RULES_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= P::kMutants; ++m) {
        P::g_mutant = m;
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("path-light-rules mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m && !found) {
            std::printf("path-light-rules mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) {
        return 1;
    }
    std::printf("path-light-rules mutants: all %d caught\n", P::kMutants);
    return 0;
#else
    if (RunSuite()) {
        std::printf("path-light-rules: %d checks failed\n", g_failed);
        return 1;
    }
    std::printf("path-light-rules: all tests passed\n");
    return 0;
#endif
}
