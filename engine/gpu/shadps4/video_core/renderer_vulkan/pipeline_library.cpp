// SPDX-License-Identifier: GPL-3.0-or-later
#include "video_core/renderer_vulkan/pipeline_library.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>
#include "lantern_switches.h"

namespace Vulkan::PipelineLibrary {
namespace {

struct Slot {
    std::mutex mutex;
    vk::UniquePipeline library;
    bool tried = false;
};

struct Libraries {
    std::mutex mutex;
    std::array<std::unordered_map<std::string, std::shared_ptr<Slot>>, kParts> slots;
    std::vector<std::shared_ptr<Slot>> retired;
    Census census;
};

Libraries& Get() {
    static auto* libraries = new Libraries();
    return *libraries;
}

std::atomic<bool> g_active{false};
std::atomic<std::uint64_t> g_linked{0}, g_fallback{0}, g_built[kParts]{}, g_reused[kParts]{}, g_full{0};
std::atomic<std::uint64_t> g_build_us{0}, g_link_us{0}, g_printed{0};
std::atomic<std::uint64_t> g_relinked{0}, g_relink_failed{0}, g_relink_adopted{0}, g_relink_us{0};

std::uint64_t Micros(std::chrono::steady_clock::time_point since) {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - since).count());
}

VkGraphicsPipelineCreateInfo PartInfo(const VkGraphicsPipelineCreateInfo& full, Part part,
                                      VkGraphicsPipelineLibraryCreateInfoEXT& library,
                                      std::vector<VkPipelineShaderStageCreateInfo>& stages) {
    library = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
        .pNext = part == VertexInput ? nullptr : full.pNext,
        .flags = kPartFlags[part],
    };
    VkGraphicsPipelineCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &library,
        .flags = LibraryFlags(full.flags, Relinking()),
        .stageCount = 0,
        .pStages = nullptr,
        .pVertexInputState = nullptr,
        .pInputAssemblyState = nullptr,
        .pTessellationState = nullptr,
        .pViewportState = nullptr,
        .pRasterizationState = nullptr,
        .pMultisampleState = nullptr,
        .pDepthStencilState = nullptr,
        .pColorBlendState = nullptr,
        .pDynamicState = full.pDynamicState,
        .layout = VK_NULL_HANDLE,
        .renderPass = VK_NULL_HANDLE,
        .subpass = 0,
        .basePipelineHandle = VK_NULL_HANDLE,
        .basePipelineIndex = -1,
    };
    stages.clear();
    for (std::uint32_t i = 0; i < full.stageCount; ++i) {
        const bool fragment = full.pStages[i].stage == VK_SHADER_STAGE_FRAGMENT_BIT;
        if ((part == PreRaster && !fragment) || (part == Fragment && fragment)) {
            stages.push_back(full.pStages[i]);
        }
    }
    switch (part) {
    case VertexInput:
        info.pVertexInputState = full.pVertexInputState;
        info.pInputAssemblyState = full.pInputAssemblyState;
        break;
    case PreRaster:
        info.stageCount = static_cast<std::uint32_t>(stages.size());
        info.pStages = stages.data();
        info.pTessellationState = full.pTessellationState;
        info.pViewportState = full.pViewportState;
        info.pRasterizationState = full.pRasterizationState;
        info.layout = full.layout;
        break;
    case Fragment:
        info.stageCount = static_cast<std::uint32_t>(stages.size());
        info.pStages = stages.data();
        info.pMultisampleState = full.pMultisampleState;
        info.pDepthStencilState = full.pDepthStencilState;
        info.layout = full.layout;
        break;
    default:
        info.pMultisampleState = full.pMultisampleState;
        info.pColorBlendState = full.pColorBlendState;
        break;
    }
    return info;
}

VkPipeline Library(vk::Device device, vk::PipelineCache cache, const VkGraphicsPipelineCreateInfo& full, Part part,
                   const std::string& key) {
    auto& libraries = Get();
    std::shared_ptr<Slot> slot;
    {
        std::scoped_lock lock(libraries.mutex);
        auto& slots = libraries.slots[part];
        if (const auto at = slots.find(key); at != slots.end()) {
            slot = at->second;
        } else if (slots.size() >= kMaxKeysPerPart) {
            g_full.fetch_add(1, std::memory_order_relaxed);
            return VK_NULL_HANDLE;
        } else {
            slot = std::make_shared<Slot>();
            slots.emplace(key, slot);
        }
    }
    std::scoped_lock lock(slot->mutex);
    if (slot->tried) {
        if (slot->library) {
            g_reused[part].fetch_add(1, std::memory_order_relaxed);
        }
        return *slot->library;
    }
    slot->tried = true;
    VkGraphicsPipelineLibraryCreateInfoEXT library{};
    std::vector<VkPipelineShaderStageCreateInfo> stages;
    const VkGraphicsPipelineCreateInfo info = PartInfo(full, part, library, stages);
    const auto start = std::chrono::steady_clock::now();
    auto [result, created] =
        device.createGraphicsPipelineUnique(cache, *reinterpret_cast<const vk::GraphicsPipelineCreateInfo*>(&info));
    g_build_us.fetch_add(Micros(start), std::memory_order_relaxed);
    if (result != vk::Result::eSuccess) {
        return VK_NULL_HANDLE;
    }
    g_built[part].fetch_add(1, std::memory_order_relaxed);
    slot->library = std::move(created);
    return *slot->library;
}

}

bool Wanted() {
    static const bool wanted = Lantern::Switches::Get().gpl_fast_link;
    return wanted;
}

bool Counting() {
    static const bool counting = Wanted() || Lantern::Switches::Get().frame_stats;
    return counting;
}

bool Relinking() {
    static const bool relinking = Lantern::Switches::Get().gpl_relink;
    return relinking;
}

void Configure(bool device_ready) {
    g_active.store(Wanted() && device_ready, std::memory_order_release);
}

bool Active() {
    return g_active.load(std::memory_order_acquire);
}

LayoutKey SetLayout(const vk::DescriptorSetLayoutCreateInfo& set) {
    if (!Counting()) {
        return {};
    }
    return DescribeSet(*reinterpret_cast<const VkDescriptorSetLayoutCreateInfo*>(&set));
}

LayoutKey Layout(const LayoutKey& set, const vk::PipelineLayoutCreateInfo& layout, bool second_set_shared) {
    if (!Counting()) {
        return {};
    }
    return AppendLayout(set, *reinterpret_cast<const VkPipelineLayoutCreateInfo*>(&layout), second_set_shared);
}

Parts Note(const vk::GraphicsPipelineCreateInfo& info, const LayoutKey& layout, bool warm) {
    if (!Counting()) {
        return {};
    }
    Parts parts = Describe(*reinterpret_cast<const VkGraphicsPipelineCreateInfo*>(&info), layout);
    auto& libraries = Get();
    std::scoped_lock lock(libraries.mutex);
    libraries.census.Note(parts, warm);
    return parts;
}

Linked Link(vk::Device device, vk::PipelineCache cache, const vk::GraphicsPipelineCreateInfo& info,
            const Parts& parts) {
    if (!Active() || !parts.ok) {
        return {};
    }
    const auto& full = *reinterpret_cast<const VkGraphicsPipelineCreateInfo*>(&info);
    std::array<VkPipeline, kParts> libraries{};
    for (std::size_t i = 0; i < kParts; ++i) {
        libraries[i] = Library(device, cache, full, Part(i), parts.keys[i]);
        if (libraries[i] == VK_NULL_HANDLE) {
            g_fallback.fetch_add(1, std::memory_order_relaxed);
            return {};
        }
    }
    const VkPipelineLibraryCreateInfoKHR linked{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR,
        .pNext = nullptr,
        .libraryCount = static_cast<std::uint32_t>(libraries.size()),
        .pLibraries = libraries.data(),
    };
    const VkGraphicsPipelineCreateInfo link{
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &linked,
        .flags = FastLinkFlags(full.flags),
        .stageCount = 0,
        .pStages = nullptr,
        .pVertexInputState = nullptr,
        .pInputAssemblyState = nullptr,
        .pTessellationState = nullptr,
        .pViewportState = nullptr,
        .pRasterizationState = nullptr,
        .pMultisampleState = nullptr,
        .pDepthStencilState = nullptr,
        .pColorBlendState = nullptr,
        .pDynamicState = nullptr,
        .layout = full.layout,
        .renderPass = VK_NULL_HANDLE,
        .subpass = 0,
        .basePipelineHandle = VK_NULL_HANDLE,
        .basePipelineIndex = -1,
    };
    const auto start = std::chrono::steady_clock::now();
    auto [result, created] =
        device.createGraphicsPipelineUnique(cache, *reinterpret_cast<const vk::GraphicsPipelineCreateInfo*>(&link));
    g_link_us.fetch_add(Micros(start), std::memory_order_relaxed);
    if (result != vk::Result::eSuccess) {
        g_fallback.fetch_add(1, std::memory_order_relaxed);
        return {};
    }
    g_linked.fetch_add(1, std::memory_order_relaxed);
    Linked out;
    out.pipeline = std::move(created);
    out.inputs.libraries = libraries;
    out.inputs.layout = full.layout;
    out.inputs.flags = full.flags;
    return out;
}

vk::UniquePipeline Relink(vk::Device device, vk::PipelineCache cache, const LinkInputs& linked) {
    const VkPipelineLibraryCreateInfoKHR libraries{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR,
        .pNext = nullptr,
        .libraryCount = static_cast<std::uint32_t>(linked.libraries.size()),
        .pLibraries = linked.libraries.data(),
    };
    const VkGraphicsPipelineCreateInfo relink{
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &libraries,
        .flags = RelinkFlags(linked.flags),
        .stageCount = 0,
        .pStages = nullptr,
        .pVertexInputState = nullptr,
        .pInputAssemblyState = nullptr,
        .pTessellationState = nullptr,
        .pViewportState = nullptr,
        .pRasterizationState = nullptr,
        .pMultisampleState = nullptr,
        .pDepthStencilState = nullptr,
        .pColorBlendState = nullptr,
        .pDynamicState = nullptr,
        .layout = linked.layout,
        .renderPass = VK_NULL_HANDLE,
        .subpass = 0,
        .basePipelineHandle = VK_NULL_HANDLE,
        .basePipelineIndex = -1,
    };
    const auto start = std::chrono::steady_clock::now();
    auto [result, created] =
        device.createGraphicsPipelineUnique(cache, *reinterpret_cast<const vk::GraphicsPipelineCreateInfo*>(&relink));
    g_relink_us.fetch_add(Micros(start), std::memory_order_relaxed);
    if (result != vk::Result::eSuccess) {
        g_relink_failed.fetch_add(1, std::memory_order_relaxed);
        return {};
    }
    g_relinked.fetch_add(1, std::memory_order_relaxed);
    return std::move(created);
}

void NoteRelinkAdopted() {
    g_relink_adopted.fetch_add(1, std::memory_order_relaxed);
}

void Forget() {
    auto& libraries = Get();
    std::scoped_lock lock(libraries.mutex);
    for (auto& slots : libraries.slots) {
        for (auto& [key, slot] : slots) {
            libraries.retired.push_back(std::move(slot));
        }
        slots.clear();
    }
}

void Print() {
    if (!Counting()) {
        return;
    }
    CensusCounts c;
    {
        auto& libraries = Get();
        std::scoped_lock lock(libraries.mutex);
        c = libraries.census.Counts();
    }
    const auto n = [](const std::atomic<std::uint64_t>& value) {
        return static_cast<unsigned long long>(value.load(std::memory_order_relaxed));
    };
    const std::uint64_t seen = c.misses + c.warm + n(g_linked) + n(g_fallback) + n(g_relinked) + n(g_relink_failed);
    if (!c.misses || g_printed.exchange(seen, std::memory_order_relaxed) == seen) {
        return;
    }
    const auto u = [](std::uint64_t value) { return static_cast<unsigned long long>(value); };
    std::printf("Pipeline library: %llu pipelines new in play (%llu not describable), %llu built at the start; parts an "
                "earlier new pipeline had: vertex input %llu, pre-rasterization %llu, fragment %llu, output %llu, all "
                "four %llu; with the start's too: %llu, %llu, %llu, %llu, all four %llu; %llu parts not kept (full)\n",
                u(c.misses), u(c.undescribed), u(c.warm), u(c.after_miss[0]), u(c.after_miss[1]), u(c.after_miss[2]),
                u(c.after_miss[3]), u(c.all_after_miss), u(c.after_warm[0]), u(c.after_warm[1]), u(c.after_warm[2]),
                u(c.after_warm[3]), u(c.all_after_warm), u(c.full));
    if (Active()) {
        const unsigned long long linked = n(g_linked);
        std::printf("Pipeline library: %llu fast linked (link %.2f ms each), %llu monolithic instead; libraries built "
                    "%llu/%llu/%llu/%llu in %.1f ms, reused %llu/%llu/%llu/%llu; %llu not kept (full)\n",
                    linked, linked ? double(n(g_link_us)) / 1000.0 / double(linked) : 0.0, n(g_fallback),
                    n(g_built[0]), n(g_built[1]), n(g_built[2]), n(g_built[3]), double(n(g_build_us)) / 1000.0,
                    n(g_reused[0]), n(g_reused[1]), n(g_reused[2]), n(g_reused[3]), n(g_full));
        const unsigned long long relinked = n(g_relinked);
        std::printf("Pipeline library: %llu optimized relinks in the background (%.2f ms each), %llu adopted by their "
                    "pipelines, %llu refused (the fast-linked one kept)%s\n",
                    relinked, relinked ? double(n(g_relink_us)) / 1000.0 / double(relinked) : 0.0,
                    n(g_relink_adopted), n(g_relink_failed), Relinking() ? "" : "; off (LANTERN_GPL_RELINK=0)");
    }
}

}
