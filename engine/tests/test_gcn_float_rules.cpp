// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>

#include "gpu/shadps4/shader_recompiler/gcn_float_rules.h"

namespace {
namespace G = Shader::GcnFloat;
int g_failed = 0;

void Expect(bool ok, [[maybe_unused]] const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_GCN_FLOAT_RULES_MUTANTS
        std::printf("FAILED: %s\n", what);
#endif
    }
}

constexpr float Inf = std::numeric_limits<float>::infinity();
const float NaN = std::numeric_limits<float>::quiet_NaN();

float HalfOfRenderTarget(float x) {
    if (std::isnan(x) || std::isinf(x)) {
        return x;
    }
    return std::fabs(x) >= 65520.0f ? std::copysign(Inf, x) : x;
}

void TestPackedHalf() {
    Expect(G::PackedHalf(1.0f) == 1.0f, "an ordinary colour passes unchanged");
    Expect(G::PackedHalf(-3.5f) == -3.5f, "a negative value passes unchanged");
    Expect(G::PackedHalf(0.0f) == 0.0f, "zero passes unchanged");
    Expect(G::PackedHalf(G::HalfMax) == G::HalfMax, "half's largest value passes unchanged");
    Expect(G::PackedHalf(65519.0f) == G::HalfMax, "a value a round to nearest would keep finite rounds toward zero");
    Expect(G::PackedHalf(65520.0f) == G::HalfMax, "a value a round to nearest makes infinite stays half's largest");
    Expect(G::PackedHalf(1.0e6f) == G::HalfMax, "a far brighter light stays half's largest");
    Expect(G::PackedHalf(-1.0e6f) == -G::HalfMax, "a large negative value keeps its sign");
    Expect(G::PackedHalf(G::FloatMax) == G::HalfMax, "float's largest value stays half's largest");
    Expect(G::PackedHalf(Inf) == G::HalfMax, "an infinity never reaches a render target");
    Expect(G::PackedHalf(-Inf) == -G::HalfMax, "a negative infinity never reaches a render target");
    Expect(std::isnan(G::PackedHalf(NaN)), "a NaN stays a NaN as GCN keeps it");
    Expect(!std::isinf(HalfOfRenderTarget(G::PackedHalf(1.0e9f))), "the render target's own rounding stays finite");
}

void TestLegacyMul() {
    Expect(G::LegacyMul(0.0f, Inf) == 0.0f, "zero times infinity is zero");
    Expect(G::LegacyMul(Inf, 0.0f) == 0.0f, "infinity times zero is zero");
    Expect(G::LegacyMul(0.0f, NaN) == 0.0f, "zero times NaN is zero");
    Expect(G::LegacyMul(-0.0f, Inf) == 0.0f, "negative zero counts as zero");
    Expect(G::LegacyMul(2.0f, 3.0f) == 6.0f, "an ordinary product is the product");
    Expect(std::isinf(G::LegacyMul(2.0f, Inf)), "a non-zero factor keeps the infinity");
    Expect(G::LegacyMad(0.0f, Inf, 5.0f) == 5.0f, "the legacy multiply-add keeps the zero rule");
    Expect(G::LegacyMad(Inf, 0.0f, -1.0f) == -1.0f, "the legacy multiply-add keeps the zero rule either way round");
    Expect(G::LegacyMad(2.0f, 3.0f, 1.0f) == 7.0f, "an ordinary multiply-add is the multiply-add");
}

void TestClampInf() {
    Expect(G::ClampInf(Inf) == G::FloatMax, "a clamped reciprocal of zero is float's largest");
    Expect(G::ClampInf(-Inf) == -G::FloatMax, "a clamped reciprocal of negative zero is its negative");
    Expect(G::ClampInf(0.5f) == 0.5f, "an ordinary reciprocal passes");
    Expect(std::isnan(G::ClampInf(NaN)), "a NaN reciprocal stays NaN");
    Expect(G::LegacyMul(0.0f, G::ClampInf(Inf)) == 0.0f, "a clamped reciprocal times zero is zero");
    Expect(!std::isnan(0.0f * G::ClampInf(Inf)), "a clamped reciprocal times zero is no NaN even in a plain multiply");
}

void TestGuardScene() {
    const auto nan = G::GuardScene(NaN);
    Expect(nan.clamped && nan.value == 0.0f, "a NaN scene pixel is black and counted");
    const auto inf = G::GuardScene(Inf);
    Expect(inf.clamped && inf.value == G::HalfMax, "an infinite scene pixel is half's largest and counted");
    const auto negative = G::GuardScene(-Inf);
    Expect(negative.clamped && negative.value == -G::HalfMax, "a negative infinity keeps its sign");
    const auto past = G::GuardScene(70000.0f);
    Expect(past.clamped && past.value == G::HalfMax, "a value past half's largest is held there and counted");
    const auto fine = G::GuardScene(12.5f);
    Expect(!fine.clamped && fine.value == 12.5f, "an ordinary scene pixel is left alone and not counted");
    const auto top = G::GuardScene(G::HalfMax);
    Expect(!top.clamped && top.value == G::HalfMax, "half's largest itself is not counted");
}

std::array<float, 64> Bloom(std::array<float, 64> row) {
    for (int pass = 0; pass < 8; ++pass) {
        std::array<float, 64> out{};
        for (int i = 0; i < 64; ++i) {
            float sum = 0.0f;
            for (int d = -4; d <= 4; ++d) {
                sum += row[std::size_t(std::clamp(i + d, 0, 63))] * (1.0f / 9.0f);
            }
            out[std::size_t(i)] = sum;
        }
        row = out;
    }
    return row;
}

float Tonemap(float x) {
    return 1.0f - std::exp(-x);
}

void TestYahargulWash() {
    std::array<float, 64> red{}, green{};
    for (int i = 0; i < 64; ++i) {
        red[std::size_t(i)] = 0.02f;
        green[std::size_t(i)] = 0.02f;
    }
    const float moon_red = 2.0e5f, moon_green = 3.0e4f;
    std::array<float, 64> red_before = red, green_before = green;
    red_before[32] = HalfOfRenderTarget(moon_red);
    green_before[32] = HalfOfRenderTarget(moon_green);
    const auto red_wash = Bloom(red_before);
    const auto green_wash = Bloom(green_before);
    Expect(std::isinf(red_wash[0]) && std::isinf(red_wash[63]) && Tonemap(red_wash[0]) == 1.0f &&
               Tonemap(green_wash[0]) < 0.1f,
           "the reproduction: a moon past half's largest turns red infinite across the whole bloom, green stays low");
    std::array<float, 64> red_after = red, green_after = green;
    red_after[32] = HalfOfRenderTarget(G::PackedHalf(moon_red));
    green_after[32] = HalfOfRenderTarget(G::PackedHalf(moon_green));
    const auto red_glow = Bloom(red_after);
    const auto green_glow = Bloom(green_after);
    Expect(!std::isinf(red_glow[0]) && Tonemap(red_glow[0]) < 0.1f && Tonemap(red_glow[63]) < 0.1f,
           "with the export rounded toward zero the far corner keeps its colour");
    Expect(Tonemap(red_glow[32]) > 0.99f && Tonemap(green_glow[32]) > 0.99f, "the moon itself still saturates");
}

int RunSuite() {
    g_failed = 0;
    TestPackedHalf();
    TestLegacyMul();
    TestClampInf();
    TestGuardScene();
    TestYahargulWash();
    return g_failed;
}

}

int main() {
#ifdef LANTERN_GCN_FLOAT_RULES_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= G::kMutants; ++m) {
        G::g_mutant = m;
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("gcn float rules mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m && !found) {
            std::printf("gcn float rules mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) {
        return 1;
    }
    std::printf("gcn float rules mutants: all %d killed\n", G::kMutants);
    return 0;
#else
    const int failed = RunSuite();
    if (failed) {
        std::printf("gcn-float-rules-test: %d checks failed\n", failed);
        return 1;
    }
    std::printf("gcn-float-rules-test: ok\n");
    return 0;
#endif
}
