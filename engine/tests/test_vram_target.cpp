// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "gpu/shim/engine/vram_target.h"

namespace {
namespace Tgt = BbEngine::VramTarget;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

int failures = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

constexpr u64 MiB(u64 n) {
    return n << 20;
}

constexpr u64 kBudget = MiB(7372);

void TestSetting() {
    Expect(Tgt::ParseSetting(nullptr).mode == Tgt::Mode::Auto, "no setting: auto");
    Expect(Tgt::ParseSetting("auto").mode == Tgt::Mode::Auto, "auto: auto");
    const auto off = Tgt::ParseSetting("0");
    Expect(off.mode == Tgt::Mode::Off, "0 turns the target off");
    Expect(Tgt::Resolve(off, MiB(2000), kBudget) == 0, "off: no target, the old behaviour");
    const auto fixed = Tgt::ParseSetting("2048");
    Expect(fixed.mode == Tgt::Mode::Fixed && fixed.bytes == MiB(2048), "a number is the target in MiB");
    Expect(Tgt::Resolve(fixed, MiB(3000), kBudget) == MiB(2048), "a fixed target ignores the working set");
}

void TestAutoTarget() {
    const auto limits = Tgt::AutoLimits(kBudget);
    Expect(limits.cap == kBudget / 100 * Tgt::kCapPercent, "the cap is half the driver budget");
    Expect(limits.floor == Tgt::kFloor, "the floor on an 8 GB card");
    Expect(Tgt::AutoTarget(MiB(2000), kBudget) == MiB(2000) + Tgt::kMinMargin, "target = working set + margin");
    Expect(Tgt::AutoTarget(MiB(3200), kBudget) == MiB(3200) + MiB(3200) / Tgt::kMarginDivisor ||
               Tgt::AutoTarget(MiB(3200), kBudget) == limits.cap,
           "a larger working set gets an eighth as margin, up to the cap");
    Expect(Tgt::AutoTarget(MiB(100), kBudget) == Tgt::kFloor, "a small working set still keeps the floor");
    Expect(Tgt::AutoTarget(MiB(6000), kBudget) == limits.cap, "the target never passes the cap");
    const u64 small = MiB(2048);
    Expect(Tgt::AutoTarget(MiB(100), small) <= small / 2, "on a 2 GB card the floor stays under the cap");
    Expect(Tgt::AutoTarget(MiB(100), 0) == 0, "no budget known: no target");
    const u64 on_his_card = Tgt::AutoTarget(MiB(2500), kBudget);
    Expect(on_his_card >= MiB(2700) && on_his_card <= MiB(3100), "an area of 2.5 GB holds near 3 GB on an 8 GB card");
}

void TestWindow() {
    Tgt::Window window;
    window.Note(1000, MiB(2400));
    window.Note(1001, MiB(600));
    Expect(window.Max(1001) == MiB(2400), "a dip (a loading screen) does not lower the target at once");
    Expect(window.Max(1059) == MiB(2400), "the largest working set of the last 60 s counts");
    window.Note(1061, MiB(900));
    Expect(window.Max(1061) == MiB(900), "after 60 s the old area no longer counts");
}

void TestRules() {
    Expect(!Tgt::Over(MiB(2000), MiB(3000)), "under the target nothing is released for it");
    Expect(!Tgt::Over(MiB(9000), 0), "no target: never over");
    Expect(Tgt::Over(MiB(3000), MiB(3000)), "at the target: over");
    Expect(!Tgt::MayRelease(MiB(4000), MiB(3000), Tgt::kWindowSeconds - 1), "data used in the last 60 s stays");
    Expect(Tgt::MayRelease(MiB(4000), MiB(3000), Tgt::kWindowSeconds), "data unused for 60 s goes at the target");
    Expect(!Tgt::MayRelease(MiB(2000), MiB(3000), 600), "under the target even old data stays");
    Expect(Tgt::PromoteRoom(MiB(3000), MiB(3000)) == 0, "no promotions at the target");
    Expect(Tgt::PromoteRoom(MiB(2000), MiB(3000)) == MiB(1000) - Tgt::kMinMargin,
           "promotions only up to the target less its margin");
    const u64 target = Tgt::AutoTarget(MiB(3000), kBudget);
    Expect(Tgt::PromoteRoom(MiB(3000), target) == 0,
           "promotions never grow the working set the target is made from");
    Expect(Tgt::PromoteRoom(MiB(9000), 0) == ~u64(0), "no target: promotions as before");
    Expect(Tgt::PromoteLimit(false, MiB(4400), MiB(3600)) == ~u64(0), "data the GPU binds gets VRAM copies over the target");
    Expect(Tgt::PromoteLimit(true, MiB(4400), MiB(3600)) == 0, "LANTERN_PROMOTE_UNDER_TARGET=1: promotions stop at the target as before");
    Expect(Tgt::PromoteLimit(true, MiB(2000), MiB(3000)) == Tgt::PromoteRoom(MiB(2000), MiB(3000)), "the old limit is the target less its margin");
    Tgt::WritebackRate rate;
    bool third = true;
    for (u32 i = 0; i < Tgt::kWritebacksPerSecond; ++i) third = rate.Take(50) && third;
    Expect(third && !rate.Take(50), "GPU-written images: at most two write-backs a second");
    Expect(rate.Take(51), "the next second allows more");
}

struct Item {
    u32 area = 0;
    u32 period = 1;
    bool gpu_written = false;
    bool promotion = false;
    bool resident = false;
    u32 last_use = 0;
    u32 released_at = 0;
    bool ever_released = false;
};

struct Run {
    u64 worst_over_steady = 0;
    u64 worst_used_steady = 0;
    u64 end_used_sum = 0;
    u64 lowest_target = ~u64(0);
    u64 highest_target = 0;
    u64 released = 0;
    u64 back_within_30 = 0;
    u64 uploads = 0;
    u64 current_reuploads = 0;
    u32 writebacks_most_in_a_second = 0;
};

constexpr u64 kItem = MiB(32);
constexpr u64 kBase = MiB(600);
constexpr u32 kAreas = 20;
constexpr u32 kDwell = 240;

Run RunAreas(Tgt::Setting setting) {
    static constexpr u64 kSizes[kAreas] = {1400, 2100, 2600, 1800, 2300, 1500, 2700, 2000, 1600, 2400,
                                           1900, 2500, 1700, 2200, 2650, 1450, 2050, 2350, 1750, 2550};
    std::vector<Item> items;
    for (u32 a = 0; a < kAreas; ++a) {
        const u64 count = MiB(kSizes[a]) / kItem;
        for (u64 j = 0; j < count; ++j) {
            Item item;
            item.area = a;
            item.period = 1 + u32((j * 7 + a) % 20);
            item.gpu_written = j % 4 == 0;
            items.push_back(item);
        }
        for (u64 j = 0; j < MiB(384) / kItem; ++j) {
            Item item;
            item.area = a;
            item.period = 10;
            item.promotion = true;
            items.push_back(item);
        }
    }
    Run run;
    Tgt::Window window;
    Tgt::WritebackRate rate;
    u64 used = kBase;
    for (u32 t = 1; t <= kAreas * kDwell; ++t) {
        const u32 area = (t - 1) / kDwell;
        const u32 into = (t - 1) % kDwell;
        const bool revisit = area >= 4 && into >= 40 && into < 50;
        u64 promote_room = std::min(MiB(128), Tgt::PromoteRoom(used, BbEngine::VramTarget::Resolve(setting, window.Max(t), kBudget)));
        for (Item& item : items) {
            const bool current = item.area == area;
            const bool old_visit = revisit && item.area == area - 3 && !item.promotion && item.period % 3 == 0;
            if (!current && !old_visit) continue;
            if (t % item.period != 0 && !(old_visit && into == 40)) continue;
            if (!item.resident) {
                if (item.promotion) {
                    if (promote_room < kItem) continue;
                    promote_room -= kItem;
                }
                item.resident = true;
                used += kItem;
                ++run.uploads;
                if (item.ever_released && t - item.released_at < 30) ++run.back_within_30;
                if (current && item.ever_released && item.released_at > area * kDwell) ++run.current_reuploads;
            }
            item.last_use = t;
        }
        u64 idle = 0;
        for (const Item& item : items) {
            if (item.resident && t - item.last_use >= Tgt::kWindowSeconds) idle += kItem;
        }
        window.Note(t, Tgt::WorkingSet(used, idle));
        const u64 target = Tgt::Resolve(setting, window.Max(t), kBudget);
        if (target != 0) {
            run.lowest_target = std::min(run.lowest_target, target);
            run.highest_target = std::max(run.highest_target, target);
        }
        u64 plain_room = MiB(64);
        u32 writebacks = 0;
        for (Item& item : items) {
            if (!item.resident || !Tgt::MayRelease(used, target, t - item.last_use)) continue;
            if (item.gpu_written) {
                if (!rate.Take(t)) continue;
                ++writebacks;
            } else {
                if (plain_room < kItem) continue;
                plain_room -= kItem;
            }
            item.resident = false;
            item.ever_released = true;
            item.released_at = t;
            used -= kItem;
            ++run.released;
        }
        run.writebacks_most_in_a_second = std::max(run.writebacks_most_in_a_second, writebacks);
        if (into >= kDwell - 60 && target != 0) {
            run.worst_used_steady = std::max(run.worst_used_steady, used);
            if (used > target) run.worst_over_steady = std::max(run.worst_over_steady, used - target);
        }
        if (into >= kDwell - 60 && target == 0) run.worst_used_steady = std::max(run.worst_used_steady, used);
        if (into == kDwell - 1) run.end_used_sum += used;
    }
    return run;
}

void TestTwentyAreas() {
    const Run run = RunAreas({});
    Expect(run.worst_over_steady <= Tgt::kMinMargin, "over 20 areas the total stays within the target + margin");
    Expect(run.end_used_sum / kAreas <= MiB(3100), "on an 8 GB card the total sits near 3 GB");
    Expect(run.worst_used_steady <= kBudget / 100 * Tgt::kCapPercent, "and never stays past the cap, far from 5 GB");
    Expect(run.lowest_target >= Tgt::kFloor, "the target never goes under the floor");
    Expect(run.highest_target <= kBudget / 100 * Tgt::kCapPercent, "the target never passes the cap");
    Expect(run.released > 0, "leaving an area releases its data");
    Expect(run.back_within_30 * 100 <= run.released, "data released for the target rarely comes back within 30 s");
    Expect(run.writebacks_most_in_a_second <= Tgt::kWritebacksPerSecond, "write-backs stay at two a second");
    const Run old = RunAreas(Tgt::ParseSetting("0"));
    Expect(old.released == 0 && old.worst_used_steady > MiB(5000), "LANTERN_VRAM_TARGET_MB=0 keeps the old growth");
    Expect(run.current_reuploads == 0, "nothing the current area uses is released and uploaded again");
}

void TestInPlaceWorkingSet() {
    Tgt::GameData data;
    data.allocated = MiB(768);
    data.active = MiB(74);
    const u64 used = MiB(4140), image_idle = MiB(136);
    const u64 ws = Tgt::WorkingSetInPlace(used, image_idle, data);
    Expect(ws == MiB(4140 - 768 - 136 + 74), "the game's data counts only its copies in use, not the chunks' free room");
    Expect(ws + MiB(600) < Tgt::WorkingSet(used, image_idle), "the 655 MiB nobody uses no longer lifts the target");
    data.active = MiB(700);
    data.limit = MiB(512);
    Expect(Tgt::WorkingSetInPlace(used, image_idle, data) == MiB(4140 - 768 - 136 + 512),
           "with the arena's rule the copies in use count up to its budget, the rest is read in place");
    data.active = MiB(900);
    data.limit = ~u64(0);
    Expect(Tgt::WorkingSetInPlace(used, image_idle, data) == MiB(4140 - 136),
           "copies in use never count past the chunks they live in");
    Tgt::GameData none;
    Expect(Tgt::WorkingSetInPlace(MiB(100), MiB(300), none) == 0, "idle images over the total give no wrap");
}

int RunSuite() {
    failures = 0;
    TestSetting();
    TestAutoTarget();
    TestWindow();
    TestRules();
    TestTwentyAreas();
    TestInPlaceWorkingSet();
    return failures;
}
}

int main() {
#ifdef LANTERN_VRAM_TARGET_MUTANTS
    int survivors = 0;
    for (int m = 0; m < int(Tgt::Mutant::kCount); ++m) {
        Tgt::selected_mutant = static_cast<Tgt::Mutant>(m);
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("vram target mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("vram target mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("vram target mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("vram target mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("vram target: %d failures\n", failures);
        return 1;
    }
    std::printf("vram target: all tests passed\n");
    return 0;
#endif
}
