// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#ifdef LANTERN_IMAGE_HOLDERS_MUTANTS
namespace BbEngine::ImageHolders {
enum class Mutant : std::uint8_t { None, AnyValueOn, UidIgnored, ViewsIgnored, FirstHolderOnly, NoCount,
                                   RemoveKeeps, ReportEarly, ReportWithoutChecks, SlotIgnored, kCount };
inline Mutant selected_mutant = Mutant::None;
}
#define LANTERN_IMAGE_HOLDERS_MUTATED(name) \
    (::BbEngine::ImageHolders::selected_mutant == ::BbEngine::ImageHolders::Mutant::name)
#else
#define LANTERN_IMAGE_HOLDERS_MUTATED(name) false
#endif

namespace BbEngine::ImageHolders {
using u64 = std::uint64_t;
using u32 = std::uint32_t;

inline constexpr std::size_t kImages = 4;
inline constexpr std::size_t kViews = 16;
inline constexpr u64 kReportMs = 30000;
inline constexpr u32 kNoSlot = ~0u;

struct Freed {
    u64 uid = 0;
    u32 slot = kNoSlot;
    u32 width = 0;
    u32 height = 0;
    const char* format = "";
    u64 guest = 0;
    std::array<u64, kImages> images{};
    u32 image_count = 0;
    std::array<u64, kViews> views{};
    u32 view_count = 0;

    void AddImage(u64 image) {
        if (image && image_count < kImages) images[image_count++] = image;
    }
    void AddView(u64 view) {
        if (view && view_count < kViews) views[view_count++] = view;
    }
    bool HasImage(u64 image) const {
        return image && std::find(images.begin(), images.begin() + image_count, image) != images.begin() + image_count;
    }
    bool HasView(u64 view) const {
        if (LANTERN_IMAGE_HOLDERS_MUTATED(ViewsIgnored)) return false;
        return view && std::find(views.begin(), views.begin() + view_count, view) != views.begin() + view_count;
    }
    bool IsUid(u64 other) const {
        if (LANTERN_IMAGE_HOLDERS_MUTATED(UidIgnored)) return false;
        return uid != 0 && other == uid;
    }
    bool IsSlot(u32 other, u64 other_uid) const {
        if (LANTERN_IMAGE_HOLDERS_MUTATED(SlotIgnored)) return false;
        return slot != kNoSlot && other == slot && (other_uid == 0 || other_uid == uid);
    }
};

inline bool Enabled(const char* env) {
    if (!env) return false;
    if (LANTERN_IMAGE_HOLDERS_MUTATED(AnyValueOn)) return env[0] != 0;
    return env[0] == '1' && env[1] == 0;
}

using Query = std::function<bool(const Freed&, char*, std::size_t)>;

class Registry {
public:
    std::size_t Add(const char* name, Query query) {
        std::scoped_lock lock{mutex};
        holders.push_back({++next_id, name, std::move(query), 0});
        return next_id;
    }

    void Remove(std::size_t id) {
        if (!id || LANTERN_IMAGE_HOLDERS_MUTATED(RemoveKeeps)) return;
        std::scoped_lock lock{mutex};
        std::erase_if(holders, [id](const Holder& h) { return h.id == id; });
    }

    template <class Print>
    u32 Check(const Freed& freed, Print&& print) {
        std::scoped_lock lock{mutex};
        ++checked;
        u32 found = 0;
        for (Holder& h : holders) {
            char detail[192] = {};
            if (!h.query(freed, detail, sizeof(detail))) continue;
            if (!LANTERN_IMAGE_HOLDERS_MUTATED(NoCount)) ++h.held;
            ++found;
            char line[384];
            std::snprintf(line, sizeof(line),
                          "Image holders: freed image %llu %ux%u %s guest %#llx still held by %s (%s)",
                          static_cast<unsigned long long>(freed.uid), freed.width, freed.height, freed.format,
                          static_cast<unsigned long long>(freed.guest), h.name.c_str(), detail);
            print(line);
            if (LANTERN_IMAGE_HOLDERS_MUTATED(FirstHolderOnly)) break;
        }
        if (found) ++held_images;
        return found;
    }

    template <class Print>
    bool Report(u64 now_ms, Print&& print) {
        std::scoped_lock lock{mutex};
        if (!LANTERN_IMAGE_HOLDERS_MUTATED(ReportWithoutChecks) && checked == reported_checked) return false;
        if (!LANTERN_IMAGE_HOLDERS_MUTATED(ReportEarly) && now_ms < last_report_ms + kReportMs) return false;
        last_report_ms = now_ms;
        reported_checked = checked;
        std::string line = "Image holders (LANTERN_IMAGE_HOLDERS=1): " + std::to_string(checked) +
                           " freed images checked, " + std::to_string(held_images) + " still held;";
        for (const Holder& h : holders) {
            line += " " + h.name + " " + std::to_string(h.held);
        }
        print(line.c_str());
        return true;
    }

    u64 Held(const char* name) const {
        std::scoped_lock lock{mutex};
        u64 total = 0;
        for (const Holder& h : holders) {
            if (h.name == name) total += h.held;
        }
        return total;
    }

    u64 Checked() const {
        std::scoped_lock lock{mutex};
        return checked;
    }

    std::size_t Count() const {
        std::scoped_lock lock{mutex};
        return holders.size();
    }

private:
    struct Holder {
        std::size_t id;
        std::string name;
        Query query;
        u64 held;
    };
    mutable std::mutex mutex;
    std::vector<Holder> holders;
    std::size_t next_id = 0;
    u64 checked = 0;
    u64 reported_checked = 0;
    u64 held_images = 0;
    u64 last_report_ms = 0;
};

inline Registry& Global() {
    static Registry& registry = *new Registry;
    return registry;
}

class Registration {
public:
    Registration() = default;
    Registration(bool on, const char* name, Query query) {
        if (on) id = Global().Add(name, std::move(query));
    }
    Registration(const Registration&) = delete;
    Registration& operator=(const Registration&) = delete;
    Registration(Registration&& other) noexcept : id{std::exchange(other.id, 0)} {}
    Registration& operator=(Registration&& other) noexcept {
        if (this != &other) {
            Global().Remove(id);
            id = std::exchange(other.id, 0);
        }
        return *this;
    }
    ~Registration() {
        Global().Remove(id);
    }

private:
    std::size_t id = 0;
};

}
