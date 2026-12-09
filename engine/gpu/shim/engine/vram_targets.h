// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <map>
#include <span>
#include <string>
#include <tuple>
#include <vector>

namespace BbEngine::VramTargets {
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr u32 kIdleSeconds = 10;
inline constexpr std::size_t kTopSizes = 6;

#ifdef LANTERN_VRAM_TARGETS_MUTANTS
enum class Mutant : std::uint8_t { None, TexturesAsTargets, DuplicateKeepsSmallest, DuplicateAcrossKinds, IdleCountsBusy,
                                   SizesUnsorted, ExtraCopiesIgnored, kCount };
inline Mutant selected_mutant = Mutant::None;
inline bool Mutated(Mutant mutant) {
    return selected_mutant == mutant;
}
#define LANTERN_VRAM_TARGETS_MUTATED(name) Mutated(Mutant::name)
#else
#define LANTERN_VRAM_TARGETS_MUTATED(name) false
#endif

enum class Kind : std::uint8_t { Target, UncompressedTexture, CompressedTexture };

struct Item {
    u64 address = 0;
    u32 width = 0;
    u32 height = 0;
    u32 format = 0;
    u64 bytes = 0;
    u64 extra_copies = 0;
    bool bound_as_target = false;
    bool attachment_usage = false;
    bool idle = false;
};

inline Kind KindOf(const Item& item) {
    if (item.bound_as_target) return Kind::Target;
    if (LANTERN_VRAM_TARGETS_MUTATED(TexturesAsTargets) && item.attachment_usage) return Kind::Target;
    return item.attachment_usage ? Kind::UncompressedTexture : Kind::CompressedTexture;
}

struct Group {
    u32 width = 0;
    u32 height = 0;
    u32 format = 0;
    u64 count = 0;
    u64 bytes = 0;
};

struct Census {
    u64 count[3] = {};
    u64 bytes[3] = {};
    u64 idle_targets = 0;
    u64 idle_target_bytes = 0;
    u64 duplicate_images = 0;
    u64 duplicate_bytes = 0;
    u64 extra_copy_bytes = 0;
    std::vector<Group> sizes;
};

inline Census Count(std::span<const Item> items) {
    Census c;
    std::map<std::tuple<u32, u32, u32>, Group> groups;
    std::map<u64, std::vector<u64>> at_address;
    for (const Item& item : items) {
        const Kind kind = KindOf(item);
        const std::size_t k = std::size_t(kind);
        ++c.count[k];
        c.bytes[k] += item.bytes;
        if (!LANTERN_VRAM_TARGETS_MUTATED(ExtraCopiesIgnored)) c.extra_copy_bytes += item.extra_copies;
        if (kind != Kind::Target && !LANTERN_VRAM_TARGETS_MUTATED(DuplicateAcrossKinds)) continue;
        if (item.idle || LANTERN_VRAM_TARGETS_MUTATED(IdleCountsBusy)) {
            ++c.idle_targets;
            c.idle_target_bytes += item.bytes;
        }
        Group& g = groups[{item.width, item.height, item.format}];
        g.width = item.width;
        g.height = item.height;
        g.format = item.format;
        ++g.count;
        g.bytes += item.bytes;
        if (item.address != 0) at_address[item.address].push_back(item.bytes);
    }
    for (auto& [address, sizes] : at_address) {
        if (sizes.size() < 2) continue;
        std::sort(sizes.begin(), sizes.end());
        if (LANTERN_VRAM_TARGETS_MUTATED(DuplicateKeepsSmallest)) {
            for (std::size_t i = 1; i < sizes.size(); ++i) c.duplicate_bytes += sizes[i];
        } else {
            for (std::size_t i = 0; i + 1 < sizes.size(); ++i) c.duplicate_bytes += sizes[i];
        }
        c.duplicate_images += sizes.size() - 1;
    }
    for (const auto& [key, g] : groups) c.sizes.push_back(g);
    if (!LANTERN_VRAM_TARGETS_MUTATED(SizesUnsorted)) {
        std::stable_sort(c.sizes.begin(), c.sizes.end(), [](const Group& a, const Group& b) { return a.bytes > b.bytes; });
    }
    return c;
}

template <typename FormatName> std::string Format(const Census& c, FormatName&& name) {
    const auto mib = [](u64 v) { return (unsigned long long)(v >> 20); };
    char head[640];
    std::snprintf(head, sizeof head,
                  "VRAM images by use: targets (bound as colour or depth) %llu images %llu MiB, %llu MiB of them not "
                  "used for %u s (%llu images), %llu MiB in %llu more images at a target's address (same guest "
                  "address, another size or format); uncompressed textures (counted as render targets by the owners "
                  "line, they take attachment usage) %llu images %llu MiB; compressed textures %llu images %llu MiB; "
                  "extra sample-count copies %llu MiB; targets by size: ",
                  (unsigned long long)c.count[0], mib(c.bytes[0]), mib(c.idle_target_bytes), kIdleSeconds,
                  (unsigned long long)c.idle_targets, mib(c.duplicate_bytes), (unsigned long long)c.duplicate_images,
                  (unsigned long long)c.count[1], mib(c.bytes[1]), (unsigned long long)c.count[2], mib(c.bytes[2]),
                  mib(c.extra_copy_bytes));
    std::string text = head;
    std::size_t shown = 0;
    for (const Group& g : c.sizes) {
        if (shown == kTopSizes) break;
        if (shown++ != 0) text += ", ";
        char item[160];
        std::snprintf(item, sizeof item, "%ux%u %s x%llu %llu MiB", g.width, g.height, name(g.format).c_str(),
                      (unsigned long long)g.count, mib(g.bytes));
        text += item;
    }
    if (shown == 0) text += "none";
    return text;
}
}

#undef LANTERN_VRAM_TARGETS_MUTATED
