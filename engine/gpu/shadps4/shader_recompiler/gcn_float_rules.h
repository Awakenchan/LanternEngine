// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cmath>
#include <cstdint>
#include <limits>

#ifdef LANTERN_GCN_FLOAT_RULES_MUTANTS
namespace Shader::GcnFloat {
inline int g_mutant = 0;
inline constexpr int kMutants = 7;
}
#define LANTERN_GCN_FLOAT_PICK(n, wrong, right) (::Shader::GcnFloat::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_GCN_FLOAT_PICK(n, wrong, right) (right)
#endif

namespace Shader::GcnFloat {

inline constexpr float HalfMax = 65504.0f;
inline constexpr float HalfOver = 65504.00390625f;
inline constexpr float FloatMax = std::numeric_limits<float>::max();
static_assert(HalfOver > HalfMax && HalfOver - HalfMax == 0.00390625f);

inline float PackedHalf(float x) {
    if (!(std::fabs(x) >= LANTERN_GCN_FLOAT_PICK(1, std::numeric_limits<float>::infinity(), HalfOver))) {
        return x;
    }
    return x < 0.0f ? -HalfMax : LANTERN_GCN_FLOAT_PICK(2, x, HalfMax);
}

inline float LegacyMul(float a, float b) {
    return LANTERN_GCN_FLOAT_PICK(3, false, a == 0.0f || b == 0.0f) ? 0.0f : a * b;
}

inline float LegacyMad(float a, float b, float c) {
    return LANTERN_GCN_FLOAT_PICK(4, a * b, LegacyMul(a, b)) + c;
}

inline float ClampInf(float r) {
    if (!LANTERN_GCN_FLOAT_PICK(5, false, std::isinf(r))) {
        return r;
    }
    return r < 0.0f ? -FloatMax : FloatMax;
}

struct ScenePixel {
    float value;
    bool clamped;
};

inline ScenePixel GuardScene(float c) {
    if (LANTERN_GCN_FLOAT_PICK(6, false, std::isnan(c))) {
        return {0.0f, true};
    }
    if (std::fabs(c) > LANTERN_GCN_FLOAT_PICK(7, FloatMax, HalfMax)) {
        return {c < 0.0f ? -HalfMax : HalfMax, true};
    }
    return {c, false};
}

}
