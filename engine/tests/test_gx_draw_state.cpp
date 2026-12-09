// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/gx_draw_state.h"

#include <cstdio>
#include <initializer_list>
#include <memory>
#include <string>

namespace {
namespace D = BbEngine::GxDrawState;
using u32 = std::uint32_t;

int g_failed = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAILED: %s\n", what);
        ++g_failed;
    }
}

std::unique_ptr<AmdGpu::Regs> Filled() {
    auto regs = std::make_unique<AmdGpu::Regs>();
    for (u32 i = 0; i < AmdGpu::Regs::NumRegs; ++i) regs->reg_array[i] = i * 2654435761u + 17;
    return regs;
}

u32 FieldOf(const char* name) {
    for (u32 f = 0; f < D::kFields; ++f) {
        if (std::string(D::kFieldNames[f]) == name) return f;
    }
    return D::kFields;
}

void TestBuild() {
    const auto regs = Filled();
    D::State s;
    D::Build(*regs, s);
    Check(D::FirstDifference(s, *regs) == D::kFields, "a state built from the registers equals them in every field");
    Check(s.primitive_type == regs->primitive_type, "the primitive type is the registers'");
    Check(std::memcmp(&s.blend_control, &regs->blend_control, sizeof s.blend_control) == 0, "all eight blend controls are copied");
    Check(std::memcmp(&s.viewports0, &regs->viewports[0], sizeof s.viewports0) == 0, "viewport 0 is entry 0");
    Check(std::memcmp(&s.viewport_scissors0, &regs->viewport_scissors[0], sizeof s.viewport_scissors0) == 0, "scissor 0 is entry 0");
    Check(s.IsClipDisabled() == regs->IsClipDisabled(), "clip disabled reads as the registers' does");
    regs->primitive_type = AmdGpu::PrimitiveType::RectList;
    regs->clipper_control.clip_disable = 0;
    D::Build(*regs, s);
    Check(s.IsClipDisabled() && regs->IsClipDisabled(), "a rect list disables clipping in the state as in the registers");
}

void TestDifference() {
    const auto regs = Filled();
    D::State s;
    D::Build(*regs, s);
    regs->depth_control.depth_enable ^= 1;
    Check(D::FirstDifference(s, *regs) == FieldOf("depth_control"), "a changed depth control is named");
    regs->depth_control.depth_enable ^= 1;
    regs->viewport_scissors[0].top_left_x ^= 1;
    Check(D::FirstDifference(s, *regs) == FieldOf("viewport_scissors[0]"), "a changed scissor 0 is named, the last field");
    D::Build(*regs, s);
    regs->viewport_scissors[1].top_left_x ^= 1;
    Check(D::FirstDifference(s, *regs) == D::kFields, "entries 1-15 are not in the state");
    regs->primitive_type = AmdGpu::PrimitiveType::None;
    Check(D::FirstDifference(s, *regs) == FieldOf("primitive_type"), "a changed primitive type is named");
}

void TestDepthStencilReader() {
    struct Input {
        const char* name;
        void* (*at)(AmdGpu::Regs&);
    };
    const Input read[] = {
        {"depth_control", [](AmdGpu::Regs& r) -> void* { return &r.depth_control; }},
        {"polygon_control", [](AmdGpu::Regs& r) -> void* { return &r.polygon_control; }},
        {"poly_offset", [](AmdGpu::Regs& r) -> void* { return &r.poly_offset; }},
        {"stencil_control", [](AmdGpu::Regs& r) -> void* { return &r.stencil_control; }},
        {"stencil_ref_front", [](AmdGpu::Regs& r) -> void* { return &r.stencil_ref_front; }},
        {"stencil_ref_back", [](AmdGpu::Regs& r) -> void* { return &r.stencil_ref_back; }},
        {"depth_bounds_min", [](AmdGpu::Regs& r) -> void* { return &r.depth_bounds_min; }},
        {"depth_bounds_max", [](AmdGpu::Regs& r) -> void* { return &r.depth_bounds_max; }},
    };
    for (const Input& input : read) {
        const auto regs = Filled();
        D::State s;
        D::Build(*regs, s);
        const u32 field = FieldOf(input.name);
        Check(field < D::kFields, "every field UpdateDepthStencilState reads is in the block");
        static_cast<unsigned char*>(input.at(*regs))[0] ^= 1;
        Check(D::FirstDifference(s, *regs) == field, "a changed depth or stencil input of UpdateDepthStencilState is named");
    }
    Check(std::string(D::kReaderNames[u32(D::Reader::UpdateDepthStencilState)]) == "UpdateDepthStencilState", "the depth and stencil reader is named");
}

void TestViewportReader() {
    struct Input {
        const char* name;
        void* (*at)(AmdGpu::Regs&);
    };
    const Input read[] = {
        {"viewport_control", [](AmdGpu::Regs& r) -> void* { return &r.viewport_control; }},
        {"polygon_control", [](AmdGpu::Regs& r) -> void* { return &r.polygon_control; }},
        {"clipper_control", [](AmdGpu::Regs& r) -> void* { return &r.clipper_control; }},
        {"viewports[0]", [](AmdGpu::Regs& r) -> void* { return &r.viewports[0]; }},
        {"viewport_depths[0]", [](AmdGpu::Regs& r) -> void* { return &r.viewport_depths[0]; }},
    };
    for (const Input& input : read) {
        const auto regs = Filled();
        D::State s;
        D::Build(*regs, s);
        const u32 field = FieldOf(input.name);
        Check(field < D::kFields, "every field UpdateViewportScissorState reads for entry 0 is in the block");
        static_cast<unsigned char*>(input.at(*regs))[0] ^= 1;
        Check(D::FirstDifference(s, *regs) == field, "a changed entry-0 input of UpdateViewportScissorState is named");
    }
    const auto regs = Filled();
    D::State s;
    D::Build(*regs, s);
    regs->viewports[1].xscale += 1.0f;
    regs->viewport_depths[1].zmin += 1.0f;
    Check(D::FirstDifference(s, *regs) == D::kFields, "viewport entries 1-15 stay with the registers");
    regs->primitive_type = AmdGpu::PrimitiveType::RectList;
    regs->clipper_control.clip_disable = 0;
    D::Build(*regs, s);
    Check(s.IsClipDisabled(), "the viewport reader's clip-off test follows a rect list in the block");
    Check(std::string(D::kReaderNames[u32(D::Reader::UpdateViewportScissorState)]) == "UpdateViewportScissorState", "the viewport reader is named");
}

void TestScissorReader() {
    struct Input {
        const char* name;
        void* (*at)(AmdGpu::Regs&);
    };
    const Input read[] = {
        {"screen_scissor", [](AmdGpu::Regs& r) -> void* { return &r.screen_scissor; }},
        {"mode_control", [](AmdGpu::Regs& r) -> void* { return &r.mode_control; }},
        {"viewport_scissors[0]", [](AmdGpu::Regs& r) -> void* { return &r.viewport_scissors[0]; }},
    };
    for (const Input& input : read) {
        const auto regs = Filled();
        D::State s;
        D::Build(*regs, s);
        const u32 field = FieldOf(input.name);
        Check(field < D::kFields, "every field DrawScissor reads for entry 0 is in the block");
        static_cast<unsigned char*>(input.at(*regs))[0] ^= 1;
        Check(D::FirstDifference(s, *regs) == field, "a changed entry-0 input of DrawScissor is named");
    }
    const auto regs = Filled();
    regs->viewport_scissors[1].top_left_x ^= 3;
    D::State s;
    D::Build(*regs, s);
    Check(std::memcmp(&s.viewport_scissors0, &regs->viewport_scissors[0], sizeof s.viewport_scissors0) == 0,
          "DrawScissor's entry 0 is the registers' scissor 0, not scissor 1");
    regs->window_scissor.top_left_x ^= 1;
    regs->generic_scissor.top_left_x ^= 1;
    regs->window_offset.window_x_offset ^= 1;
    Check(D::FirstDifference(s, *regs) == D::kFields, "the window and generic scissors and the window offset stay with the registers");
    Check(std::string(D::kReaderNames[u32(D::Reader::DrawScissor)]) == "DrawScissor", "the scissor reader is named");
}

struct ReaderInput {
    const char* field;
    void* (*at)(AmdGpu::Regs&);
};

void CheckReader(D::Reader reader, const char* name, std::initializer_list<ReaderInput> inputs) {
    Check(std::string(D::kReaderNames[u32(reader)]) == name, "a moved reader is named");
    for (const ReaderInput& input : inputs) {
        const auto regs = Filled();
        D::State s;
        D::Build(*regs, s);
        const u32 field = FieldOf(input.field);
        Check(field < D::kFields, "every field a moved reader takes from the block is in the block");
        static_cast<unsigned char*>(input.at(*regs))[0] ^= 1;
        Check(D::FirstDifference(s, *regs) == field, "a changed input of a moved reader is named by its field");
    }
}

void TestUiReaders() {
    CheckReader(D::Reader::UpdateUiTransform, "UpdateUiTransform",
                {{"viewports[0]", [](AmdGpu::Regs& r) -> void* { return &r.viewports[0]; }},
                 {"viewport_control", [](AmdGpu::Regs& r) -> void* { return &r.viewport_control; }},
                 {"clipper_control", [](AmdGpu::Regs& r) -> void* { return &r.clipper_control; }},
                 {"primitive_type", [](AmdGpu::Regs& r) -> void* { return &r.primitive_type; }}});
    CheckReader(D::Reader::NotifyUiDraw, "NotifyUiDraw",
                {{"depth_control", [](AmdGpu::Regs& r) -> void* { return &r.depth_control; }},
                 {"viewports[0]", [](AmdGpu::Regs& r) -> void* { return &r.viewports[0]; }}});
    CheckReader(D::Reader::PrepareRenderState, "PrepareRenderState",
                {{"viewports[0]", [](AmdGpu::Regs& r) -> void* { return &r.viewports[0]; }},
                 {"blend_control", [](AmdGpu::Regs& r) -> void* { return &r.blend_control[0]; }},
                 {"depth_control", [](AmdGpu::Regs& r) -> void* { return &r.depth_control; }}});
    const auto regs = Filled();
    regs->primitive_type = AmdGpu::PrimitiveType::TriangleList;
    regs->clipper_control.clip_disable = 1;
    D::State s;
    D::Build(*regs, s);
    Check(s.IsClipDisabled(), "UpdateUiTransform's window-space test sees clip_disable in the block");
    regs->clipper_control.clip_disable = 0;
    D::Build(*regs, s);
    Check(!s.IsClipDisabled() && !regs->IsClipDisabled(), "a triangle list with clipping on is not window space in the block or the registers");
    Check(s.blend_control[0].enable == regs->blend_control[0].enable, "PrepareRenderState's blend 0 enable is the registers'");
}

void TestTargetAndBindReaders() {
    const auto depth = [](AmdGpu::Regs& r) -> void* { return &r.depth_control; };
    CheckReader(D::Reader::FindTargets, "FindTargets",
                {{"color_target_mask", [](AmdGpu::Regs& r) -> void* { return &r.color_target_mask; }}, {"depth_control", depth}});
    CheckReader(D::Reader::BeginScalarsSame, "BeginScalarsSame", {{"depth_control", depth}});
    CheckReader(D::Reader::MakeBeginSignature, "MakeBeginSignature", {{"depth_control", depth}});
    CheckReader(D::Reader::BindResources, "BindResources",
                {{"blend_control", [](AmdGpu::Regs& r) -> void* { return &r.blend_control[0]; }}});
    CheckReader(D::Reader::BindBuffers, "BindBuffers",
                {{"clipper_control", [](AmdGpu::Regs& r) -> void* { return &r.clipper_control; }}});
    CheckReader(D::Reader::ResolveIndexBuffer, "ResolveIndexBuffer",
                {{"index_buffer_type", [](AmdGpu::Regs& r) -> void* { return &r.index_buffer_type; }},
                 {"index_base_address", [](AmdGpu::Regs& r) -> void* { return &r.index_base_address; }}});
    CheckReader(D::Reader::UpdateDynamicState, "UpdateDynamicState",
                {{"primitive_type", [](AmdGpu::Regs& r) -> void* { return &r.primitive_type; }}});
    CheckReader(D::Reader::BeginRenderingFull, "BeginRenderingFull", {{"depth_control", depth}});
    CheckReader(D::Reader::DepthStencilCopy, "DepthStencilCopy", {{"depth_control", depth}});
    CheckReader(D::Reader::PostDraw, "PostDraw",
                {{"index_buffer_type", [](AmdGpu::Regs& r) -> void* { return &r.index_buffer_type; }},
                 {"index_base_address", [](AmdGpu::Regs& r) -> void* { return &r.index_base_address; }}});
    for (u32 a = 0; a < D::kReaders; ++a) {
        for (u32 b = a + 1; b < D::kReaders; ++b) {
            Check(std::string(D::kReaderNames[a]) != D::kReaderNames[b], "every reader has its own name");
        }
    }
    const auto regs = Filled();
    D::State s;
    D::Build(*regs, s);
    for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        Check(s.color_target_mask.GetMask(cb) == regs->color_target_mask.GetMask(cb), "FindTargets' target mask is the registers' for every target");
    }
    Check(s.clipper_control.user_clip_plane_enable == regs->clipper_control.user_clip_plane_enable, "BindBuffers' clip-plane enable is the registers'");
    Check(s.index_base_address.Address<std::uint64_t>() == regs->index_base_address.Address<std::uint64_t>(), "ResolveIndexBuffer's index base is the registers'");
    Check(s.index_buffer_type.index_type == regs->index_buffer_type.index_type, "ResolveIndexBuffer's index type is the registers'");
    regs->depth_buffer.z_info.num_samples ^= 1;
    regs->clip_user_data[0].data_x ^= 1;
    regs->num_indices ^= 1;
    Check(D::FirstDifference(s, *regs) == D::kFields, "the depth buffer, clip planes and index count stay with the registers");
}

void TestNames() {
    Check(D::kFields == 21, "18 fields and three entry-0 fields");
    Check(FieldOf("depth_control") == 12, "depth control is field 12");
    Check(std::string(D::kReaderNames[0]) == "FilterDraw", "readers are named");
    Check(D::ModeOf(0) == D::Mode::Off && D::ModeOf(1) == D::Mode::On && D::ModeOf(2) == D::Mode::Compare, "the switch's three values");
}

int RunSuite() {
    g_failed = 0;
    TestBuild();
    TestDifference();
    TestNames();
    TestDepthStencilReader();
    TestViewportReader();
    TestScissorReader();
    TestUiReaders();
    TestTargetAndBindReaders();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_GX_DRAW_STATE_MUTANTS
    using D::Mutant;
    int survivors = 0;
    for (int m = 0; m < static_cast<int>(Mutant::kCount); ++m) {
        D::selected_mutant = static_cast<Mutant>(m);
        const int found = RunSuite();
        if (m == static_cast<int>(Mutant::None)) {
            if (found) {
                std::printf("gx draw state mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("gx draw state mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("gx draw state mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("gx draw state mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("gx draw state: %d failures\n", g_failed);
        return 1;
    }
    std::printf("gx draw state: all tests passed\n");
    return 0;
#endif
}
