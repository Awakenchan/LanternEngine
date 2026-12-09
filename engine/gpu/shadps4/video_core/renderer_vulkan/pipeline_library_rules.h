// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <vulkan/vulkan.h>

#ifdef LANTERN_PIPELINE_LIBRARY_MUTANTS
namespace Vulkan::PipelineLibrary {
inline int g_mutant = 0;
}
#define LANTERN_LIBRARY_PICK(n, wrong, right) (::Vulkan::PipelineLibrary::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_LIBRARY_PICK(n, wrong, right) (right)
#endif

namespace Vulkan::PipelineLibrary {

inline constexpr int kMutants = 15;

enum Part : std::uint8_t { VertexInput, PreRaster, Fragment, Output, kParts };

inline constexpr std::array<VkGraphicsPipelineLibraryFlagsEXT, kParts> kPartFlags = {
    VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT,
    VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT,
    VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT,
    VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT,
};

inline constexpr std::size_t kMaxKeysPerPart = 8192;

inline constexpr VkPipelineCreateFlags kLinkOnlyFlags =
    VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT |
    VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT;

inline VkPipelineCreateFlags LibraryFlags(VkPipelineCreateFlags full, bool relink) {
    const VkPipelineCreateFlags base = (full & ~kLinkOnlyFlags) | VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
    return LANTERN_LIBRARY_PICK(13, base, relink ? base | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT : base);
}

inline VkPipelineCreateFlags FastLinkFlags(VkPipelineCreateFlags full) {
    return LANTERN_LIBRARY_PICK(14, full | VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT, full & ~kLinkOnlyFlags);
}

inline VkPipelineCreateFlags RelinkFlags(VkPipelineCreateFlags full) {
    return LANTERN_LIBRARY_PICK(15, full & ~kLinkOnlyFlags,
                                (full & ~kLinkOnlyFlags) | VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT);
}

struct Parts {
    std::array<std::string, kParts> keys;
    bool ok = false;
};

class Key {
public:
    void U32(std::uint32_t v) { Bytes(&v, sizeof(v)); }
    void U64(std::uint64_t v) { Bytes(&v, sizeof(v)); }
    void F32(float v) { U32(std::bit_cast<std::uint32_t>(v)); }
    void Text(const char* text) {
        const std::size_t size = text ? std::strlen(text) : 0;
        U32(static_cast<std::uint32_t>(size));
        Bytes(text, size);
    }
    void Raw(std::string_view bytes) {
        U32(static_cast<std::uint32_t>(bytes.size()));
        out.append(bytes);
    }
    std::string Take() { return std::move(out); }

private:
    void Bytes(const void* data, std::size_t size) {
        if (size) {
            out.append(static_cast<const char*>(data), size);
        }
    }
    std::string out;
};

inline std::uint64_t HandleBits(const void* handle) {
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(handle));
}

template <typename T>
inline std::uint64_t HandleBits(T handle)
    requires(!std::is_pointer_v<T>)
{
    return static_cast<std::uint64_t>(handle);
}

using LayoutKey = std::string;

inline LayoutKey DescribeSet(const VkDescriptorSetLayoutCreateInfo& set) {
    if (set.pNext) {
        return {};
    }
    Key key;
    key.U32(set.flags);
    key.U32(set.bindingCount);
    for (std::uint32_t i = 0; i < set.bindingCount; ++i) {
        const auto& b = set.pBindings[i];
        if (b.pImmutableSamplers) {
            return {};
        }
        key.U32(b.binding);
        key.U32(static_cast<std::uint32_t>(b.descriptorType));
        key.U32(LANTERN_LIBRARY_PICK(1, 1u, b.descriptorCount));
        key.U32(b.stageFlags);
    }
    return key.Take();
}

inline LayoutKey AppendLayout(const LayoutKey& set, const VkPipelineLayoutCreateInfo& layout, bool second_set_shared) {
    if (set.empty() || layout.pNext || layout.setLayoutCount > 2 ||
        (layout.setLayoutCount == 2 && !second_set_shared)) {
        return {};
    }
    Key key;
    key.Raw(set);
    key.U32(layout.flags);
    key.U32(layout.setLayoutCount);
    key.U32(layout.pushConstantRangeCount);
    for (std::uint32_t i = 0; i < layout.pushConstantRangeCount; ++i) {
        key.U32(layout.pPushConstantRanges[i].stageFlags);
        key.U32(layout.pPushConstantRanges[i].offset);
        key.U32(LANTERN_LIBRARY_PICK(2, 0u, layout.pPushConstantRanges[i].size));
    }
    return key.Take();
}

inline LayoutKey DescribeLayout(const VkDescriptorSetLayoutCreateInfo& set, const VkPipelineLayoutCreateInfo& layout,
                                bool second_set_shared) {
    return AppendLayout(DescribeSet(set), layout, second_set_shared);
}

inline bool Stage(Key& key, const VkPipelineShaderStageCreateInfo& s) {
    if (s.pSpecializationInfo) {
        return false;
    }
    key.U32(s.flags);
    key.U32(s.stage);
    key.U64(HandleBits(s.module));
    key.Text(s.pName);
    std::uint32_t subgroup = 0;
    for (auto* next = static_cast<const VkBaseInStructure*>(s.pNext); next; next = next->pNext) {
        if (next->sType != VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO) {
            return false;
        }
        subgroup = reinterpret_cast<const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo*>(next)->requiredSubgroupSize;
    }
    key.U32(LANTERN_LIBRARY_PICK(3, 0u, subgroup));
    return true;
}

inline bool Rendering(Key& key, const VkGraphicsPipelineCreateInfo& info, bool samples) {
    std::uint32_t found = 0;
    for (auto* next = static_cast<const VkBaseInStructure*>(info.pNext); next; next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
            const auto& r = *reinterpret_cast<const VkPipelineRenderingCreateInfo*>(next);
            key.U32(r.viewMask);
            key.U32(r.colorAttachmentCount);
            for (std::uint32_t i = 0; i < r.colorAttachmentCount; ++i) {
                key.U32(static_cast<std::uint32_t>(r.pColorAttachmentFormats[i]));
            }
            key.U32(static_cast<std::uint32_t>(r.depthAttachmentFormat));
            key.U32(static_cast<std::uint32_t>(LANTERN_LIBRARY_PICK(4, VK_FORMAT_UNDEFINED, r.stencilAttachmentFormat)));
            found |= 1;
        } else if (next->sType == VK_STRUCTURE_TYPE_ATTACHMENT_SAMPLE_COUNT_INFO_AMD) {
            const auto& m = *reinterpret_cast<const VkAttachmentSampleCountInfoAMD*>(next);
            if (samples) {
                key.U32(m.colorAttachmentCount);
                for (std::uint32_t i = 0; i < m.colorAttachmentCount; ++i) {
                    key.U32(static_cast<std::uint32_t>(m.pColorAttachmentSamples[i]));
                }
                key.U32(static_cast<std::uint32_t>(m.depthStencilAttachmentSamples));
            }
            found |= 2;
        } else {
            return false;
        }
    }
    key.U32(found);
    return true;
}

inline bool Multisample(Key& key, const VkPipelineMultisampleStateCreateInfo* m) {
    key.U32(m != nullptr);
    if (!m) {
        return true;
    }
    if (m->pNext || m->pSampleMask) {
        return false;
    }
    key.U32(m->flags);
    key.U32(static_cast<std::uint32_t>(m->rasterizationSamples));
    key.U32(LANTERN_LIBRARY_PICK(5, VK_FALSE, m->sampleShadingEnable));
    key.F32(m->minSampleShading);
    key.U32(m->alphaToCoverageEnable);
    key.U32(m->alphaToOneEnable);
    return true;
}

inline bool Common(Key& key, const VkGraphicsPipelineCreateInfo& info) {
    key.U32(info.flags);
    if (info.basePipelineHandle != VK_NULL_HANDLE || info.renderPass != VK_NULL_HANDLE) {
        return false;
    }
    const auto* d = info.pDynamicState;
    key.U32(d != nullptr);
    if (d) {
        if (d->pNext) {
            return false;
        }
        key.U32(d->dynamicStateCount);
        for (std::uint32_t i = 0; i < d->dynamicStateCount; ++i) {
            key.U32(static_cast<std::uint32_t>(d->pDynamicStates[i]));
        }
    }
    return true;
}

inline bool VertexInputPart(Key& key, const VkGraphicsPipelineCreateInfo& info) {
    const auto* v = info.pVertexInputState;
    key.U32(v != nullptr);
    if (v) {
        key.U32(v->flags);
        key.U32(v->vertexBindingDescriptionCount);
        for (std::uint32_t i = 0; i < v->vertexBindingDescriptionCount; ++i) {
            const auto& b = v->pVertexBindingDescriptions[i];
            key.U32(b.binding);
            key.U32(LANTERN_LIBRARY_PICK(6, 0u, b.stride));
            key.U32(static_cast<std::uint32_t>(b.inputRate));
        }
        key.U32(v->vertexAttributeDescriptionCount);
        for (std::uint32_t i = 0; i < v->vertexAttributeDescriptionCount; ++i) {
            const auto& a = v->pVertexAttributeDescriptions[i];
            key.U32(a.location);
            key.U32(a.binding);
            key.U32(static_cast<std::uint32_t>(a.format));
            key.U32(a.offset);
        }
        for (auto* next = static_cast<const VkBaseInStructure*>(v->pNext); next; next = next->pNext) {
            if (next->sType != VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT) {
                return false;
            }
            const auto& div = *reinterpret_cast<const VkPipelineVertexInputDivisorStateCreateInfoEXT*>(next);
            key.U32(div.vertexBindingDivisorCount);
            for (std::uint32_t i = 0; i < div.vertexBindingDivisorCount; ++i) {
                key.U32(div.pVertexBindingDivisors[i].binding);
                key.U32(LANTERN_LIBRARY_PICK(7, 1u, div.pVertexBindingDivisors[i].divisor));
            }
        }
    }
    const auto* a = info.pInputAssemblyState;
    key.U32(a != nullptr);
    if (a) {
        if (a->pNext) {
            return false;
        }
        key.U32(a->flags);
        key.U32(static_cast<std::uint32_t>(LANTERN_LIBRARY_PICK(8, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, a->topology)));
        key.U32(a->primitiveRestartEnable);
    }
    return true;
}

inline bool PreRasterPart(Key& key, const VkGraphicsPipelineCreateInfo& info, std::string_view layout) {
    key.Raw(layout);
    std::uint32_t stages = 0;
    for (std::uint32_t i = 0; i < info.stageCount; ++i) {
        if (info.pStages[i].stage == VK_SHADER_STAGE_FRAGMENT_BIT) {
            continue;
        }
        ++stages;
        if (!Stage(key, info.pStages[i])) {
            return false;
        }
    }
    key.U32(stages);
    const auto* t = info.pTessellationState;
    key.U32(t != nullptr);
    if (t) {
        if (t->pNext) {
            return false;
        }
        key.U32(t->flags);
        key.U32(t->patchControlPoints);
    }
    const auto* vp = info.pViewportState;
    key.U32(vp != nullptr);
    if (vp) {
        if (vp->pViewports || vp->pScissors) {
            return false;
        }
        key.U32(vp->flags);
        key.U32(vp->viewportCount);
        key.U32(vp->scissorCount);
        std::uint32_t clip = 2;
        for (auto* next = static_cast<const VkBaseInStructure*>(vp->pNext); next; next = next->pNext) {
            if (next->sType != VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT) {
                return false;
            }
            clip = reinterpret_cast<const VkPipelineViewportDepthClipControlCreateInfoEXT*>(next)->negativeOneToOne;
        }
        key.U32(LANTERN_LIBRARY_PICK(9, 2u, clip));
    }
    const auto* r = info.pRasterizationState;
    key.U32(r != nullptr);
    if (r) {
        key.U32(r->flags);
        key.U32(r->depthClampEnable);
        key.U32(r->rasterizerDiscardEnable);
        key.U32(static_cast<std::uint32_t>(r->polygonMode));
        key.U32(r->cullMode);
        key.U32(static_cast<std::uint32_t>(r->frontFace));
        key.U32(r->depthBiasEnable);
        key.F32(r->depthBiasConstantFactor);
        key.F32(r->depthBiasClamp);
        key.F32(r->depthBiasSlopeFactor);
        key.F32(r->lineWidth);
        std::uint32_t provoking = 2, depth_clip = 2;
        for (auto* next = static_cast<const VkBaseInStructure*>(r->pNext); next; next = next->pNext) {
            if (next->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT) {
                provoking = static_cast<std::uint32_t>(
                    reinterpret_cast<const VkPipelineRasterizationProvokingVertexStateCreateInfoEXT*>(next)->provokingVertexMode);
            } else if (next->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT) {
                depth_clip = reinterpret_cast<const VkPipelineRasterizationDepthClipStateCreateInfoEXT*>(next)->depthClipEnable;
            } else {
                return false;
            }
        }
        key.U32(LANTERN_LIBRARY_PICK(10, 2u, provoking));
        key.U32(depth_clip);
    }
    return Rendering(key, info, false);
}

inline bool FragmentPart(Key& key, const VkGraphicsPipelineCreateInfo& info, std::string_view layout) {
    key.Raw(layout);
    std::uint32_t stages = 0;
    for (std::uint32_t i = 0; i < info.stageCount; ++i) {
        if (info.pStages[i].stage != VK_SHADER_STAGE_FRAGMENT_BIT) {
            continue;
        }
        ++stages;
        if (!Stage(key, info.pStages[i])) {
            return false;
        }
    }
    key.U32(stages);
    if (!Multisample(key, info.pMultisampleState)) {
        return false;
    }
    const auto* ds = info.pDepthStencilState;
    key.U32(ds != nullptr);
    if (ds) {
        if (ds->pNext) {
            return false;
        }
        key.U32(ds->flags);
        key.U32(ds->depthTestEnable);
        key.U32(ds->depthWriteEnable);
        key.U32(static_cast<std::uint32_t>(ds->depthCompareOp));
        key.U32(ds->depthBoundsTestEnable);
        key.U32(ds->stencilTestEnable);
        for (const auto* op : {&ds->front, &ds->back}) {
            key.U32(static_cast<std::uint32_t>(op->failOp));
            key.U32(static_cast<std::uint32_t>(op->passOp));
            key.U32(static_cast<std::uint32_t>(op->depthFailOp));
            key.U32(static_cast<std::uint32_t>(op->compareOp));
            key.U32(op->compareMask);
            key.U32(op->writeMask);
            key.U32(op->reference);
        }
        key.F32(ds->minDepthBounds);
        key.F32(ds->maxDepthBounds);
    }
    return Rendering(key, info, false);
}

inline bool OutputPart(Key& key, const VkGraphicsPipelineCreateInfo& info) {
    if (!Multisample(key, info.pMultisampleState)) {
        return false;
    }
    const auto* c = info.pColorBlendState;
    key.U32(c != nullptr);
    if (c) {
        if (c->pNext) {
            return false;
        }
        key.U32(c->flags);
        key.U32(c->logicOpEnable);
        key.U32(static_cast<std::uint32_t>(c->logicOp));
        key.U32(c->attachmentCount);
        for (std::uint32_t i = 0; i < c->attachmentCount; ++i) {
            const auto& a = c->pAttachments[i];
            key.U32(a.blendEnable);
            key.U32(static_cast<std::uint32_t>(a.srcColorBlendFactor));
            key.U32(static_cast<std::uint32_t>(LANTERN_LIBRARY_PICK(11, VK_BLEND_FACTOR_ZERO, a.dstColorBlendFactor)));
            key.U32(static_cast<std::uint32_t>(a.colorBlendOp));
            key.U32(static_cast<std::uint32_t>(a.srcAlphaBlendFactor));
            key.U32(static_cast<std::uint32_t>(a.dstAlphaBlendFactor));
            key.U32(static_cast<std::uint32_t>(a.alphaBlendOp));
            key.U32(a.colorWriteMask);
        }
        for (const float constant : c->blendConstants) {
            key.F32(constant);
        }
    }
    return Rendering(key, info, LANTERN_LIBRARY_PICK(12, false, true));
}

inline Parts Describe(const VkGraphicsPipelineCreateInfo& info, std::string_view layout) {
    Parts parts;
    if (layout.empty() || info.layout == VK_NULL_HANDLE) {
        return parts;
    }
    Key common;
    if (!Common(common, info)) {
        return parts;
    }
    const std::string prefix = common.Take();
    std::array<Key, kParts> keys;
    for (auto& key : keys) {
        key.Raw(prefix);
    }
    if (!VertexInputPart(keys[VertexInput], info) || !PreRasterPart(keys[PreRaster], info, layout) ||
        !FragmentPart(keys[Fragment], info, layout) || !OutputPart(keys[Output], info)) {
        return parts;
    }
    for (std::size_t i = 0; i < kParts; ++i) {
        parts.keys[i] = keys[i].Take();
    }
    parts.ok = true;
    return parts;
}

struct CensusCounts {
    std::uint64_t misses = 0;
    std::uint64_t undescribed = 0;
    std::array<std::uint64_t, kParts> after_miss{};
    std::array<std::uint64_t, kParts> after_warm{};
    std::uint64_t all_after_miss = 0;
    std::uint64_t all_after_warm = 0;
    std::uint64_t warm = 0;
    std::uint64_t full = 0;
};

class Census {
public:
    void Note(const Parts& parts, bool warm) {
        if (warm) {
            ++counts.warm;
        } else {
            ++counts.misses;
        }
        if (!parts.ok) {
            if (!warm) {
                ++counts.undescribed;
            }
            return;
        }
        bool all_miss = true, all_warm = true;
        for (std::size_t i = 0; i < kParts; ++i) {
            const auto& key = parts.keys[i];
            if (warm) {
                Insert(warm_seen[i], key);
                continue;
            }
            const bool from_miss = miss_seen[i].contains(key);
            const bool from_warm = from_miss || warm_seen[i].contains(key);
            counts.after_miss[i] += from_miss;
            counts.after_warm[i] += from_warm;
            all_miss = all_miss && from_miss;
            all_warm = all_warm && from_warm;
            Insert(miss_seen[i], key);
        }
        if (!warm) {
            counts.all_after_miss += all_miss;
            counts.all_after_warm += all_warm;
        }
    }
    const CensusCounts& Counts() const { return counts; }

private:
    void Insert(std::set<std::string, std::less<>>& seen, const std::string& key) {
        if (seen.size() >= kMaxKeysPerPart) {
            ++counts.full;
            return;
        }
        seen.insert(key);
    }
    std::array<std::set<std::string, std::less<>>, kParts> miss_seen, warm_seen;
    CensusCounts counts;
};

}
