// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <cstdio>
#include <vector>

#include "gpu/shim/engine/gc_marks.h"
#include "gpu/shim/engine/vram_release.h"

namespace {
namespace Rel = BbEngine::VramRelease;
namespace Marks = BbEngine::GcMarks;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

int failures = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

struct Texture {
    u64 key = 0;
    u32 area = 0;
    u32 period = 1;
    u64 mib = 0;
    bool resident = false;
    u32 last_use = 0;
};

struct DataBlock {
    u32 area = 0;
    bool in_vram = false;
    u32 last_use = 0;
    bool candidate = false;
    u32 since = 0;
};

struct Script {
    u32 areas = 20;
    u32 area_seconds = 90;
    u32 textures_per_area = 100;
    u64 texture_mib = 10;
    u32 data_per_area = 550;
    u64 other_mib = 2900;
    u64 budget_before = 7180;
    u64 budget_after = 6289;
    u32 drop_area = 10;
};

struct Outcome {
    std::vector<u64> total_after_area;
    std::vector<u64> data_after_area;
    u64 thrashes = 0;
    u64 max_total_after_drop = 0;
    u64 critical_after_drop = 0;
    u64 pressure_after_drop = 0;
    u64 promotions_under_pressure = 0;
    u64 most_promoted_in_a_second = 0;
    u64 idle_evictions = 0;
    u64 tight_entries = 0;
};

constexpr u64 kMiB = u64(1) << 20;
constexpr u32 kIdleEvictSeconds = 20;

int Level(u64 total, u64 budget) {
    return total * 100 >= budget * 90 ? 2 : total * 100 >= budget * 85 ? 1 : 0;
}

Rel::ImageShape Shape(u64 address, u64 size, u32 format) {
    return {address, size, format, 1024, 1024, 1, 13, 11, 1};
}

Outcome Run(const Script& s) {
    Outcome out;
    std::vector<Texture> textures;
    std::vector<DataBlock> data;
    for (u32 a = 0; a < s.areas; ++a) {
        for (u32 i = 0; i < s.textures_per_area; ++i) {
            textures.push_back(
                {Rel::ImageKey(Shape(0x100000000ull + (u64(a) << 24) + (u64(i) << 12), s.texture_mib << 20, 7)), a,
                 1 + i % 5, s.texture_mib, false, 0});
        }
        for (u32 i = 0; i < s.data_per_area; ++i) data.push_back({a, false, 0, false, 0});
    }
    Rel::ThrashGuard guard;
    Rel::PromoteRate rate;
    const Marks::Marks start = Marks::StartMarks(Marks::s64(s.budget_before * kMiB));
    Marks::Marks current = start;
    bool latched = false;
    u32 image_pressure_second = 0;
    int level = 0;
    int shared_before = 0;
    u32 now = 1;
    for (u32 area = 0; area < s.areas; ++area) {
        const u64 budget = area >= s.drop_area ? s.budget_after : s.budget_before;
        for (u32 t = 0; t < s.area_seconds; ++t, ++now) {
            for (Texture& tex : textures) {
                if (tex.area != area || now % tex.period != 0) continue;
                if (!tex.resident) {
                    guard.Uploaded(tex.key, now);
                    tex.resident = true;
                }
                tex.last_use = now;
            }
            const int shared = Rel::SharedLevel(level, now, image_pressure_second);
            if (shared >= 1 && shared_before == 0) ++out.tight_entries;
            shared_before = shared;
            for (DataBlock& block : data) {
                if (block.area != area) continue;
                block.last_use = now;
                if (!block.in_vram && !block.candidate) {
                    block.candidate = true;
                    block.since = now;
                }
            }
            for (DataBlock& block : data) {
                if (block.candidate && Rel::PromoteStale(block.since, now)) block.candidate = false;
            }
            if (Rel::PromoteNow(shared)) {
                const u64 room = rate.Room(now);
                u64 moved = 0;
                for (DataBlock& block : data) {
                    if (!block.candidate) continue;
                    if (moved + kMiB > room) break;
                    block.candidate = false;
                    block.in_vram = true;
                    moved += kMiB;
                    if (shared >= 1) ++out.promotions_under_pressure;
                }
                rate.Spend(moved);
                out.most_promoted_in_a_second = std::max(out.most_promoted_in_a_second, moved / kMiB);
            }
            u64 used = s.other_mib;
            u64 image_mib = 0;
            for (const Texture& tex : textures) image_mib += tex.resident ? tex.mib : 0;
            for (const DataBlock& block : data) used += block.in_vram ? 1 : 0;
            used += image_mib;
            Marks::Inputs inputs;
            inputs.start = start;
            inputs.current = current;
            inputs.start_budget = s.budget_before * kMiB;
            inputs.used = used * kMiB;
            inputs.image_bytes = image_mib * kMiB;
            inputs.percent = 80;
            inputs.new_second = true;
            const auto derived = Marks::Derive(inputs, [&] { return budget * kMiB; });
            current = derived.marks;
            const u64 pressure_mark = current.pressure / kMiB;
            const u64 critical_mark = current.critical / kMiB;
            bool pressured = Marks::Pressured(latched, used, pressure_mark);
            std::vector<Texture*> order;
            for (Texture& tex : textures) {
                if (tex.resident && tex.last_use != now) order.push_back(&tex);
            }
            std::sort(order.begin(), order.end(),
                      [](const Texture* a, const Texture* b) { return a->last_use < b->last_use; });
            u64 pressure_evictions = 0;
            for (Texture* tex : order) {
                if (!pressured) {
                    if (now - tex->last_use < kIdleEvictSeconds) break;
                    tex->resident = false;
                    used -= tex->mib;
                    ++out.idle_evictions;
                    continue;
                }
                const bool critical = used >= critical_mark;
                if (guard.Keep(tex->key, now, critical)) continue;
                tex->resident = false;
                guard.Evicted(tex->key, now);
                ++pressure_evictions;
                used -= tex->mib;
                pressured = Marks::Pressured(derived.hysteresis, used, pressure_mark);
            }
            latched = Marks::Latch(derived.hysteresis, latched, used, pressure_mark);
            if (pressure_evictions != 0) image_pressure_second = now;
            const int after = Rel::SharedLevel(Level(used, budget), now, image_pressure_second);
            const u32 idle = after >= 1 ? 15 : 180;
            for (DataBlock& block : data) {
                if (block.in_vram && now - block.last_use >= idle) {
                    block.in_vram = false;
                    --used;
                }
            }
            level = Level(used, budget);
            if (now % 30 == 0) guard.Prune(now);
            if (area >= s.drop_area) {
                out.max_total_after_drop = std::max(out.max_total_after_drop, used);
                out.critical_after_drop = critical_mark;
                out.pressure_after_drop = pressure_mark;
            }
        }
        u64 total = s.other_mib, in_vram = 0;
        for (const Texture& tex : textures) total += tex.resident ? tex.mib : 0;
        for (const DataBlock& block : data) in_vram += block.in_vram ? 1 : 0;
        out.total_after_area.push_back(total + in_vram);
        out.data_after_area.push_back(in_vram);
    }
    out.thrashes = guard.Thrashes();
    return out;
}

void TestSharedLevel() {
    Expect(Rel::SharedLevel(0, 1000, 995) == 1, "an image eviction under pressure makes the game's data tight too");
    Expect(Rel::SharedLevel(0, 1010, 1000) == 0, "ten seconds after the last one it has room again");
    Expect(Rel::SharedLevel(2, 1000, 995) == 2, "a fuller level stays");
    Expect(Rel::SharedLevel(0, 1000, 0) == 0, "no image eviction yet: nothing changes");
    Expect(Rel::PromoteNow(0) && !Rel::PromoteNow(1) && !Rel::PromoteNow(2),
           "loaded blocks wait for VRAM copies while it is tight");
}

void TestPromoteHold() {
    Expect(!Rel::PromoteStale(100, 104), "a block waiting four seconds still waits");
    Expect(Rel::PromoteStale(100, 105), "one waiting five seconds is dropped, back at its next use");
    Rel::PromoteRate rate;
    Expect(rate.Room(50) == Rel::kPromoteBytesPerSecond, "a new second starts with the whole rate");
    rate.Spend(100 * kMiB);
    Expect(rate.Room(50) == Rel::kPromoteBytesPerSecond - 100 * kMiB, "copies made this second count");
    rate.Spend(100 * kMiB);
    Expect(rate.Room(50) == 0, "past the rate nothing more this second");
    Expect(rate.Room(51) == Rel::kPromoteBytesPerSecond, "the next second has the rate again");
}

void TestThrashGuard() {
    Rel::ThrashGuard guard;
    const u64 key = Rel::ImageKey(Shape(0x200000000ull, 4 << 20, 3));
    Expect(!guard.Uploaded(key, 100), "a first upload is no thrash");
    guard.Evicted(key, 100);
    Expect(guard.Uploaded(key, 110), "evicted and uploaded again within 30 s is a thrash");
    Expect(guard.Keep(key, 200, false), "a thrashed image is kept for two minutes");
    Expect(!guard.Keep(key, 230, false), "and then may go again");
    Expect(!guard.Keep(key, 200, true), "critical VRAM still frees it");
    const u64 other = Rel::ImageKey(Shape(0x300000000ull, 4 << 20, 3));
    guard.Evicted(other, 100);
    Expect(!guard.Uploaded(other, 140) && !guard.Keep(other, 141, false),
           "back after 30 s is an area revisit, not a thrash");
    Expect(Rel::ImageKey(Shape(0x200000000ull, 4 << 20, 3)) != Rel::ImageKey(Shape(0x200000000ull, 4 << 20, 4)),
           "another format is another image");
    Rel::ImageShape wide = Shape(0x200000000ull, 4 << 20, 3);
    wide.width = 2048;
    wide.height = 512;
    Rel::ImageShape tiled = Shape(0x200000000ull, 4 << 20, 3);
    tiled.tile_mode = 8;
    Rel::ImageShape mips = Shape(0x200000000ull, 4 << 20, 3);
    mips.levels = 1;
    Rel::ImageShape layers = Shape(0x200000000ull, 4 << 20, 3);
    layers.layers = 6;
    Expect(Rel::ImageKey(wide) != key && Rel::ImageKey(tiled) != key && Rel::ImageKey(mips) != key &&
               Rel::ImageKey(layers) != key,
           "other dimensions, tiling, mips or layers over the same memory are another image");
    guard.Evicted(Rel::ImageKey(wide), 500);
    Expect(!guard.Uploaded(key, 501), "an image of another shape over evicted memory is no thrash");
    guard.Evicted(key, 300);
    guard.Prune(400);
    Expect(!guard.Uploaded(key, 401), "pruned evictions are forgotten");
}

void TestAreaScript() {
    const Script script;
    const Outcome out = Run(script);
    const u64 settled = out.total_after_area[2];
    Expect(*std::max_element(out.total_after_area.begin(), out.total_after_area.end()) <= settled + 100,
           "over twenty area changes VRAM does not grow past where it was after three");
    Expect(out.total_after_area.back() <= settled + 100, "after twenty areas VRAM is where it was after three");
    Expect(out.data_after_area.back() <= 3 * script.data_per_area, "the game's data holds at most three areas");
    Expect(out.max_total_after_drop < out.critical_after_drop, "a smaller budget never reaches the critical mark");
    Expect(out.promotions_under_pressure == 0, "no new copies of the game's data while VRAM is tight");
    Expect(out.most_promoted_in_a_second <= (Rel::kPromoteBytesPerSecond >> 20),
           "when VRAM has room again the held blocks come at the rate, not as one burst");
    Expect(out.thrashes <= script.textures_per_area / 4,
           "with the game's data cut too, textures in use are not evicted and uploaded again");
    std::printf("vram release script: totals");
    for (const u64 total : out.total_after_area) std::printf(" %llu", (unsigned long long)total);
    std::printf(" MiB; data at the end %llu MiB; %llu thrashes; peak after the drop %llu (pressure %llu, critical %llu); "
                "%llu MiB a second at most; tight %llu times; %llu idle evictions\n",
                (unsigned long long)out.data_after_area.back(), (unsigned long long)out.thrashes,
                (unsigned long long)out.max_total_after_drop, (unsigned long long)out.pressure_after_drop,
                (unsigned long long)out.critical_after_drop, (unsigned long long)out.most_promoted_in_a_second,
                (unsigned long long)out.tight_entries, (unsigned long long)out.idle_evictions);
}

void TestThrashScript() {
    Script tight;
    tight.budget_before = 6000;
    tight.budget_after = 5600;
    const Outcome out = Run(tight);
    const u64 per_area = tight.textures_per_area;
    Expect(out.thrashes <= per_area * tight.areas, "each image thrashes at most once an area: then it is kept");
    Expect(out.max_total_after_drop < out.critical_after_drop, "keeping thrashed images never reaches critical");
    std::printf("vram release thrash script: %llu thrashes over %u areas, peak %llu (pressure %llu, critical %llu), "
                "tight %llu times\n",
                (unsigned long long)out.thrashes, tight.areas, (unsigned long long)out.max_total_after_drop,
                (unsigned long long)out.pressure_after_drop, (unsigned long long)out.critical_after_drop,
                (unsigned long long)out.tight_entries);
}

int RunSuite() {
    failures = 0;
    TestSharedLevel();
    TestPromoteHold();
    TestThrashGuard();
    TestAreaScript();
    TestThrashScript();
    return failures;
}
}

int main() {
#ifdef LANTERN_VRAM_RELEASE_MUTANTS
    int survivors = 0;
    for (int m = 0; m < static_cast<int>(Rel::Mutant::kCount); ++m) {
        Rel::selected_mutant = static_cast<Rel::Mutant>(m);
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("vram release mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m != 0 && !found) {
            std::printf("vram release mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) return 1;
    std::printf("vram release mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("vram release: %d failures\n", failures);
        return 1;
    }
    std::printf("vram release: all tests passed\n");
    return 0;
#endif
}
