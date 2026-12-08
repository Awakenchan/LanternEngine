// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <utility>

#include <vk_mem_alloc.h>

#include "engine/vram_owners.h"

namespace Vulkan::VramOwners {
using BbEngine::VramOwners::Owner;
using u64 = std::uint64_t;

inline BbEngine::VramOwners::Ledger ledger;
inline std::atomic<u64> swapchain_bytes{0};
inline std::atomic<u64> rt_pool_held_bytes{0};
inline std::atomic<u64> rt_pool_used_bytes{0};
inline std::mutex live_mutex;
inline std::unordered_map<VmaAllocation, std::pair<Owner, u64>> live;

inline void Note(Owner owner, VmaAllocator allocator, VmaAllocation allocation) {
    if (!allocator || !allocation) {
        return;
    }
    VmaAllocationInfo info{};
    vmaGetAllocationInfo(allocator, allocation, &info);
    VkMemoryPropertyFlags flags = 0;
    vmaGetMemoryTypeProperties(allocator, info.memoryType, &flags);
    if (!(flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
        return;
    }
    std::scoped_lock lock{live_mutex};
    live[allocation] = {owner, info.size};
    ledger.Add(owner, info.size);
}

inline void Forget(VmaAllocation allocation) {
    if (!allocation) {
        return;
    }
    std::scoped_lock lock{live_mutex};
    const auto it = live.find(allocation);
    if (it == live.end()) {
        return;
    }
    ledger.Sub(it->second.first, it->second.second);
    live.erase(it);
}

inline void DestroyBuffer(VmaAllocator allocator, VkBuffer buffer, VmaAllocation allocation) {
    Forget(allocation);
    vmaDestroyBuffer(allocator, buffer, allocation);
}

inline void DestroyImage(VmaAllocator allocator, VkImage image, VmaAllocation allocation) {
    Forget(allocation);
    vmaDestroyImage(allocator, image, allocation);
}

inline void FreeMemory(VmaAllocator allocator, VmaAllocation allocation) {
    Forget(allocation);
    vmaFreeMemory(allocator, allocation);
}
}
