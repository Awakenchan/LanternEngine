// SPDX-License-Identifier: GPL-2.0-or-later
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <vector>
#include "common/hash.h"
#include "common/serdes.h"
#include "shader_recompiler/ir/ir_emitter.h"
#include "shader_recompiler/ir/passes/discard_kind.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/profile.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"

extern "C" {
void runtime_blocked_report(void) {}
[[noreturn]] void runtime_thread_exit(void*) { std::abort(); }
int sys_pad_type(void) { return 0; }
int sys_pad_button(uint32_t, int) { return 0; }
}

using namespace Shader;

namespace {

int g_failures = 0;
bool g_quiet = false;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++g_failures;
        if (!g_quiet) {
            std::printf("FAILED: %s\n", what);
        }
    }
}

const char* Name(DiscardKind kind) {
    switch (kind) {
    case DiscardKind::None:
        return "none";
    case DiscardKind::Screen:
        return "screen";
    case DiscardKind::Unknown:
        return "unknown";
    case DiscardKind::Texture:
        return "texture";
    }
    return "?";
}

struct Shape {
    Common::ObjectPool<IR::Inst> pool;
    std::vector<std::unique_ptr<IR::Block>> owned;
    Info info{};
    IR::Program program{info};

    Shape() {
        info.hw_stage = HwStage::Fragment;
        info.sw_stage = SwStage::Fragment;
    }
    IR::Block& NewBlock() {
        owned.push_back(std::make_unique<IR::Block>(pool));
        IR::Block& block = *owned.back();
        program.blocks.push_back(&block);
        program.post_order_blocks.insert(program.post_order_blocks.begin(), &block);
        return block;
    }
    void Node(IR::Block& block) {
        program.syntax_list.push_back({.data = {.block = &block}, .type = IR::AbstractSyntaxNode::Type::Block});
    }
    void Return() {
        program.syntax_list.push_back({.type = IR::AbstractSyntaxNode::Type::Return});
    }
};

IR::F32 TextureAlpha(IR::IREmitter& ir, IR::Attribute uv) {
    const IR::Value coords = ir.CompositeConstruct(ir.GetAttribute(uv, 0), ir.GetAttribute(uv, 1));
    const IR::Value texel = ir.ImageSampleImplicitLod(ir.Imm32(0u), coords, ir.Imm32(0.0f), IR::Value{}, {});
    return IR::F32{ir.CompositeExtract(texel, 3)};
}

IR::U1 AlphaTest(IR::IREmitter& ir) {
    return ir.FPLessThan(TextureAlpha(ir, IR::Attribute::Param0), ir.Imm32(0.5f));
}

IR::U1 Dither(IR::IREmitter& ir) {
    const IR::F32 x = ir.GetAttribute(IR::Attribute::FragCoord, 0);
    const IR::F32 y = ir.GetAttribute(IR::Attribute::FragCoord, 1);
    const IR::F32 pattern = ir.FPFract(ir.FPMul(ir.FPAdd(x, y), ir.Imm32(0.25f)));
    const IR::F32 fade = ir.BitCast<IR::F32, IR::U32>(ir.ReadConst(ir.GetUserData(IR::ScalarReg::S0), ir.Imm32(4u)));
    return ir.FPLessThan(fade, pattern);
}

DiscardKind Single(const std::function<void(IR::IREmitter&)>& body) {
    Shape shape;
    IR::Block& block = shape.NewBlock();
    IR::IREmitter ir(block);
    body(ir);
    ir.Epilogue();
    shape.Node(block);
    shape.Return();
    return Optimization::ClassifyDiscards(shape.program);
}

void Check(DiscardKind got, DiscardKind want, const char* what) {
    if (got != want && !g_quiet) {
        std::printf("%s: %s, expected %s\n", what, Name(got), Name(want));
    }
    Expect(got == want, what);
}

void TextureAlphaTest() {
    Check(Single([](IR::IREmitter& ir) { ir.Discard(AlphaTest(ir)); }), DiscardKind::Texture,
          "texture alpha test");
}

void FragCoordDither() {
    Check(Single([](IR::IREmitter& ir) { ir.Discard(Dither(ir)); }), DiscardKind::Screen, "screen dither");
}

void ConstantFade() {
    Check(Single([](IR::IREmitter& ir) {
              const IR::F32 fade = ir.BitCast<IR::F32, IR::U32>(ir.GetUserData(IR::ScalarReg::S2));
              ir.Discard(ir.FPLessThan(fade, ir.Imm32(0.01f)));
          }),
          DiscardKind::Screen, "constant fade");
}

void DitherOrAlpha() {
    Check(Single([](IR::IREmitter& ir) { ir.Discard(ir.LogicalOr(Dither(ir), AlphaTest(ir))); }),
          DiscardKind::Texture, "dither or alpha test");
}

void ClipEmulation() {
    Check(Single([](IR::IREmitter& ir) {
              for (u32 comp = 0; comp < 4; ++comp) {
                  ir.Discard(ir.FPLessThan(ir.GetAttribute(IR::Attribute::Param3, comp), ir.Imm32(0.0f)));
              }
          }),
          DiscardKind::Screen, "clip distance emulation");
}

void ClipEmulationAndDither() {
    Check(Single([](IR::IREmitter& ir) {
              ir.Discard(ir.FPLessThan(ir.GetAttribute(IR::Attribute::Param2, 0), ir.Imm32(0.0f)));
              ir.Discard(Dither(ir));
          }),
          DiscardKind::Screen, "clip distance emulation and dither");
}

void PlainDiscard() {
    Check(Single([](IR::IREmitter& ir) { ir.Discard(); }), DiscardKind::Unknown, "plain discard");
}

void NoiseTexture() {
    Check(Single([](IR::IREmitter& ir) {
              const IR::Value coords = ir.CompositeConstruct(
                  ir.FPMul(ir.GetAttribute(IR::Attribute::FragCoord, 0), ir.Imm32(1.0f / 64.0f)),
                  ir.FPMul(ir.GetAttribute(IR::Attribute::FragCoord, 1), ir.Imm32(1.0f / 64.0f)));
              const IR::Value noise =
                  ir.ImageSampleImplicitLod(ir.Imm32(1u), coords, ir.Imm32(0.0f), IR::Value{}, {});
              const IR::F32 fade = ir.BitCast<IR::F32, IR::U32>(ir.GetUserData(IR::ScalarReg::S1));
              ir.Discard(ir.FPLessThan(fade, IR::F32{ir.CompositeExtract(noise, 0)}));
          }),
          DiscardKind::Screen, "noise texture at the pixel position");
}

void OpaqueSource() {
    Check(Single([](IR::IREmitter& ir) { ir.Discard(ir.LogicalNot(ir.GetExec())); }), DiscardKind::Unknown,
          "unresolved exec");
}

void SliceCap() {
    Check(Single([](IR::IREmitter& ir) {
              IR::F32 value = ir.GetAttribute(IR::Attribute::FragCoord, 0);
              for (u32 i = 0; i < 5000; ++i) {
                  value = IR::F32{ir.FPAdd(value, ir.Imm32(1.0f))};
              }
              ir.Discard(ir.FPLessThan(value, ir.Imm32(0.0f)));
          }),
          DiscardKind::Unknown, "slice over the cap");
}

void SliceUnderCap() {
    Check(Single([](IR::IREmitter& ir) {
              IR::F32 value = ir.GetAttribute(IR::Attribute::FragCoord, 0);
              for (u32 i = 0; i < 1000; ++i) {
                  value = IR::F32{ir.FPAdd(value, ir.Imm32(1.0f))};
              }
              ir.Discard(ir.FPLessThan(value, ir.Imm32(0.0f)));
          }),
          DiscardKind::Screen, "slice under the cap");
}

void NoDiscard() {
    Check(Single([](IR::IREmitter& ir) { (void)TextureAlpha(ir, IR::Attribute::Param0); }), DiscardKind::None,
          "no discard");
}

DiscardKind Branchy(bool discard_in_branch) {
    Shape shape;
    IR::Block& entry = shape.NewBlock();
    IR::Block& then_block = shape.NewBlock();
    IR::Block& merge = shape.NewBlock();
    IR::IREmitter entry_ir(entry);
    const IR::U1 cond = AlphaTest(entry_ir);
    entry.AddBranch(&then_block);
    entry.AddBranch(&merge);
    then_block.AddBranch(&merge);
    IR::IREmitter then_ir(then_block);
    IR::IREmitter merge_ir(merge);
    if (discard_in_branch) {
        then_ir.Discard(then_ir.FPLessThan(then_ir.GetAttribute(IR::Attribute::FragCoord, 0), then_ir.Imm32(4.0f)));
    } else {
        const auto phi = merge.PrependNewInst(merge.begin(), IR::Opcode::Phi, {}, u32(IR::Type::U1));
        phi->AddPhiOperand(&entry, IR::Value{false});
        phi->AddPhiOperand(&then_block, IR::Value{true});
        merge_ir.Discard(IR::U1{IR::Value{&*phi}});
    }
    merge_ir.Epilogue();
    shape.Node(entry);
    shape.program.syntax_list.push_back(
        {.data = {.if_node = {.cond = cond, .body = &then_block, .merge = &merge}},
         .type = IR::AbstractSyntaxNode::Type::If});
    shape.Node(then_block);
    shape.program.syntax_list.push_back(
        {.data = {.end_if = {.merge = &merge}}, .type = IR::AbstractSyntaxNode::Type::EndIf});
    shape.Node(merge);
    shape.Return();
    return Optimization::ClassifyDiscards(shape.program);
}

void ControlDependence() {
    Check(Branchy(false), DiscardKind::Texture, "phi chosen by an alpha test branch");
    Check(Branchy(true), DiscardKind::Texture, "discard inside an alpha test branch");
}

void Merge() {
    Expect(MergeDiscardKinds(DiscardKind::Screen, DiscardKind::Unknown) == DiscardKind::Unknown, "merge screen unknown");
    Expect(MergeDiscardKinds(DiscardKind::Unknown, DiscardKind::Screen) == DiscardKind::Unknown, "merge unknown screen");
    Expect(MergeDiscardKinds(DiscardKind::Texture, DiscardKind::Screen) == DiscardKind::Texture, "merge texture screen");
    Expect(MergeDiscardKinds(DiscardKind::None, DiscardKind::Screen) == DiscardKind::Screen, "merge none screen");
    Expect(MergeDiscardKinds(DiscardKind::Screen, DiscardKind::Screen) == DiscardKind::Screen, "merge screen screen");
}

std::optional<DiscardKind> RoundTrip(DiscardKind kind, bool tone_curve, std::optional<u32> forced = std::nullopt) {
    Info original{};
    original.hw_stage = HwStage::Fragment;
    original.sw_stage = SwStage::Fragment;
    original.pgm_hash = 0x5150;
    original.discard_kind = kind;
    original.uses_tone_curve = tone_curve;
    StageSpecialization spec{};
    spec.info = &original;
    spec.runtime_info.Initialize(original.hw_stage, original.sw_stage);
    const auto hash = HashCombine(original.pgm_hash, u64{0});
    Serialization::Archive output;
    Serialization::Writer writer{output};
    writer.Write(u32{8});
    writer.Write(u32{7});
    writer.Write(hash);
    writer.Write(size_t{0});
    spec.Serialize(output);
    original.Serialize(output);
    if (forced) {
        Serialization::Writer tail{output};
        tail.Write(u32{0x314B5344});
        tail.Write(*forced);
    }
    Serialization::Archive input{output.TakeOff()};
    Info restored{};
    restored.discard_kind = DiscardKind::Texture;
    StageSpecialization restored_spec{};
    restored_spec.info = &restored;
    std::optional<Gcn::FetchShaderData> fetch;
    size_t index{};
    if (!Vulkan::LoadShaderMeta(input, restored, fetch, restored_spec, index, hash)) {
        return std::nullopt;
    }
    Expect(restored.uses_tone_curve == tone_curve, "the tone curve part survives");
    return restored.discard_kind;
}

void Records() {
    Expect(RoundTrip(DiscardKind::Screen, false) == DiscardKind::Screen, "a screen record reads as screen");
    Expect(RoundTrip(DiscardKind::Texture, true) == DiscardKind::Texture, "a texture record with a tone curve");
    Expect(RoundTrip(DiscardKind::Unknown, false) == DiscardKind::Unknown, "an unknown record");
    Expect(RoundTrip(DiscardKind::None, false) == DiscardKind::Unknown, "a record without the part reads as unknown");
    Expect(RoundTrip(DiscardKind::None, true) == DiscardKind::Unknown, "an older record with a tone curve");
    Expect(!RoundTrip(DiscardKind::None, false, 9u), "a record with a bad kind is refused");
}

void Pass() {
    Shape shape;
    IR::Block& block = shape.NewBlock();
    IR::IREmitter ir(block);
    ir.Discard(Dither(ir));
    ir.Epilogue();
    shape.Node(block);
    shape.Return();
    Profile profile{};
    Optimization::CollectShaderInfoPass(shape.program, profile);
    Expect(shape.info.has_discard && shape.info.discard_kind == DiscardKind::Screen, "the info pass classifies");

    Shape plain;
    IR::Block& plain_block = plain.NewBlock();
    IR::IREmitter plain_ir(plain_block);
    (void)TextureAlpha(plain_ir, IR::Attribute::Param0);
    plain_ir.Epilogue();
    plain.Node(plain_block);
    plain.Return();
    Optimization::CollectShaderInfoPass(plain.program, profile);
    Expect(!plain.info.has_discard && plain.info.discard_kind == DiscardKind::None, "no discard, no kind");
}

int RunAll() {
    g_failures = 0;
    TextureAlphaTest();
    FragCoordDither();
    ConstantFade();
    DitherOrAlpha();
    ClipEmulation();
    ClipEmulationAndDither();
    PlainDiscard();
    NoiseTexture();
    OpaqueSource();
    SliceCap();
    SliceUnderCap();
    NoDiscard();
    ControlDependence();
    return g_failures;
}

}

int main(int argc, char** argv) {
#ifdef LANTERN_DISCARD_KIND_MUTANTS
    if (argc > 1 && !std::strcmp(argv[1], "--mutants")) {
        g_quiet = true;
        if (RunAll()) {
            std::printf("discard-kind mutants: the unmutated run failed\n");
            return 1;
        }
        int survivors = 0;
        for (int m = 1; m < int(Optimization::DiscardMutant::kCount); ++m) {
            Optimization::g_discard_mutant = m;
            const int found = RunAll();
            std::printf("discard-kind mutants: mutant %d %s (%d checks)\n", m, found ? "caught" : "survived", found);
            survivors += found ? 0 : 1;
        }
        Optimization::g_discard_mutant = 0;
        if (survivors) {
            return 1;
        }
        std::printf("discard-kind mutants: every mutant caught (%d)\n", int(Optimization::DiscardMutant::kCount) - 1);
        return 0;
    }
    std::printf("discard-kind-test: the mutant build runs with --mutants\n");
    return 1;
#else
    (void)argc;
    (void)argv;
    RunAll();
    Merge();
    Records();
    Pass();
    std::printf("Discard kinds: %s (texture alpha test, screen dither, constant fade, dither or alpha, clip "
                "emulation, plain discard, noise texture, unresolved exec, slice cap, control dependence, merge, "
                "cache records, info pass; %d failures)\n",
                g_failures ? "FAILED" : "PASS", g_failures);
    return g_failures ? 1 : 0;
#endif
}
