// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "video_core/amdgpu/regs.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <utility>

namespace BbEngine::GxDrawState {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

enum class Mode : u8 { Off, On, Compare };
inline constexpr const char* kSwitch = "LANTERN_GX_DRAW_STATE";

inline Mode ModeOf(int value) {
    return value >= 2 ? Mode::Compare : value == 1 ? Mode::On : Mode::Off;
}

inline int ModeNumber(Mode mode) {
    return mode == Mode::Compare ? 2 : mode == Mode::On ? 1 : 0;
}

enum class Mutant : u8 { None, BuildSkipsBlend, BuildViewportFromEntryOne, BuildSkipsPrimitive, CompareSkipsDepth, CompareSkipsLast, BuildScissorFromEntryOne, kCount };
#ifdef LANTERN_GX_DRAW_STATE_MUTANTS
inline Mutant selected_mutant = Mutant::None;
inline bool Mutated(Mutant mutant) {
    return selected_mutant == mutant;
}
#else
inline constexpr bool Mutated(Mutant) {
    return false;
}
#endif

#define LANTERN_GX_DRAW_STATE_FIELDS(X)                                                                                          \
    X(primitive_type) X(index_buffer_type) X(index_base_address) X(viewport_control) X(clipper_control) X(polygon_control)       \
    X(poly_offset) X(screen_scissor) X(mode_control) X(blend_control) X(color_target_mask) X(blend_constants) X(depth_control)  \
    X(stencil_control) X(stencil_ref_front) X(stencil_ref_back) X(depth_bounds_min) X(depth_bounds_max)

#define LANTERN_GX_DRAW_STATE_ENTRY_FIELDS(X) X(viewports) X(viewport_depths) X(viewport_scissors)

template <typename T> using Plain = std::remove_cvref_t<T>;
template <typename T> using Entry = typename Plain<T>::value_type;

struct State {
#define LANTERN_GX_DRAW_STATE_MEMBER(name) Plain<decltype(std::declval<AmdGpu::Regs>().name)> name;
    LANTERN_GX_DRAW_STATE_FIELDS(LANTERN_GX_DRAW_STATE_MEMBER)
#undef LANTERN_GX_DRAW_STATE_MEMBER
#define LANTERN_GX_DRAW_STATE_ENTRY(name) Entry<decltype(std::declval<AmdGpu::Regs>().name)> name##0;
    LANTERN_GX_DRAW_STATE_ENTRY_FIELDS(LANTERN_GX_DRAW_STATE_ENTRY)
#undef LANTERN_GX_DRAW_STATE_ENTRY

    bool IsClipDisabled() const {
        return clipper_control.clip_disable || primitive_type == AmdGpu::PrimitiveType::RectList;
    }
};
static_assert(std::is_trivially_copyable_v<State>);

inline constexpr const char* kFieldNames[] = {
#define LANTERN_GX_DRAW_STATE_NAME(name) #name,
    LANTERN_GX_DRAW_STATE_FIELDS(LANTERN_GX_DRAW_STATE_NAME)
#undef LANTERN_GX_DRAW_STATE_NAME
#define LANTERN_GX_DRAW_STATE_NAME(name) #name "[0]",
    LANTERN_GX_DRAW_STATE_ENTRY_FIELDS(LANTERN_GX_DRAW_STATE_NAME)
#undef LANTERN_GX_DRAW_STATE_NAME
};
inline constexpr u32 kFields = u32(std::size(kFieldNames));

inline void Build(const AmdGpu::Regs& regs, State& out) {
#define LANTERN_GX_DRAW_STATE_COPY(name) std::memcpy(&out.name, &regs.name, sizeof out.name);
    LANTERN_GX_DRAW_STATE_FIELDS(LANTERN_GX_DRAW_STATE_COPY)
#undef LANTERN_GX_DRAW_STATE_COPY
    const std::size_t entry = Mutated(Mutant::BuildViewportFromEntryOne) ? 1 : 0;
    std::memcpy(&out.viewports0, &regs.viewports[entry], sizeof out.viewports0);
    std::memcpy(&out.viewport_depths0, &regs.viewport_depths[0], sizeof out.viewport_depths0);
    std::memcpy(&out.viewport_scissors0, &regs.viewport_scissors[Mutated(Mutant::BuildScissorFromEntryOne) ? 1 : 0], sizeof out.viewport_scissors0);
    if (Mutated(Mutant::BuildSkipsBlend)) std::memset(&out.blend_control, 0, sizeof out.blend_control);
    if (Mutated(Mutant::BuildSkipsPrimitive)) std::memset(&out.primitive_type, 0, sizeof out.primitive_type);
}

inline u32 FirstDifference(const State& state, const AmdGpu::Regs& regs) {
    u32 field = 0;
    const auto same = [&](const void* a, const void* b, std::size_t size) {
        const bool skip = (Mutated(Mutant::CompareSkipsDepth) && field == 12) || (Mutated(Mutant::CompareSkipsLast) && field == kFields - 1);
        const bool equal = skip || std::memcmp(a, b, size) == 0;
        if (equal) ++field;
        return equal;
    };
#define LANTERN_GX_DRAW_STATE_SAME(name) \
    if (!same(&state.name, &regs.name, sizeof state.name)) return field;
    LANTERN_GX_DRAW_STATE_FIELDS(LANTERN_GX_DRAW_STATE_SAME)
#undef LANTERN_GX_DRAW_STATE_SAME
#define LANTERN_GX_DRAW_STATE_SAME(name) \
    if (!same(&state.name##0, &regs.name[0], sizeof state.name##0)) return field;
    LANTERN_GX_DRAW_STATE_ENTRY_FIELDS(LANTERN_GX_DRAW_STATE_SAME)
#undef LANTERN_GX_DRAW_STATE_SAME
    return kFields;
}

enum class Reader : u8 { FilterDraw, FilterDrawPasses, UpdatePrimitiveState, UpdateColorBlendingState, UpdateDepthStencilState, UpdateViewportScissorState, DrawScissor, UpdateUiTransform, NotifyUiDraw, PrepareRenderState, FindTargets, BeginScalarsSame, MakeBeginSignature, BindResources, BindBuffers, ResolveIndexBuffer, UpdateDynamicState, BeginRenderingFull, DepthStencilCopy, PostDraw, kCount };
inline constexpr const char* kReaderNames[] = {"FilterDraw", "FilterDrawPasses", "UpdatePrimitiveState", "UpdateColorBlendingState",
                                              "UpdateDepthStencilState", "UpdateViewportScissorState", "DrawScissor", "UpdateUiTransform", "NotifyUiDraw",
                                              "PrepareRenderState", "FindTargets", "BeginScalarsSame", "MakeBeginSignature", "BindResources", "BindBuffers",
                                              "ResolveIndexBuffer", "UpdateDynamicState", "BeginRenderingFull", "DepthStencilCopy", "PostDraw"};
static_assert(std::size(kReaderNames) == std::size_t(Reader::kCount));
inline constexpr u32 kReaders = u32(Reader::kCount);
}
