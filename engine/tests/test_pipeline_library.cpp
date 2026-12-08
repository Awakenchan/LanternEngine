// SPDX-License-Identifier: GPL-3.0-or-later
#include "video_core/renderer_vulkan/pipeline_library_rules.h"
#include <cstdio>
#include <functional>
#include <string>

namespace L = Vulkan::PipelineLibrary;

namespace {
int g_failed = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAILED: %s\n", what);
        ++g_failed;
    }
}

struct Fixture {
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup{};
    VkPipelineShaderStageCreateInfo stages[2]{};
    VkVertexInputBindingDescription binding{};
    VkVertexInputAttributeDescription attribute{};
    VkVertexInputBindingDivisorDescriptionEXT divisor{};
    VkPipelineVertexInputDivisorStateCreateInfoEXT divisors{};
    VkPipelineVertexInputStateCreateInfo vertex{};
    VkPipelineInputAssemblyStateCreateInfo assembly{};
    VkPipelineTessellationStateCreateInfo tessellation{};
    VkPipelineViewportDepthClipControlCreateInfoEXT clip{};
    VkPipelineViewportStateCreateInfo viewport{};
    VkPipelineRasterizationDepthClipStateCreateInfoEXT depth_clip{};
    VkPipelineRasterizationProvokingVertexStateCreateInfoEXT provoking{};
    VkPipelineRasterizationStateCreateInfo raster{};
    VkPipelineMultisampleStateCreateInfo multisample{};
    VkPipelineDepthStencilStateCreateInfo depth{};
    VkPipelineColorBlendAttachmentState attachment{};
    VkPipelineColorBlendStateCreateInfo blend{};
    VkDynamicState dynamic_states[2]{VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT};
    VkPipelineDynamicStateCreateInfo dynamic{};
    VkSampleCountFlagBits color_samples[1]{VK_SAMPLE_COUNT_1_BIT};
    VkAttachmentSampleCountInfoAMD mixed{};
    VkFormat formats[1]{VK_FORMAT_R8G8B8A8_UNORM};
    VkPipelineRenderingCreateInfo rendering{};
    VkGraphicsPipelineCreateInfo info{};
    VkDescriptorSetLayoutBinding set_bindings[2]{};
    VkDescriptorSetLayoutCreateInfo set{};
    VkPushConstantRange push{};
    VkPipelineLayoutCreateInfo layout{};

    Fixture() {
        subgroup.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO;
        subgroup.requiredSubgroupSize = 64;
        const VkShaderStageFlagBits stage_bits[2]{VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
        for (int i = 0; i < 2; ++i) {
            stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[i].pNext = &subgroup;
            stages[i].stage = stage_bits[i];
            stages[i].module = reinterpret_cast<VkShaderModule>(std::uintptr_t(0x1000 * (i + 1)));
            stages[i].pName = "main";
        }
        binding.binding = 0;
        binding.stride = 32;
        binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
        attribute.location = 0;
        attribute.binding = 0;
        attribute.format = VK_FORMAT_R32G32B32_SFLOAT;
        divisor.binding = 0;
        divisor.divisor = 2;
        divisors.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT;
        divisors.vertexBindingDivisorCount = 1;
        divisors.pVertexBindingDivisors = &divisor;
        vertex.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vertex.pNext = &divisors;
        vertex.vertexBindingDescriptionCount = 1;
        vertex.pVertexBindingDescriptions = &binding;
        vertex.vertexAttributeDescriptionCount = 1;
        vertex.pVertexAttributeDescriptions = &attribute;
        assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        tessellation.sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO;
        tessellation.patchControlPoints = 3;
        clip.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT;
        clip.negativeOneToOne = VK_TRUE;
        viewport.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        viewport.pNext = &clip;
        depth_clip.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT;
        depth_clip.depthClipEnable = VK_TRUE;
        provoking.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT;
        provoking.pNext = &depth_clip;
        provoking.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
        raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        raster.pNext = &provoking;
        raster.polygonMode = VK_POLYGON_MODE_FILL;
        raster.lineWidth = 1.0f;
        multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        depth.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        attachment.blendEnable = VK_TRUE;
        attachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        attachment.colorWriteMask = 0xf;
        blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        blend.attachmentCount = 1;
        blend.pAttachments = &attachment;
        for (float& c : blend.blendConstants) c = 1.0f;
        dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        dynamic.dynamicStateCount = 2;
        dynamic.pDynamicStates = dynamic_states;
        mixed.sType = VK_STRUCTURE_TYPE_ATTACHMENT_SAMPLE_COUNT_INFO_AMD;
        mixed.colorAttachmentCount = 1;
        mixed.pColorAttachmentSamples = color_samples;
        mixed.depthStencilAttachmentSamples = VK_SAMPLE_COUNT_1_BIT;
        rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
        rendering.pNext = &mixed;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachmentFormats = formats;
        rendering.depthAttachmentFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
        rendering.stencilAttachmentFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
        info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        info.pNext = &rendering;
        info.stageCount = 2;
        info.pStages = stages;
        info.pVertexInputState = &vertex;
        info.pInputAssemblyState = &assembly;
        info.pTessellationState = &tessellation;
        info.pViewportState = &viewport;
        info.pRasterizationState = &raster;
        info.pMultisampleState = &multisample;
        info.pDepthStencilState = &depth;
        info.pColorBlendState = &blend;
        info.pDynamicState = &dynamic;
        info.layout = reinterpret_cast<VkPipelineLayout>(std::uintptr_t(0x3000));
        info.basePipelineIndex = -1;
        set_bindings[0].binding = 0;
        set_bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        set_bindings[0].descriptorCount = 1;
        set_bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        set_bindings[1].binding = 1;
        set_bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        set_bindings[1].descriptorCount = 4;
        set_bindings[1].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        set.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        set.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        set.bindingCount = 2;
        set.pBindings = set_bindings;
        push.stageFlags = VK_SHADER_STAGE_ALL_GRAPHICS;
        push.size = 128;
        layout.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        layout.setLayoutCount = 1;
        layout.pushConstantRangeCount = 1;
        layout.pPushConstantRanges = &push;
    }
    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;

    std::string Layout() const { return L::DescribeLayout(set, layout, false); }
    L::Parts Parts() const { return L::Describe(info, Layout()); }
};

int Differs(const L::Parts& a, const L::Parts& b) {
    int mask = 0;
    for (std::size_t i = 0; i < L::kParts; ++i) {
        mask |= (a.keys[i] != b.keys[i]) << i;
    }
    return mask;
}

constexpr int kVi = 1, kPre = 2, kFs = 4, kFo = 8;

void Expect(const char* what, int parts, const std::function<void(Fixture&)>& change) {
    Fixture base;
    Fixture changed;
    change(changed);
    const L::Parts a = base.Parts();
    const L::Parts b = changed.Parts();
    Check(a.ok && b.ok, what);
    Check(Differs(a, b) == parts, what);
}

void TestParts() {
    Fixture f;
    const L::Parts parts = f.Parts();
    Check(parts.ok, "a pipeline of the engine's kind is describable");
    Fixture g;
    Check(Differs(parts, g.Parts()) == 0, "the same state gives the same keys");
    Check(!f.Layout().empty(), "its layout is describable");

    Expect("a set binding's count is in both shader parts", kPre | kFs, [](Fixture& x) { x.set_bindings[1].descriptorCount = 8; });
    Expect("the push range's size is in both shader parts", kPre | kFs, [](Fixture& x) { x.push.size = 256; });
    Expect("the subgroup size is in the shader parts", kPre | kFs, [](Fixture& x) { x.subgroup.requiredSubgroupSize = 32; });
    Expect("the vertex module is pre-rasterization only", kPre, [](Fixture& x) {
        x.stages[0].module = reinterpret_cast<VkShaderModule>(std::uintptr_t(0x1001));
    });
    Expect("the fragment module is the fragment part only", kFs, [](Fixture& x) {
        x.stages[1].module = reinterpret_cast<VkShaderModule>(std::uintptr_t(0x2001));
    });
    Expect("the stencil format is in every part that takes the rendering formats", kPre | kFs | kFo,
           [](Fixture& x) { x.rendering.stencilAttachmentFormat = VK_FORMAT_UNDEFINED; });
    Expect("sample shading is in the fragment and output parts", kFs | kFo,
           [](Fixture& x) { x.multisample.sampleShadingEnable = VK_TRUE; });
    Expect("a binding's stride is vertex input", kVi, [](Fixture& x) { x.binding.stride = 16; });
    Expect("a divisor is vertex input", kVi, [](Fixture& x) { x.divisor.divisor = 1; });
    Expect("the topology is vertex input", kVi, [](Fixture& x) { x.assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; });
    Expect("the clip space is pre-rasterization", kPre, [](Fixture& x) { x.clip.negativeOneToOne = VK_FALSE; });
    Expect("the provoking vertex is pre-rasterization", kPre,
           [](Fixture& x) { x.provoking.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT; });
    Expect("a blend factor is output", kFo, [](Fixture& x) { x.attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE; });
    Expect("the attachments' sample counts are output", kFo,
           [](Fixture& x) { x.mixed.depthStencilAttachmentSamples = VK_SAMPLE_COUNT_4_BIT; });
    Expect("the depth compare is the fragment part", kFs, [](Fixture& x) { x.depth.depthCompareOp = VK_COMPARE_OP_LESS; });
    Expect("the dynamic states are in every part", kVi | kPre | kFs | kFo, [](Fixture& x) { x.dynamic.dynamicStateCount = 1; });
    Expect("the patch size is pre-rasterization", kPre, [](Fixture& x) { x.tessellation.patchControlPoints = 4; });
    Expect("the cull mode is pre-rasterization", kPre, [](Fixture& x) { x.raster.cullMode = VK_CULL_MODE_BACK_BIT; });
    Expect("the attribute format is vertex input", kVi, [](Fixture& x) { x.attribute.format = VK_FORMAT_R32G32_SFLOAT; });
}

void TestUndescribable() {
    VkPipelineRobustnessCreateInfoEXT robustness{};
    robustness.sType = VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT;
    {
        Fixture f;
        f.mixed.pNext = &robustness;
        Check(!f.Parts().ok, "an unknown structure in the create chain is not describable");
    }
    {
        Fixture f;
        f.raster.pNext = &robustness;
        Check(!f.Parts().ok, "an unknown structure in the rasterization chain is not describable");
    }
    {
        Fixture f;
        f.stages[0].pNext = &robustness;
        Check(!f.Parts().ok, "an unknown structure in a stage's chain is not describable");
    }
    {
        Fixture f;
        VkSpecializationInfo spec{};
        f.stages[1].pSpecializationInfo = &spec;
        Check(!f.Parts().ok, "a specialized stage is not describable");
    }
    {
        Fixture f;
        VkSampler sampler = reinterpret_cast<VkSampler>(std::uintptr_t(0x4000));
        f.set_bindings[0].pImmutableSamplers = &sampler;
        Check(f.Layout().empty() && !f.Parts().ok, "a layout with immutable samplers is not describable");
    }
    {
        Fixture f;
        f.layout.setLayoutCount = 2;
        Check(f.Layout().empty(), "a second set is describable only when it is the shared one");
        Check(!L::DescribeLayout(f.set, f.layout, true).empty(), "the shared second set is describable");
    }
    {
        Fixture f;
        f.info.renderPass = reinterpret_cast<VkRenderPass>(std::uintptr_t(0x5000));
        Check(!f.Parts().ok, "a render pass pipeline is not describable");
    }
}

void TestCensus() {
    L::Census census;
    Fixture a;
    Fixture b;
    b.stages[1].module = reinterpret_cast<VkShaderModule>(std::uintptr_t(0x2001));
    Fixture c;
    c.binding.stride = 64;
    c.stages[1].module = reinterpret_cast<VkShaderModule>(std::uintptr_t(0x2001));
    census.Note(a.Parts(), true);
    census.Note(b.Parts(), false);
    auto counts = census.Counts();
    Check(counts.warm == 1 && counts.misses == 1, "start and play pipelines are counted apart");
    Check(counts.after_miss[L::PreRaster] == 0, "nothing came before the first new pipeline in play");
    Check(counts.after_warm[L::PreRaster] == 1 && counts.after_warm[L::Fragment] == 0,
          "the start's parts count separately");
    Check(counts.all_after_warm == 0, "a new fragment module means not all four");
    census.Note(c.Parts(), false);
    counts = census.Counts();
    Check(counts.after_miss[L::VertexInput] == 0 && counts.after_miss[L::Fragment] == 1 &&
              counts.after_miss[L::PreRaster] == 1 && counts.after_miss[L::Output] == 1,
          "a second new pipeline finds the first one's parts");
    census.Note(c.Parts(), false);
    counts = census.Counts();
    Check(counts.all_after_miss == 1 && counts.misses == 3, "the same pipeline again has all four");
    L::Parts none;
    census.Note(none, false);
    Check(census.Counts().undescribed == 1, "an undescribable pipeline is counted");
}

void TestFlags() {
    const VkPipelineCreateFlags full = VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT;
    const VkPipelineCreateFlags retain = VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT;
    const VkPipelineCreateFlags optimize = VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT;
    const VkPipelineCreateFlags library = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
    Check(L::LibraryFlags(full, false) == (full | library), "a library is a library with the pipeline's own flags");
    Check((L::LibraryFlags(full, true) & retain) != 0, "a library a relink will optimize keeps its link-time information");
    Check((L::LibraryFlags(full, false) & retain) == 0, "without the relink it keeps none");
    Check((L::LibraryFlags(full | optimize, true) & optimize) == 0, "a library is never itself optimized at link time");
    Check(L::FastLinkFlags(full) == full, "the fast link has the pipeline's own flags");
    Check((L::FastLinkFlags(full | optimize | library) & (optimize | library)) == 0,
          "the fast link is neither optimized nor a library");
    Check(L::RelinkFlags(full) == (full | optimize), "the relink optimizes at link time");
    Check((L::RelinkFlags(full | library | retain) & (library | retain)) == 0, "the relink is a whole pipeline");
}

int RunSuite() {
    g_failed = 0;
    TestParts();
    TestUndescribable();
    TestCensus();
    TestFlags();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_PIPELINE_LIBRARY_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= L::kMutants; ++m) {
        L::g_mutant = m;
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("pipeline library mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("pipeline library mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("pipeline library mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("pipeline library mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("pipeline library: %d failures\n", g_failed);
        return 1;
    }
    std::printf("pipeline library: all tests passed\n");
    return 0;
#endif
}
