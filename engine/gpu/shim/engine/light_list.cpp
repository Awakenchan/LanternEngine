// SPDX-License-Identifier: GPL-3.0-or-later
#include "light_list.h"
#include "bbport_platform.h"
#include "bbport_settings.h"
#include "light_feed.h"
#include "../lantern_switches.h"
#include "video_core/renderer_vulkan/path_trace_rules.h"
#include "video_core/renderer_vulkan/rt_lamp_rules.h"
#include "video_core/renderer_vulkan/rt_live_rules.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace BbEngine::LightList {
namespace {
constexpr int kRawReports = 3;
constexpr std::size_t kRawLights = 8, kShownFirst = 3, kShownMoved = 6;
constexpr float kMovedMetres = 0.05f;
constexpr auto kSample = std::chrono::seconds(1), kReport = std::chrono::seconds(5), kFeedReport = std::chrono::seconds(10);

using Clock = std::chrono::steady_clock;

bool ReadGuest(void*, std::uint64_t at, void* out, std::size_t size) {
    return BbPlatform::ReadProcessMemory(reinterpret_cast<const void*>(at), out, size);
}

constexpr MemoryReader kGuest{&ReadGuest, nullptr};

std::uint64_t g_image = 0;
Clock::time_point g_last_sample, g_last_report;
std::unordered_map<std::uint64_t, std::array<float, 3>> g_previous;
std::uint64_t g_samples = 0, g_unreadable = 0;
bool g_shown_first = false;
bool g_log = false, g_feed = false, g_feed_possible = false;
int g_raw_reports = 0;

std::optional<Feeder> g_feeder;
Clock::time_point g_last_feed_report;
std::uint64_t g_feed_frames = 0, g_feed_ns = 0, g_feed_max_ns = 0;

void Show(const char* what, std::uint64_t light, const Entry& l) {
    std::printf("  %s 0x%llx: at (%.2f, %.2f, %.2f) radius %.2f, colour (%.2f, %.2f, %.2f, %.2f), enabled %u, "
                "casts shadow %u, kind 0x%x, shadow strength %.2f, placed position %u\n",
                what, static_cast<unsigned long long>(light), l.position[0], l.position[1], l.position[2],
                l.position[3], l.diffuse[0], l.diffuse[1], l.diffuse[2], l.diffuse[3], l.enabled, l.casts_shadow,
                l.kind, l.strength, l.placed ? 1u : 0u);
}

void ShowRaw(std::uint64_t i, std::uint64_t light, std::uint64_t vtable, const Entry& l) {
    std::array<std::uint8_t, 3> flags{};
    if (!kGuest.Peek(light + kEnabled, &flags)) {
        return;
    }
    std::printf("  raw light %llu: vtable +0x%llx, kind %u, flags %u %u %u, position (%.2f, %.2f, %.2f, %.2f), "
                "placed %u\n",
                static_cast<unsigned long long>(i), static_cast<unsigned long long>(vtable), l.kind, flags[0],
                flags[1], flags[2], l.position[0], l.position[1], l.position[2], l.position[3], l.placed ? 1u : 0u);
}

struct SampleCounts {
    std::map<std::uint32_t, std::uint64_t> kinds;
    std::uint64_t enabled = 0, shadowed = 0, placed = 0, bad = 0;
};

void Report(std::uint64_t count, const SampleCounts& c, const std::vector<std::pair<std::uint64_t, Entry>>& moved) {
    std::printf("Light list: %llu lights, %llu enabled, %llu cast shadows (+0xb1 with +0x94 > 0), %llu use the "
                "placed position (+0x160), %llu unreadable; kinds",
                static_cast<unsigned long long>(count), static_cast<unsigned long long>(c.enabled),
                static_cast<unsigned long long>(c.shadowed), static_cast<unsigned long long>(c.placed),
                static_cast<unsigned long long>(c.bad));
    for (const auto& [kind, n] : c.kinds) {
        std::printf(" 0x%x:%llu", kind, static_cast<unsigned long long>(n));
    }
    std::printf("; %zu moved in the last second\n", moved.size());
    for (std::size_t i = 0; i < moved.size() && i < kShownMoved; ++i) {
        Show("moved", moved[i].first, moved[i].second);
    }
}

void Sample(bool report) {
    ++g_samples;
    const ListRange range = ReadListRange(kGuest, g_image);
    if (!range.Readable()) {
        ++g_unreadable;
        if (report) {
            std::printf("Light list: not readable (render system 0x%llx, list 0x%llx..0x%llx; %llu of %llu samples)\n",
                        static_cast<unsigned long long>(range.render), static_cast<unsigned long long>(range.begin),
                        static_cast<unsigned long long>(range.end), static_cast<unsigned long long>(g_unreadable),
                        static_cast<unsigned long long>(g_samples));
        }
        return;
    }
    const std::uint64_t count = range.Count();
    std::unordered_map<std::uint64_t, std::array<float, 3>> now;
    now.reserve(count);
    SampleCounts c;
    std::vector<std::pair<std::uint64_t, Entry>> moved;
    for (std::uint64_t i = 0; i < count; ++i) {
        const std::uint64_t light = kGuest.Follow(range.begin + i * kPointerBytes);
        Entry l;
        std::uint64_t vtable = 0;
        if (!ReadEntry(kGuest, g_image, light, l, vtable) || !Vulkan::RtLamps::GameLightEntry(vtable, l.kind)) {
            ++c.bad;
            continue;
        }
        if (report && g_raw_reports < kRawReports && i < kRawLights) {
            ShowRaw(i, light, vtable, l);
        }
        ++c.kinds[l.kind];
        c.enabled += l.enabled ? 1 : 0;
        c.shadowed += l.GameShadow() ? 1 : 0;
        c.placed += l.placed ? 1 : 0;
        now[light] = {l.position[0], l.position[1], l.position[2]};
        if (const auto it = g_previous.find(light); it != g_previous.end()) {
            const float dx = l.position[0] - it->second[0], dy = l.position[1] - it->second[1],
                        dz = l.position[2] - it->second[2];
            if (std::sqrt(dx * dx + dy * dy + dz * dz) > kMovedMetres) {
                moved.emplace_back(light, l);
            }
        }
        if (!g_shown_first && i < kShownFirst) {
            Show("light", light, l);
        }
    }
    g_shown_first = g_shown_first || count > 0;
    g_raw_reports += report && count ? 1 : 0;
    g_previous = std::move(now);
    if (report) {
        Report(count, c, moved);
    }
}

void Feed(Clock::time_point now) {
    const auto start = Clock::now();
    if (!g_feeder->Feed(Vulkan::RtLamps::SharedCameraHint().Load())) {
        return;
    }
    const auto stamp = std::uint64_t(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count());
    Vulkan::RtLamps::SharedFeed().Publish(g_feeder->Published(), stamp);
    const auto spent = std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
    ++g_feed_frames;
    g_feed_ns += spent;
    g_feed_max_ns = std::max(g_feed_max_ns, spent);
    if (now - g_last_feed_report < kFeedReport) {
        return;
    }
    g_last_feed_report = now;
    std::printf("Game lights for ray traced lamps: %zu published of %zu in the list (%zu usable, %s), %zu of them "
                "without a shadow in the game, %.1f lights read a frame, %.3f ms a frame (max %.3f), %zu moving, %llu "
                "list changes, %llu frames unreadable\n",
                g_feeder->Published().size(), g_feeder->Listed(), g_feeder->Usable(),
                g_feeder->NearestOn() ? "the nearest to the camera" : "in list order",
                g_feeder->PublishedWithoutShadow(),
                g_feed_frames ? double(g_feeder->Reads()) / double(g_feed_frames) : 0.0,
                g_feed_frames ? double(g_feed_ns) / double(g_feed_frames) / 1e6 : 0.0, double(g_feed_max_ns) / 1e6,
                g_feeder->Movers(), static_cast<unsigned long long>(g_feeder->Rebuilds()),
                static_cast<unsigned long long>(g_feeder->Unreadable()));
    g_feed_frames = g_feed_ns = g_feed_max_ns = 0;
    g_feeder->ResetCounts();
}
}

void Install(std::uint8_t* image) {
    g_log = Lantern::Switches::Get().rt_light_list_log;
    g_image = reinterpret_cast<std::uint64_t>(image);
    g_feeder.emplace(kGuest, g_image);
    g_last_sample = g_last_report = g_last_feed_report = Clock::now();
    if (!g_log) {
        return;
    }
    std::printf("Light list log: on (LANTERN_RT_LIGHT_LIST_LOG=1), the game's light list every 5 s and the lights "
                "that moved in the last second\n");
}

void Tick() {
    if (!g_image) {
        return;
    }
    const auto now = Clock::now();
    const auto& settings = BbSettings::Get();
    g_feed_possible = settings.ray_unavailable.load(std::memory_order_relaxed) == BbSettings::RayAvailable &&
                      Vulkan::RtLive::SceneWanted(
                          settings.effects[BbSettings::EffectRayTracing].load(std::memory_order_relaxed),
                          settings.effects[BbSettings::EffectPathTracing].load(std::memory_order_relaxed),
                          settings.path_tracing_blocked);
    const bool by_switch = settings.rt_game_lights.load(std::memory_order_relaxed);
    const bool feed = g_feed_possible &&
                      Vulkan::PathTrace::GameLights(
                          by_switch, settings.effects[BbSettings::EffectPathTracing].load(std::memory_order_relaxed),
                          settings.path_tracing_blocked);
    if (feed != g_feed) {
        g_feed = feed;
        g_feeder->Invalidate();
        std::printf("Game lights for ray traced lamps: %s\n",
                    !feed ? "off" : by_switch ? "on (LANTERN_RT_GAME_LIGHTS=1)" : "on (path tracing)");
    }
    if (g_feed) {
        Feed(now);
    }
    if (!g_log || now - g_last_sample < kSample) {
        return;
    }
    g_last_sample = now;
    const bool report = now - g_last_report >= kReport;
    if (report) {
        g_last_report = now;
    }
    Sample(report);
}
}
