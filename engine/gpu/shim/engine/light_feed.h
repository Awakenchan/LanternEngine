// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "../../shadps4/video_core/renderer_vulkan/rt_lamp_rules.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef LANTERN_LIGHT_FEED_MUTANTS
namespace BbEngine::LightList {
inline int g_mutant = 0;
inline constexpr int kMutants = 17;
}
#define LANTERN_LIGHT_FEED_PICK(n, wrong, right) (::BbEngine::LightList::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_LIGHT_FEED_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::LightList {

inline constexpr std::size_t kRenderSystem = 0x5540dd8, kLightManager = 0x5870, kListBegin = 0x18, kListEnd = 0x20;
inline constexpr std::size_t kDiffuse = 0x70, kStrength = 0x94, kKind = 0xa8, kEnabled = 0xb0, kCastsShadow = 0xb1,
                             kPosition = 0x110, kPlacedPosition = 0x120, kUsesPlaced = 0x160;
inline constexpr std::size_t kSpanFirst = kDiffuse, kSpanBytes = kUsesPlaced + 1 - kDiffuse;
inline constexpr std::size_t kPointerBytes = 8;
inline constexpr std::uint64_t kMaxLights = 8192, kFeedList = 4096;
inline constexpr std::size_t kPerFrame = 96, kMovingPerFrame = 64;
inline constexpr std::size_t kNotPublished = ~std::size_t(0);
inline constexpr float kMovingMetres = 0.01f;
inline constexpr std::uint64_t kMovingFrames = 120;
inline constexpr float kReselectMetres = 4.0f;
inline constexpr std::uint64_t kReselectFrames = 30;

inline float Gap(const Vulkan::RtLamps::WorldLight& light, const std::array<float, 3>& camera) {
    const float dx = light.position[0] - camera[0], dy = light.position[1] - camera[1],
                dz = light.position[2] - camera[2];
    return std::max(0.0f, std::sqrt(dx * dx + dy * dy + dz * dz) - LANTERN_LIGHT_FEED_PICK(12, 0.0f, light.radius));
}

inline std::vector<std::size_t> Nearest(std::span<const Vulkan::RtLamps::WorldLight> lights,
                                        const std::array<float, 3>& camera, std::size_t cap) {
    std::vector<std::size_t> order(lights.size());
    for (std::size_t i = 0; i < order.size(); ++i) {
        order[i] = i;
    }
    if (order.size() > cap) {
        std::vector<float> gap(lights.size());
        for (std::size_t i = 0; i < gap.size(); ++i) {
            gap[i] = Gap(lights[i], camera);
        }
        const auto cut = order.begin() + std::ptrdiff_t(cap);
        std::nth_element(order.begin(), cut, order.end(), [&](std::size_t a, std::size_t b) {
            return LANTERN_LIGHT_FEED_PICK(13, gap[a] > gap[b], gap[a] < gap[b]);
        });
        order.resize(cap);
        std::ranges::sort(order);
    }
    return order;
}

struct MemoryReader {
    bool (*read)(void* context, std::uint64_t at, void* out, std::size_t size) = nullptr;
    void* context = nullptr;

    [[nodiscard]] bool Read(std::uint64_t at, void* out, std::size_t size) const {
        return at && read(context, at, out, size);
    }
    template <typename T> [[nodiscard]] bool Peek(std::uint64_t at, T* out) const {
        return Read(at, out, sizeof(T));
    }
    [[nodiscard]] std::uint64_t Follow(std::uint64_t at) const {
        std::uint64_t v = 0;
        return Peek(at, &v) ? v : 0;
    }
};

struct Entry {
    std::array<float, 4> position{}, diffuse{};
    float strength = 0;
    std::uint32_t kind = 0;
    std::uint8_t enabled = 0, casts_shadow = 0;
    bool placed = false;

    [[nodiscard]] bool GameShadow() const {
        return casts_shadow != 0 && LANTERN_LIGHT_FEED_PICK(3, true, strength > 0.0f);
    }
};

inline Entry Decode(const std::array<std::uint8_t, kSpanBytes>& raw) {
    const auto at = [&](std::size_t offset) { return raw.data() + (offset - kSpanFirst); };
    Entry e;
    std::memcpy(e.diffuse.data(), at(kDiffuse), sizeof(e.diffuse));
    std::memcpy(e.position.data(), at(kPosition), sizeof(e.position));
    std::memcpy(&e.strength, at(kStrength), sizeof(e.strength));
    std::memcpy(&e.kind, at(kKind), sizeof(e.kind));
    e.enabled = *at(kEnabled);
    e.casts_shadow = *at(kCastsShadow);
    e.placed = *at(kUsesPlaced) != 0;
    if (LANTERN_LIGHT_FEED_PICK(1, false, e.placed)) {
        std::memcpy(e.position.data(), at(kPlacedPosition),
                    LANTERN_LIGHT_FEED_PICK(2, sizeof(e.position), 3 * sizeof(float)));
    }
    return e;
}

inline std::uint64_t VtableOffset(const MemoryReader& memory, std::uint64_t image, std::uint64_t light) {
    return memory.Follow(light) - image;
}

inline bool ReadEntry(const MemoryReader& memory, std::uint64_t image, std::uint64_t light, Entry& out,
                      std::uint64_t& vtable) {
    std::array<std::uint8_t, kSpanBytes> raw{};
    vtable = light ? VtableOffset(memory, image, light) : 0;
    if (!light || !memory.Read(light + kSpanFirst, raw.data(), raw.size()) ||
        LANTERN_LIGHT_FEED_PICK(4, false, VtableOffset(memory, image, light) != vtable)) {
        return false;
    }
    out = Decode(raw);
    return true;
}

struct ListRange {
    std::uint64_t render = 0, begin = 0, end = 0;
    [[nodiscard]] bool Readable() const {
        const std::uint64_t bytes = end - begin;
        return render && begin && end >= begin &&
               LANTERN_LIGHT_FEED_PICK(5, true, bytes % kPointerBytes == 0) && bytes / kPointerBytes <= kMaxLights;
    }
    [[nodiscard]] std::uint64_t Count() const {
        return (end - begin) / kPointerBytes;
    }
};

inline ListRange ReadListRange(const MemoryReader& memory, std::uint64_t image) {
    ListRange range;
    range.render = memory.Follow(image + kRenderSystem);
    const std::uint64_t manager = range.render ? memory.Follow(range.render + kLightManager) : 0;
    if (manager) {
        range.begin = memory.Follow(manager + kListBegin);
        range.end = memory.Follow(manager + kListEnd);
    }
    return range;
}

class Feeder {
public:
    Feeder(MemoryReader memory, std::uint64_t image) : memory_(memory), image_(image) {}

    bool Feed(std::uint64_t camera_hint = 0) {
        ++frame_;
        camera_known_ = Vulkan::RtLamps::UnpackPosition(camera_hint, camera_);
        const ListRange range = ReadListRange(memory_, image_);
        if (!range.Readable()) {
            ++unreadable_;
            return false;
        }
        const std::size_t count = std::size_t(std::min<std::uint64_t>(range.Count(), kFeedList));
        listed_.resize(count);
        if (count && !memory_.Read(range.begin, listed_.data(), count * kPointerBytes)) {
            ++unreadable_;
            return false;
        }
        if (listed_ != pointers_) {
            pointers_.swap(listed_);
            rebuild_ = LANTERN_LIGHT_FEED_PICK(6, rebuild_, true);
        }
        UpdateWindow(count);
        UpdateMovers();
        if (over_cap_ && camera_known_ && Reselect()) {
            rebuild_ = true;
        }
        if (rebuild_) {
            Rebuild();
            ++rebuilds_;
        }
        return true;
    }

    void Invalidate() {
        rebuild_ = true;
    }
    [[nodiscard]] std::span<const Vulkan::RtLamps::WorldLight> Published() const {
        return published_;
    }
    [[nodiscard]] std::size_t Listed() const {
        return pointers_.size();
    }
    [[nodiscard]] std::size_t Movers() const {
        return movers_.size();
    }
    [[nodiscard]] std::size_t PublishedWithoutShadow() const {
        return std::size_t(std::ranges::count_if(
            seen_, [](const auto& item) { return item.second.published != kNotPublished && !item.second.shadow; }));
    }
    [[nodiscard]] std::uint64_t Reads() const {
        return reads_;
    }
    [[nodiscard]] std::uint64_t Rebuilds() const {
        return rebuilds_;
    }
    [[nodiscard]] std::uint64_t Unreadable() const {
        return unreadable_;
    }
    [[nodiscard]] std::size_t Usable() const {
        return usable_;
    }
    [[nodiscard]] bool NearestOn() const {
        return over_cap_ && selected_known_;
    }
    void ResetCounts() {
        reads_ = rebuilds_ = 0;
    }

private:
    struct Seen {
        Vulkan::RtLamps::WorldLight light{};
        std::uint64_t moved_frame = 0;
        std::size_t published = kNotPublished;
        bool usable = false, mover = false, moved = false, shadow = false;
    };

    void UpdateWindow(std::size_t count) {
        const std::size_t window = std::min(count, kPerFrame);
        for (std::size_t k = 0; k < window; ++k) {
            const std::uint64_t pointer = pointers_[(cursor_ + k) % count];
            Update(pointer, seen_[pointer]);
        }
        cursor_ = count ? (cursor_ + window) % count : 0;
    }

    void Update(std::uint64_t pointer, Seen& seen) {
        ++reads_;
        const bool was = seen.usable;
        Vulkan::RtLamps::WorldLight now{};
        Entry entry;
        std::uint64_t vtable = 0;
        seen.usable = ReadEntry(memory_, image_, pointer, entry, vtable) &&
                      Vulkan::RtLamps::GameLightFeeds(vtable, entry.kind) &&
                      Vulkan::RtLamps::Usable(entry.kind, entry.enabled, entry.position, entry.diffuse, now);
        if (seen.usable != was) {
            rebuild_ = LANTERN_LIGHT_FEED_PICK(7, rebuild_, true);
        }
        if (!seen.usable) {
            return;
        }
        seen.shadow = entry.GameShadow();
        const float dx = now.position[0] - seen.light.position[0], dy = now.position[1] - seen.light.position[1],
                    dz = now.position[2] - seen.light.position[2];
        if (was && dx * dx + dy * dy + dz * dz > kMovingMetres * kMovingMetres) {
            seen.moved_frame = frame_;
            seen.moved = true;
            if (!seen.mover) {
                seen.mover = true;
                movers_.push_back(pointer);
            }
        }
        now.flags = (seen.shadow ? Vulkan::RtLamps::LightGameShadow : 0u) |
                    (LANTERN_LIGHT_FEED_PICK(16, false, LANTERN_LIGHT_FEED_PICK(17, seen.mover, seen.moved))
                         ? Vulkan::RtLamps::LightMoving
                         : 0u);
        seen.light = now;
        if (LANTERN_LIGHT_FEED_PICK(8, false, seen.published < published_.size())) {
            published_[seen.published] = now;
        }
    }

    void UpdateMovers() {
        std::erase_if(movers_, [this](std::uint64_t pointer) {
            const auto it = seen_.find(pointer);
            if (it == seen_.end()) {
                return true;
            }
            if (frame_ - it->second.moved_frame >= kMovingFrames) {
                it->second.mover = false;
                return true;
            }
            return false;
        });
        const std::size_t movers = movers_.size();
        const std::size_t update = std::min(movers, kMovingPerFrame);
        const std::size_t first = movers ? mover_cursor_ % movers : 0;
        due_.clear();
        for (std::size_t k = 0; k < update; ++k) {
            due_.push_back(movers_[(first + k) % movers]);
        }
        mover_cursor_ = movers ? (first + update) % movers : 0;
        for (const std::uint64_t pointer : due_) {
            if (const auto it = seen_.find(pointer); it != seen_.end()) {
                Update(pointer, it->second);
            }
        }
    }

    bool Reselect() const {
        if (!selected_known_ || frame_ - selected_frame_ >= LANTERN_LIGHT_FEED_PICK(14, ~std::uint64_t(0), kReselectFrames)) {
            return true;
        }
        const float dx = camera_[0] - selected_at_[0], dy = camera_[1] - selected_at_[1], dz = camera_[2] - selected_at_[2];
        return dx * dx + dy * dy + dz * dz > kReselectMetres * kReselectMetres;
    }

    void Rebuild() {
        published_.clear();
        std::unordered_map<std::uint64_t, Seen> kept;
        kept.reserve(pointers_.size());
        std::vector<std::uint64_t> usable;
        std::vector<Vulkan::RtLamps::WorldLight> candidates;
        for (const std::uint64_t pointer : pointers_) {
            const auto it = seen_.find(pointer);
            if (it == seen_.end()) {
                continue;
            }
            Seen seen = it->second;
            seen.published = kNotPublished;
            if (seen.usable) {
                usable.push_back(pointer);
                candidates.push_back(seen.light);
            }
            kept.emplace(pointer, seen);
        }
        usable_ = usable.size();
        over_cap_ = usable.size() > Vulkan::RtLamps::FeedCapacity;
        std::vector<std::size_t> chosen;
        if (over_cap_ && LANTERN_LIGHT_FEED_PICK(15, false, camera_known_)) {
            chosen = Nearest(candidates, camera_, Vulkan::RtLamps::FeedCapacity);
            selected_known_ = true;
            selected_at_ = camera_;
            selected_frame_ = frame_;
        } else {
            selected_known_ = false;
            const std::size_t n = std::min<std::size_t>(
                usable.size(), LANTERN_LIGHT_FEED_PICK(9, kFeedList, Vulkan::RtLamps::FeedCapacity));
            chosen.resize(n);
            for (std::size_t i = 0; i < n; ++i) {
                chosen[i] = i;
            }
        }
        for (const std::size_t i : chosen) {
            kept[usable[i]].published = published_.size();
            published_.push_back(candidates[i]);
        }
        if (LANTERN_LIGHT_FEED_PICK(10, false, true)) {
            seen_ = std::move(kept);
        } else {
            for (auto& [pointer, seen] : kept) {
                seen_[pointer] = seen;
            }
        }
        std::erase_if(movers_, [this](std::uint64_t pointer) {
            return LANTERN_LIGHT_FEED_PICK(11, false, !seen_.contains(pointer));
        });
        rebuild_ = false;
    }

    MemoryReader memory_;
    std::uint64_t image_ = 0;
    std::unordered_map<std::uint64_t, Seen> seen_;
    std::vector<std::uint64_t> pointers_, listed_, movers_, due_;
    std::vector<Vulkan::RtLamps::WorldLight> published_;
    bool rebuild_ = true, over_cap_ = false, camera_known_ = false, selected_known_ = false;
    std::array<float, 3> camera_{}, selected_at_{};
    std::uint64_t selected_frame_ = 0;
    std::size_t usable_ = 0;
    std::size_t cursor_ = 0, mover_cursor_ = 0;
    std::uint64_t frame_ = 0, reads_ = 0, rebuilds_ = 0, unreadable_ = 0;
};

}
