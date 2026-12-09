// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#include "engine/loading_rules.h"
#include "lantern_switches.h"

#ifdef LANTERN_INACTIVE_SWITCHES_MUTANTS
namespace Lantern::Inactive {
inline int g_mutant = 0;
}
#define LANTERN_INACTIVE_PICK(n, wrong, right) (::Lantern::Inactive::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_INACTIVE_PICK(n, wrong, right) (right)
#endif

namespace Lantern::Inactive {

inline constexpr int kMutants = 17;
inline constexpr std::size_t kLineBytes = 1600;
inline constexpr std::string_view kHead = "Switches inactive this run:";
inline constexpr std::string_view kMore = "Switches inactive (more):";

enum class Need : std::uint8_t {
    RecordFed,
    GxKeys,
    RingConstants,
    Lifter,
    DrawCensus,
    RayTracing,
    RtCutout,
    RtPersistentScene,
    LoadingUnpaced,
    LowLatencyOff,
};

struct Facts {
    bool ray_tracing = false;
    bool low_latency = false;
};

inline constexpr SwitchId kNoSwitch = SwitchId::kCount;

constexpr std::array<SwitchId, 4> Shown(SwitchId a = kNoSwitch, SwitchId b = kNoSwitch, SwitchId c = kNoSwitch,
                                        SwitchId d = kNoSwitch) {
    return {a, b, c, d};
}

inline constexpr SwitchId kRtIndependent[] = {SwitchId::rt_extensions};

struct Rule {
    SwitchId sw;
    Need need;
    std::string_view reason;
    std::array<SwitchId, 4> now{kNoSwitch, kNoSwitch, kNoSwitch, kNoSwitch};
};

inline constexpr std::string_view kRecordFedReason =
    "needs the record-fed GX path: LANTERN_GX_RECORDS=3, or 1 with LANTERN_GX_NATIVE=1 (2 compares and keeps the old fill)";
inline constexpr std::string_view kGxKeysReason =
    "needs GX versions: LANTERN_GX_RECORDS 2 or 3, or 1 with LANTERN_GX_NATIVE=1 or LANTERN_GX_WHOLE 1 or 2, and LANTERN_GX_BINDS not 0";
inline constexpr std::string_view kLifterReason =
    "needs LANTERN_LIFTER_CONTAINER spelled exactly 1 and LANTERN_LIFTER spelled exactly 1 or compare (any other spelling, 2 included, turns the lifter off)";
inline constexpr std::string_view kRayTracingReason = "ray tracing off at start";

inline constexpr Rule kRules[] = {
    {SwitchId::gx_fill_runs, Need::RecordFed, kRecordFedReason, Shown(SwitchId::gx_records, SwitchId::gx_native)},
    {SwitchId::const_skip, Need::RingConstants, "it serves the ring constants path: needs LANTERN_RING_CONSTANTS=1",
     Shown(SwitchId::ring_constants)},
    {SwitchId::const_skip, Need::GxKeys, kGxKeysReason, Shown(SwitchId::gx_records, SwitchId::gx_native, SwitchId::gx_whole, SwitchId::gx_binds)},
    {SwitchId::range_by_object, Need::GxKeys, kGxKeysReason, Shown(SwitchId::gx_records, SwitchId::gx_native, SwitchId::gx_whole, SwitchId::gx_binds)},
    {SwitchId::lifter_container, Need::Lifter, kLifterReason, Shown(SwitchId::lifter)},
    {SwitchId::gx_compute_lift, Need::Lifter, kLifterReason, Shown(SwitchId::lifter_container, SwitchId::lifter)},
    {SwitchId::container_lean_flat, Need::Lifter, kLifterReason, Shown(SwitchId::lifter_container, SwitchId::lifter)},
    {SwitchId::decode_skip, Need::DrawCensus, "judged only in the draw census: needs BB_FRAME_STATS=1 and BB_DRAW_DIAG=1",
     Shown(SwitchId::frame_stats, SwitchId::draw_diag)},
    {SwitchId::loading_unpaced, Need::LoadingUnpaced, "LANTERN_LOADING_PACE_MS paces loading screens instead",
     Shown(SwitchId::lantern_loading_pace_ms)},
    {SwitchId::loading_present_limit, Need::LowLatencyOff, "while low latency is on (on at start)"},
    {SwitchId::lantern_rt_lamps_exact, Need::RayTracing, kRayTracingReason},
    {SwitchId::lantern_rt_lamp_reuse, Need::RayTracing, kRayTracingReason},
    {SwitchId::lantern_rt_scene_mb, Need::RayTracing, kRayTracingReason},
    {SwitchId::lantern_rt_shadow_rays, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_camera_map, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_new_budget, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_pool, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_evict_hold, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_area_release, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_persistent_scene, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_keep_previous, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_rigid, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_cutout, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_cutout_lamps, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_cutout_classify, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_light_list_log, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_game_lights, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_light_shadows, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_list_every_tile, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_bounce_motion, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_path_direct, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_path_sun, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_path_bounce_lights, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_path_soft_lamps, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_path_samples, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_path_quality, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_path_replace, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_setup_worker, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_free_off_thread, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_index_vram, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_boxes_vram, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_memory_fit, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_reflections, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_reflections_sun, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_reflections_log, Need::RayTracing, kRayTracingReason},
    {SwitchId::rt_cutout_lamps, Need::RtCutout, "needs LANTERN_RT_CUTOUT=1", Shown(SwitchId::rt_cutout)},
    {SwitchId::rt_boxes_vram, Need::RtPersistentScene, "needs LANTERN_RT_PERSISTENT_SCENE=1",
     Shown(SwitchId::rt_persistent_scene)},
};

constexpr bool RecordFed(const Switches& s) {
    const long records = s.Number(SwitchId::gx_records);
    if (LANTERN_INACTIVE_PICK(1, records >= 2, false)) return true;
    return records == 3 || (records == 1 && LANTERN_INACTIVE_PICK(2, true, s.Number(SwitchId::gx_native) == 1));
}

constexpr bool GxKeys(const Switches& s) {
    const long records = s.Number(SwitchId::gx_records);
    const bool whole = records >= 1 && records <= 3 && LANTERN_INACTIVE_PICK(15, false, s.Number(SwitchId::gx_whole) != 0);
    const bool wanted = LANTERN_INACTIVE_PICK(4, false, records == 2) || RecordFed(s) || whole;
    return wanted && LANTERN_INACTIVE_PICK(3, true, s.Number(SwitchId::gx_binds) != 0);
}

inline bool Spelled(const Switches& s, SwitchId id, std::string_view text) {
    const char* raw = s.Text(id);
    return raw && std::string_view(raw) == text;
}

inline bool LifterRuns(const Switches& s) {
    if (LANTERN_INACTIVE_PICK(16, true, false)) return s.Number(SwitchId::lifter) != 0;
    return Spelled(s, SwitchId::lifter, "1") || Spelled(s, SwitchId::lifter, "compare");
}

inline bool Met(Need need, const Switches& s, const Facts& facts) {
    switch (need) {
    case Need::RecordFed:
        return RecordFed(s);
    case Need::GxKeys:
        return GxKeys(s);
    case Need::RingConstants:
        return LANTERN_INACTIVE_PICK(5, s.Number(SwitchId::ring_constants) != 0, s.Number(SwitchId::ring_constants) == 1);
    case Need::Lifter:
        return LANTERN_INACTIVE_PICK(6, true, LifterRuns(s)) &&
               LANTERN_INACTIVE_PICK(17, true, Spelled(s, SwitchId::lifter_container, "1"));
    case Need::DrawCensus:
        return s.Number(SwitchId::frame_stats) != 0 && LANTERN_INACTIVE_PICK(7, true, s.Number(SwitchId::draw_diag) != 0);
    case Need::RayTracing:
        return LANTERN_INACTIVE_PICK(8, !facts.ray_tracing, facts.ray_tracing);
    case Need::RtCutout:
        return LANTERN_INACTIVE_PICK(9, true, s.Number(SwitchId::rt_cutout) != 0);
    case Need::RtPersistentScene:
        return LANTERN_INACTIVE_PICK(10, true, s.Number(SwitchId::rt_persistent_scene) != 0);
    case Need::LoadingUnpaced:
        return LANTERN_INACTIVE_PICK(11, true,
                                     BbEngine::LoadingRules::Target(true, s.Number(SwitchId::lantern_loading_pace_ms)) == 0.0f);
    case Need::LowLatencyOff:
        return LANTERN_INACTIVE_PICK(12, facts.low_latency, !facts.low_latency);
    }
    return true;
}

inline bool SetOn(const Switches& s, SwitchId id) {
    if (!s.IsSet(id)) return false;
    if (Row(id).kind == SwitchKind::Text) {
        const char* text = s.Text(id);
        return text && *text;
    }
    return LANTERN_INACTIVE_PICK(13, true, s.Number(id) != 0);
}

inline const Rule* FirstUnmet(SwitchId id, const Switches& s, const Facts& facts) {
    const Rule* found = nullptr;
    for (const Rule& rule : kRules) {
        if (rule.sw != id || Met(rule.need, s, facts)) continue;
        found = &rule;
        if (LANTERN_INACTIVE_PICK(14, false, true)) break;
    }
    return found;
}

struct Writer {
    char* out;
    std::size_t size;
    std::size_t used = 0;
    std::size_t line_start = 0;

    void Put(std::string_view text) {
        if (size == 0) return;
        const std::size_t room = size - 1 - used;
        const std::size_t n = text.size() < room ? text.size() : room;
        std::memcpy(out + used, text.data(), n);
        used += n;
        out[used] = 0;
    }
};

inline std::size_t FormatItem(char* out, std::size_t size, const Switches& s, SwitchId id, const Rule& rule) {
    Writer w{out, size};
    if (size) out[0] = 0;
    char value[96];
    w.Put(Row(id).name);
    w.Put("=");
    w.Put(std::string_view(value, FormatSwitchValue(value, sizeof value, s, id)));
    w.Put(" inactive: ");
    w.Put(rule.reason);
    bool first = true;
    for (SwitchId now : rule.now) {
        if (now == kNoSwitch) continue;
        w.Put(first ? " (now " : " ");
        first = false;
        w.Put(Row(now).name);
        w.Put("=");
        w.Put(std::string_view(value, FormatSwitchValue(value, sizeof value, s, now)));
    }
    if (!first) w.Put(")");
    return w.used;
}

inline std::size_t Format(char* out, std::size_t size, const Switches& s, const Facts& facts, std::size_t* count = nullptr) {
    Writer w{out, size};
    if (size) out[0] = 0;
    w.Put(kHead);
    std::size_t listed = 0;
    for (std::size_t i = 0; i < kSwitchCount; ++i) {
        const SwitchId id = SwitchId(i);
        if (!SetOn(s, id)) continue;
        const Rule* rule = FirstUnmet(id, s, facts);
        if (!rule) continue;
        char item[1024];
        const std::size_t n = FormatItem(item, sizeof item, s, id, *rule);
        if (listed && (w.used - w.line_start) + 2 + n > kLineBytes) {
            w.Put("\n");
            w.line_start = w.used;
            w.Put(kMore);
            w.Put(" ");
        } else {
            w.Put(listed ? "; " : " ");
        }
        w.Put(std::string_view(item, n));
        ++listed;
    }
    if (!listed) w.Put(" none");
    if (count) *count = listed;
    return w.used;
}

inline void PrintAtStart(const Facts& facts) {
    static char text[8192];
    std::string_view lines(text, Format(text, sizeof text, Switches::Get(), facts));
    while (!lines.empty()) {
        const std::size_t end = lines.find('\n');
        LogScrubbed(LogChannel::Always, lines.substr(0, end));
        lines.remove_prefix(end == std::string_view::npos ? lines.size() : end + 1);
    }
}

}
