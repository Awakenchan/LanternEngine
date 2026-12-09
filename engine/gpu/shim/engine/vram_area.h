// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "vram_owners.h"

namespace BbEngine::VramArea {
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using Bytes = std::array<u64, VramOwners::kOwners>;

inline constexpr u32 kFirstAfterSeconds = 10;
inline constexpr u32 kAfterSeconds = 20;
inline constexpr std::size_t kMostPending = 4;
inline constexpr u32 kSettleSeconds = 10;

#ifdef LANTERN_VRAM_AREA_MUTANTS
enum class Mutant : std::uint8_t { None, OnByDefault, LeaveUsesNow, NoLeaveLine, AfterTooSoon, PendingDropsNewest,
                                   GrowthCountsReleased, PeakIgnored, LoadingIsArea, NoFirstAfter, LeftUsedSince, LeftUnsettled,
                                   LeftDuringLoad, ReentryResets, kCount };
inline Mutant selected_mutant = Mutant::None;
inline bool Mutated(Mutant mutant) {
    return selected_mutant == mutant;
}
#define LANTERN_VRAM_AREA_MUTATED(name) Mutated(Mutant::name)
#else
#define LANTERN_VRAM_AREA_MUTATED(name) false
#endif

inline bool Enabled(const char* text) {
    if (LANTERN_VRAM_AREA_MUTATED(OnByDefault)) return !text || text[0] != '0';
    return text && text[0] == '1';
}

struct Sample {
    u64 driver = 0;
    Bytes bytes{};
};

struct Left {
    u32 area = 0;
    u32 next = 0;
    u32 entered = 0;
    u32 left = 0;
    u64 peak = 0;
    Sample at{};
    u32 reported = 0;
};

inline unsigned long long Mib(u64 bytes) {
    return (unsigned long long)(bytes >> 20);
}

inline std::string OwnerList(const Bytes& bytes) {
    std::array<std::size_t, VramOwners::kOwners> order{};
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return bytes[a] > bytes[b]; });
    std::string text;
    for (const std::size_t i : order) {
        if (bytes[i] < (u64(1) << 20)) continue;
        if (!text.empty()) text += ", ";
        char item[96];
        std::snprintf(item, sizeof item, "%s %llu", VramOwners::Name(VramOwners::Owner(i)), Mib(bytes[i]));
        text += item;
    }
    return text.empty() ? std::string("none") : text;
}

inline std::string AreaName(u32 area) {
    if (area == 0) return "a loading screen or the menu";
    char text[32];
    std::snprintf(text, sizeof text, "area %08x", area);
    return text;
}

inline std::string LeaveLine(const Left& l, const std::string& extra) {
    char head[256];
    std::snprintf(head, sizeof head, "VRAM area %08x: left after %u s for %s; %llu MiB by the driver's count (peak %llu "
                                     "in the area); by owner: ",
                  l.area, l.left - l.entered, AreaName(l.next).c_str(), Mib(l.at.driver), Mib(l.peak));
    return std::string(head) + OwnerList(l.at.bytes) + extra;
}

inline std::string AfterLine(const Left& l, u32 now, u32 area_now, const Sample& s) {
    Bytes released{}, grew{};
    u64 released_all = 0;
    for (std::size_t i = 0; i < released.size(); ++i) {
        const u64 was = l.at.bytes[i], is = s.bytes[i];
        if (was > is || LANTERN_VRAM_AREA_MUTATED(GrowthCountsReleased)) {
            released[i] = was > is ? was - is : is - was;
            released_all += released[i];
        } else {
            grew[i] = is - was;
        }
    }
    const bool fell = s.driver <= l.at.driver;
    const u64 change = fell ? l.at.driver - s.driver : s.driver - l.at.driver;
    char head[320];
    std::snprintf(head, sizeof head, "VRAM area %08x, %u s after leaving (now %s): %llu -> %llu MiB by the driver's "
                                     "count (%s %llu); released by owner %llu MiB: ",
                  l.area, now - l.left, AreaName(area_now).c_str(), Mib(l.at.driver), Mib(s.driver),
                  fell ? "down" : "up", Mib(change), Mib(released_all));
    return std::string(head) + OwnerList(released) + "; grew: " + OwnerList(grew);
}

class Tracker {
public:
    bool Changes(u32 area) const {
        return Area(area) != current;
    }

    std::vector<std::string> Note(u32 now, u32 area, const Sample& s, const std::string& extra = {}) {
        std::vector<std::string> lines;
        area = Area(area);
        if (area != current) {
            if (current != 0 && have_last) {
                Left l{current, area, entered, now, peak, LANTERN_VRAM_AREA_MUTATED(LeaveUsesNow) ? s : last, 0};
                if (!LANTERN_VRAM_AREA_MUTATED(NoLeaveLine)) lines.push_back(LeaveLine(l, extra));
                if (pending.size() >= kMostPending) {
                    if (LANTERN_VRAM_AREA_MUTATED(PendingDropsNewest)) {
                        pending.pop_back();
                    } else {
                        pending.erase(pending.begin());
                    }
                }
                pending.push_back(l);
            }
            if (area != 0 && (area != real_area || LANTERN_VRAM_AREA_MUTATED(ReentryResets))) {
                real_area = area;
                real_entered = now;
            }
            current = area;
            entered = now;
            peak = 0;
        }
        if (current != 0 && !LANTERN_VRAM_AREA_MUTATED(PeakIgnored)) peak = std::max(peak, s.driver);
        last = s;
        have_last = true;
        const u32 after = LANTERN_VRAM_AREA_MUTATED(AfterTooSoon) ? kAfterSeconds - 10 : kAfterSeconds;
        const u32 first = LANTERN_VRAM_AREA_MUTATED(NoFirstAfter) ? after : kFirstAfterSeconds;
        for (auto it = pending.begin(); it != pending.end();) {
            const u32 since = now - it->left;
            if (it->reported == 0 && since >= first && since < after) {
                lines.push_back(AfterLine(*it, now, current, s) + extra);
                it->reported = since;
            }
            if (since >= after) {
                lines.push_back(AfterLine(*it, now, current, s) + extra);
                it = pending.erase(it);
            } else {
                ++it;
            }
        }
        return lines;
    }

    u32 Current() const {
        return current;
    }

    u32 Entered() const {
        return current != 0 && current == real_area ? real_entered : 0;
    }

    std::size_t Pending() const {
        return pending.size();
    }

private:
    static u32 Area(u32 area) {
        if (LANTERN_VRAM_AREA_MUTATED(LoadingIsArea) && area == 0) return 0xffffffffu;
        return area;
    }

    u32 current = 0;
    u32 entered = 0;
    u32 real_area = 0;
    u32 real_entered = 0;
    u64 peak = 0;
    Sample last{};
    bool have_last = false;
    std::vector<Left> pending;
};

inline bool LeftBehind(bool on, u32 area_now, u32 entered, u32 now, u32 last_use) {
    if (!on) return false;
    if ((area_now == 0 || entered == 0) && !LANTERN_VRAM_AREA_MUTATED(LeftDuringLoad)) return false;
    if (now - entered < kSettleSeconds && !LANTERN_VRAM_AREA_MUTATED(LeftUnsettled)) return false;
    return last_use < entered || LANTERN_VRAM_AREA_MUTATED(LeftUsedSince);
}
}

#undef LANTERN_VRAM_AREA_MUTATED
