// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <span>

#ifdef LANTERN_TEXSET_LIGHT_MUTANTS
namespace BbEngine::TexsetLight {
inline int g_mutant = 0;
}
#define LANTERN_TEXSET_LIGHT_PICK(n, wrong, right) (::BbEngine::TexsetLight::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_TEXSET_LIGHT_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::TexsetLight {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr int kMutants = 13;

enum Mode : u8 { Off, On, Compare };

struct Range {
    u32 base_level = 0, levels = 0, base_layer = 0, layers = 0;
};

struct Extent {
    u32 levels = 0, layers = 0;
};

constexpr bool Partial(Range range, Extent image) {
    return range.base_level != 0 || LANTERN_TEXSET_LIGHT_PICK(1, false, range.base_layer != 0) ||
           range.levels != image.levels || LANTERN_TEXSET_LIGHT_PICK(2, false, range.layers != image.layers);
}

template <class State>
bool SameTarget(const State& state, const State& target) {
    return state.layout == target.layout && LANTERN_TEXSET_LIGHT_PICK(3, true, state.access_mask == target.access_mask);
}

template <class State>
bool NothingToDo(const State& last, std::span<const State> subresources, Extent image, Range range, const State& target,
                 decltype(State::access_mask) writes, bool scene_proxy) {
    if (LANTERN_TEXSET_LIGHT_PICK(4, false, scene_proxy)) return false;
    if (LANTERN_TEXSET_LIGHT_PICK(5, false, bool(target.access_mask & writes))) return false;
    const bool partial = Partial(range, image);
    if (subresources.empty()) return LANTERN_TEXSET_LIGHT_PICK(6, true, !partial) && SameTarget(last, target);
    if (LANTERN_TEXSET_LIGHT_PICK(7, false, !partial)) return false;
    if (!SameTarget(last, target) || LANTERN_TEXSET_LIGHT_PICK(8, false, last.pl_stage != target.pl_stage)) return false;
    for (u32 level = range.base_level; level < range.base_level + range.levels; ++level) {
        for (u32 layer = range.base_layer; layer < range.base_layer + range.layers; ++layer) {
            const u64 index = u64(level) * image.layers + layer;
            if (LANTERN_TEXSET_LIGHT_PICK(9, false, level >= image.levels || layer >= image.layers) ||
                LANTERN_TEXSET_LIGHT_PICK(10, index >= subresources.size() + 1, index >= subresources.size())) {
                return false;
            }
            if (!SameTarget(subresources[index], target)) return false;
        }
    }
    return true;
}

template <class State>
u64 Fingerprint(const State& last, std::span<const State> subresources) {
    constexpr u64 kPrime = 0x100000001b3ull;
    u64 hash = 0xcbf29ce484222325ull ^ subresources.size();
    const auto mix = [&](const State& state) {
        hash = (hash ^ u64(state.layout)) * kPrime;
        hash = (hash ^ u64(state.access_mask)) * kPrime;
        hash = (hash ^ LANTERN_TEXSET_LIGHT_PICK(11, 0, u64(state.pl_stage))) * kPrime;
    };
    mix(last);
    for (const State& state : subresources) mix(state);
    return hash;
}

enum class Use : u8 { Transit, Skip, TransitAndCheck };

constexpr Use Judge(Mode mode, bool nothing_to_do) {
    if (mode == Off || !nothing_to_do) return Use::Transit;
    return LANTERN_TEXSET_LIGHT_PICK(12, mode == Compare, mode == On) ? Use::Skip : Use::TransitAndCheck;
}

constexpr bool Differs(bool moved, u64 before, u64 after) {
    return moved || LANTERN_TEXSET_LIGHT_PICK(13, false, before != after);
}
}
