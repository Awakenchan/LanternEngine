// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace BbEngine::VramOwners {
using u64 = std::uint64_t;

enum class Owner : std::uint8_t {
    Unnamed,
    GameData,
    PageTable,
    StreamBuffers,
    Staging,
    Targets,
    Textures,
    UiArt,
    RtScratch,
    RtPositions,
    RtStructures,
    RtImages,
    Upscaler,
    Presenter,
    EngineBuffers,
    kCount
};

inline constexpr std::size_t kOwners = std::size_t(Owner::kCount);

inline constexpr std::array<const char*, kOwners> kNames = {
    "unnamed",         "the game's data copies", "page table",      "stream buffers", "staging",
    "render targets",  "textures",               "UI art",          "RT scratch",     "RT positions",
    "RT structures",   "RT images",              "upscaler",        "presenter",      "engine buffers",
};

#ifdef LANTERN_VRAM_OWNERS_MUTANTS
enum class Mutant : std::uint8_t { None, SubWraps, CacheHoldsTargets, OtherWraps, ScopeNotRestored, UnsortedReport,
                                   NameFromScopeIgnored, SplitOverOther, SlackIsBlocks, UnseenCountsGameData,
                                   SwapchainDropped, SwapchainOneImage, kCount };
inline Mutant selected_mutant = Mutant::None;
inline bool Mutated(Mutant mutant) {
    return selected_mutant == mutant;
}
#define LANTERN_VRAM_OWNERS_MUTATED(name) Mutated(Mutant::name)
#else
#define LANTERN_VRAM_OWNERS_MUTATED(name) false
#endif

inline const char* Name(Owner owner) {
    return kNames[std::size_t(owner) < kOwners ? std::size_t(owner) : 0];
}

inline bool IsCache(Owner owner) {
    if (LANTERN_VRAM_OWNERS_MUTATED(CacheHoldsTargets) && owner == Owner::Targets) return true;
    return owner == Owner::GameData || owner == Owner::Textures || owner == Owner::UiArt || owner == Owner::Staging;
}

class Ledger {
public:
    void Add(Owner owner, u64 bytes) {
        slots[Index(owner)].fetch_add(bytes, std::memory_order_relaxed);
    }

    void Sub(Owner owner, u64 bytes) {
        auto& slot = slots[Index(owner)];
        if (LANTERN_VRAM_OWNERS_MUTATED(SubWraps)) {
            slot.fetch_sub(bytes, std::memory_order_relaxed);
            return;
        }
        u64 now = slot.load(std::memory_order_relaxed);
        while (!slot.compare_exchange_weak(now, now > bytes ? now - bytes : 0, std::memory_order_relaxed)) {
        }
    }

    void Set(Owner owner, u64 bytes) {
        slots[Index(owner)].store(bytes, std::memory_order_relaxed);
    }

    std::array<u64, kOwners> Snapshot() const {
        std::array<u64, kOwners> out{};
        for (std::size_t i = 0; i < kOwners; ++i) out[i] = slots[i].load(std::memory_order_relaxed);
        return out;
    }

private:
    static std::size_t Index(Owner owner) {
        return std::size_t(owner) < kOwners ? std::size_t(owner) : 0;
    }
    std::array<std::atomic<u64>, kOwners> slots{};
};

struct Summary {
    u64 held = 0;
    u64 cache = 0;
    u64 named = 0;
    u64 other = 0;
};

inline Summary Summarize(const std::array<u64, kOwners>& bytes, u64 driver_used) {
    Summary s;
    for (std::size_t i = 0; i < kOwners; ++i) {
        const Owner owner = Owner(i);
        if (owner == Owner::Unnamed) continue;
        (IsCache(owner) ? s.cache : s.held) += bytes[i];
        s.named += bytes[i];
    }
    if (LANTERN_VRAM_OWNERS_MUTATED(OtherWraps)) {
        s.other = driver_used - s.named;
    } else {
        s.other = driver_used > s.named ? driver_used - s.named : 0;
    }
    return s;
}

struct Outside {
    u64 vma_blocks = 0;
    u64 vma_allocations = 0;
    u64 swapchain = 0;
};

struct Split {
    u64 unnamed = 0;
    u64 unseen = 0;
    u64 slack = 0;
    u64 swapchain = 0;
    u64 driver = 0;
};

inline u64 SwapchainBytes(u64 width, u64 height, u64 bytes_per_pixel, u64 images) {
    if (LANTERN_VRAM_OWNERS_MUTATED(SwapchainOneImage)) images = images != 0 ? 1 : 0;
    return width * height * bytes_per_pixel * images;
}

inline Split SplitOther(const std::array<u64, kOwners>& bytes, u64 other, const Outside& outside) {
    u64 noted = 0;
    for (std::size_t i = 0; i < kOwners; ++i) {
        if (Owner(i) == Owner::GameData && !LANTERN_VRAM_OWNERS_MUTATED(UnseenCountsGameData)) continue;
        noted += bytes[i];
    }
    Split split;
    u64 left = other;
    const auto take = [&](u64 want) {
        if (LANTERN_VRAM_OWNERS_MUTATED(SplitOverOther)) {
            left = left > want ? left - want : 0;
            return want;
        }
        const u64 taken = std::min(want, left);
        left -= taken;
        return taken;
    };
    split.unnamed = take(bytes[std::size_t(Owner::Unnamed)]);
    split.unseen = take(outside.vma_allocations > noted ? outside.vma_allocations - noted : 0);
    const u64 slack = LANTERN_VRAM_OWNERS_MUTATED(SlackIsBlocks) ? outside.vma_blocks
                      : outside.vma_blocks > outside.vma_allocations ? outside.vma_blocks - outside.vma_allocations
                                                                       : 0;
    split.slack = take(slack);
    split.swapchain = LANTERN_VRAM_OWNERS_MUTATED(SwapchainDropped) ? 0 : take(outside.swapchain);
    split.driver = left;
    return split;
}

inline std::string Format(const std::array<u64, kOwners>& bytes, u64 driver_used, const Outside& outside = {}) {
    const Summary s = Summarize(bytes, driver_used);
    const Split split = SplitOther(bytes, s.other, outside);
    std::array<std::size_t, kOwners> order{};
    for (std::size_t i = 0; i < kOwners; ++i) order[i] = i;
    if (!LANTERN_VRAM_OWNERS_MUTATED(UnsortedReport)) {
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return bytes[a] > bytes[b]; });
    }
    const auto part = [&](bool cache) {
        std::string text;
        for (const std::size_t i : order) {
            const Owner owner = Owner(i);
            if (owner == Owner::Unnamed || IsCache(owner) != cache || bytes[i] < (u64(1) << 20)) continue;
            if (!text.empty()) text += ", ";
            char item[96];
            std::snprintf(item, sizeof item, "%s %llu", Name(owner), (unsigned long long)(bytes[i] >> 20));
            text += item;
        }
        return text.empty() ? std::string("none") : text;
    };
    char head[256];
    std::snprintf(head, sizeof head,
                  "VRAM by owner: %llu MiB used by the driver's count; held %llu MiB (", (unsigned long long)(driver_used >> 20),
                  (unsigned long long)(s.held >> 20));
    const auto mib = [](u64 v) { return (unsigned long long)(v >> 20); };
    char tail[512];
    std::snprintf(tail, sizeof tail,
                  "); not named %llu MiB: unnamed buffers %llu, VMA allocations no owner saw %llu, free room in VMA "
                  "blocks %llu, swapchain (estimated) %llu, the driver's own and memory outside VMA (pipelines, "
                  "descriptors, command buffers, upscaler and frame generation libraries) %llu",
                  mib(s.other), mib(split.unnamed), mib(split.unseen), mib(split.slack), mib(split.swapchain),
                  mib(split.driver));
    char mid[64];
    std::snprintf(mid, sizeof mid, "); cache, given back when unused %llu MiB (", (unsigned long long)(s.cache >> 20));
    return std::string(head) + part(false) + mid + part(true) + tail;
}

inline thread_local Owner current_scope = Owner::Unnamed;

class Scope {
public:
    explicit Scope(Owner owner) : saved{current_scope} {
        current_scope = owner;
    }
    ~Scope() {
        if (!LANTERN_VRAM_OWNERS_MUTATED(ScopeNotRestored)) current_scope = saved;
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    Owner saved;
};

inline Owner FromScopeOr(Owner fallback) {
    if (LANTERN_VRAM_OWNERS_MUTATED(NameFromScopeIgnored)) return fallback;
    return current_scope != Owner::Unnamed ? current_scope : fallback;
}

inline Owner FromBufferName(std::string_view name, Owner fallback) {
    if (name.find("Page Table") != std::string_view::npos) return Owner::PageTable;
    return fallback;
}
}

#undef LANTERN_VRAM_OWNERS_MUTATED
