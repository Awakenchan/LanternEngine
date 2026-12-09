// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace BbEngine::VramCensus {
using u64 = std::uint64_t;

struct Parts {
    u64 used = 0;
    u64 budget = 0;
    u64 images = 0;
    u64 cache_images = 0;
    u64 ui_images = 0;
    u64 game_data = 0;
    u64 game_data_unused = 0;
    u64 staging = 0;
    u64 engine_buffers = 0;
    u64 cache_vulkan = 0;
    u64 cache_extra_copies = 0;
    u64 freeing = 0;
    u64 rt = 0;
    u64 rt_scratch = 0;
    u64 rt_positions = 0;
    u64 rt_structures = 0;
    u64 rt_images = 0;
    u64 rt_pool_held = 0;
    u64 rt_pool_used = 0;
    u64 upscaler = 0;
    u64 presenter = 0;
    u64 engine_owned = 0;
    u64 unnamed = 0;
    u64 vma_noted = 0;
    u64 vma_allocations = 0;
    u64 vma_blocks = 0;
    u64 swapchain = 0;
};

struct RestSplit {
    u64 rt = 0;
    u64 upscaler = 0;
    u64 presenter = 0;
    u64 engine_other = 0;
    u64 unnamed = 0;
    u64 unseen = 0;
    u64 slack = 0;
    u64 swapchain = 0;
    u64 driver = 0;
};

#ifdef LANTERN_LOW_VRAM_MUTANTS
enum class Mutant : std::uint8_t { None, RestIgnoresStaging, RestWraps, UnusedOverData, OursIgnoresFreeing, OursUsesGuestSize,
                                   SplitOverRest, EngineCountedTwice, UnseenWraps, SlackIsBlocks, SwapchainDropped,
                                   PoolUsedOverHeld, kCount };
inline Mutant selected_mutant = Mutant::None;
inline bool Mutated(Mutant mutant) {
    return selected_mutant == mutant;
}
#endif

inline u64 Mib(u64 bytes) {
    return bytes >> 20;
}

inline u64 Counted(const Parts& p) {
    u64 staging = p.staging;
#ifdef LANTERN_LOW_VRAM_MUTANTS
    if (Mutated(Mutant::RestIgnoresStaging)) staging = 0;
#endif
    return p.images + p.game_data + staging + p.engine_buffers;
}

inline u64 Rest(const Parts& p) {
    const u64 counted = Counted(p);
#ifdef LANTERN_LOW_VRAM_MUTANTS
    if (Mutated(Mutant::RestWraps)) return p.used - counted;
#endif
    return p.used > counted ? p.used - counted : 0;
}

inline u64 GameDataUnused(const Parts& p) {
#ifdef LANTERN_LOW_VRAM_MUTANTS
    if (Mutated(Mutant::UnusedOverData)) return p.game_data_unused;
#endif
    return p.game_data_unused < p.game_data ? p.game_data_unused : p.game_data;
}

inline u64 CacheVulkan(const Parts& p) {
#ifdef LANTERN_LOW_VRAM_MUTANTS
    if (Mutated(Mutant::OursUsesGuestSize)) return p.cache_images;
#endif
    return p.cache_vulkan != 0 ? p.cache_vulkan : p.cache_images;
}

inline u64 OursAndUnregistered(const Parts& p) {
    u64 freeing = p.freeing;
#ifdef LANTERN_LOW_VRAM_MUTANTS
    if (Mutated(Mutant::OursIgnoresFreeing)) freeing = 0;
#endif
    const u64 counted = CacheVulkan(p) + p.ui_images + freeing;
    return p.images > counted ? p.images - counted : 0;
}

inline u64 RtPoolUsed(const Parts& p) {
#ifdef LANTERN_LOW_VRAM_MUTANTS
    if (Mutated(Mutant::PoolUsedOverHeld)) return p.rt_pool_used;
#endif
    return p.rt_pool_used < p.rt_pool_held ? p.rt_pool_used : p.rt_pool_held;
}

inline RestSplit SplitRest(const Parts& p) {
    bool over = false;
#ifdef LANTERN_LOW_VRAM_MUTANTS
    over = Mutated(Mutant::SplitOverRest);
#endif
    u64 left = Rest(p);
    const auto take = [&](u64 want) {
        if (over) {
            left = left > want ? left - want : 0;
            return want;
        }
        const u64 taken = want < left ? want : left;
        left -= taken;
        return taken;
    };
    u64 engine_other = p.engine_owned > p.engine_buffers ? p.engine_owned - p.engine_buffers : 0;
    u64 unseen = p.vma_allocations > p.vma_noted ? p.vma_allocations - p.vma_noted : 0;
    u64 slack = p.vma_blocks > p.vma_allocations ? p.vma_blocks - p.vma_allocations : 0;
    u64 swapchain = p.swapchain;
#ifdef LANTERN_LOW_VRAM_MUTANTS
    if (Mutated(Mutant::EngineCountedTwice)) engine_other = p.engine_owned;
    if (Mutated(Mutant::UnseenWraps)) unseen = p.vma_allocations - p.vma_noted;
    if (Mutated(Mutant::SlackIsBlocks)) slack = p.vma_blocks;
    if (Mutated(Mutant::SwapchainDropped)) swapchain = 0;
#endif
    RestSplit r;
    r.rt = take(p.rt);
    r.upscaler = take(p.upscaler);
    r.presenter = take(p.presenter);
    r.engine_other = take(engine_other);
    r.unnamed = take(p.unnamed);
    r.unseen = take(unseen);
    r.slack = take(slack);
    r.swapchain = take(swapchain);
    r.driver = left;
    return r;
}

inline int Format(char* out, std::size_t size, const Parts& p) {
    const RestSplit r = SplitRest(p);
    return std::snprintf(
        out, size,
        "VRAM: %llu of %llu MiB used; images %llu MiB (texture cache %llu, %llu at Vulkan size with %llu of extra "
        "sample-count copies; UI art %llu; waiting to be freed %llu; ours and unregistered %llu); "
        "the game's data %llu MiB (%llu unused); staging %llu MiB; engine buffers %llu MiB; "
        "rest %llu MiB: ray tracing %llu (scratch %llu, positions %llu, structures %llu with pool chunks of %llu "
        "holding %llu, images %llu), upscaler %llu, presenter %llu, other engine buffers %llu, unnamed buffers "
        "%llu, VMA allocations no owner saw %llu, free room in VMA blocks %llu, swapchain (estimated) %llu, the "
        "driver's own and memory outside VMA (pipelines, descriptors, upscaler and frame generation libraries) %llu",
        (unsigned long long)Mib(p.used), (unsigned long long)Mib(p.budget), (unsigned long long)Mib(p.images),
        (unsigned long long)Mib(p.cache_images), (unsigned long long)Mib(CacheVulkan(p)),
        (unsigned long long)Mib(p.cache_extra_copies), (unsigned long long)Mib(p.ui_images),
        (unsigned long long)Mib(p.freeing), (unsigned long long)Mib(OursAndUnregistered(p)),
        (unsigned long long)Mib(p.game_data), (unsigned long long)Mib(GameDataUnused(p)),
        (unsigned long long)Mib(p.staging), (unsigned long long)Mib(p.engine_buffers),
        (unsigned long long)Mib(Rest(p)), (unsigned long long)Mib(r.rt), (unsigned long long)Mib(p.rt_scratch),
        (unsigned long long)Mib(p.rt_positions), (unsigned long long)Mib(p.rt_structures),
        (unsigned long long)Mib(p.rt_pool_held), (unsigned long long)Mib(RtPoolUsed(p)),
        (unsigned long long)Mib(p.rt_images), (unsigned long long)Mib(r.upscaler),
        (unsigned long long)Mib(r.presenter), (unsigned long long)Mib(r.engine_other),
        (unsigned long long)Mib(r.unnamed), (unsigned long long)Mib(r.unseen), (unsigned long long)Mib(r.slack),
        (unsigned long long)Mib(r.swapchain), (unsigned long long)Mib(r.driver));
}
}
