// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/renderer_vulkan/pipeline_library_rules.h"

namespace Vulkan::PipelineLibrary {

bool Wanted();
bool Counting();
void Configure(bool device_ready);
bool Active();
LayoutKey SetLayout(const vk::DescriptorSetLayoutCreateInfo& set);
LayoutKey Layout(const LayoutKey& set, const vk::PipelineLayoutCreateInfo& layout, bool second_set_shared);
Parts Note(const vk::GraphicsPipelineCreateInfo& info, const LayoutKey& layout, bool warm);
struct LinkInputs {
    std::array<VkPipeline, kParts> libraries{};
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipelineCreateFlags flags = 0;
};
struct Linked {
    vk::UniquePipeline pipeline;
    LinkInputs inputs;
};
bool Relinking();
Linked Link(vk::Device device, vk::PipelineCache cache, const vk::GraphicsPipelineCreateInfo& info, const Parts& parts);
vk::UniquePipeline Relink(vk::Device device, vk::PipelineCache cache, const LinkInputs& linked);
void NoteRelinkAdopted();
void Forget();
void Print();

}
