// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <cstdio>
#include <string_view>
#include <vector>

#include "gpu/shim/engine/vram_census.h"
#include "gpu/shim/engine/vram_release.h"
#include "gpu/shim/engine/vram_return.h"

namespace {
using BbEngine::VramCensus::Parts;
namespace Ret = BbEngine::VramReturn;

int failures = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

constexpr std::uint64_t MiB(std::uint64_t n) {
    return n << 20;
}

constexpr std::uint64_t kBlock = 64 * 1024;

bool Has(std::string_view text, std::string_view part) {
    return text.find(part) != std::string_view::npos;
}

Parts Card750Ti() {
    Parts p;
    p.used = MiB(1838);
    p.budget = MiB(1744);
    p.images = MiB(494);
    p.cache_images = MiB(400);
    p.ui_images = MiB(60);
    p.game_data = MiB(620);
    p.game_data_unused = MiB(40);
    p.staging = MiB(320);
    p.engine_buffers = MiB(256);
    return p;
}

void TestCensusLine() {
    char line[1024];
    Parts p = Card750Ti();
    p.cache_vulkan = MiB(410);
    p.cache_extra_copies = MiB(12);
    p.freeing = MiB(4);
    BbEngine::VramCensus::Format(line, sizeof line, p);
    const std::string_view text(line);
    Expect(Has(text, "VRAM: 1838 of 1744 MiB used"), "used and budget lead the line");
    Expect(Has(text, "images 494 MiB (texture cache 400, 410 at Vulkan size with 12 of extra sample-count copies; "
                     "UI art 60; waiting to be freed 4; ours and unregistered 20)"),
           "images split into cache at both sizes, UI art, freeing and ours: 494 - 410 - 60 - 4");
    Expect(Has(text, "the game's data 620 MiB (40 unused)"), "the game's data with its unused part");
    Expect(Has(text, "staging 320 MiB"), "staging in VRAM");
    Expect(Has(text, "engine buffers 256 MiB"), "engine buffers");
    Expect(Has(text, "rest 148 MiB"), "rest is used minus the counted parts: 1838 - 494 - 620 - 320 - 256");
    Expect(text.find('\n') == std::string_view::npos, "the caller adds the line end");
}

void TestCensusEdges() {
    Parts p = Card750Ti();
    Expect(BbEngine::VramCensus::OursAndUnregistered(p) == MiB(34),
           "before the first image walk the cache counts at the game's size");
    p.used = MiB(1000);
    Expect(BbEngine::VramCensus::Rest(p) == 0, "parts over the driver's usage leave no rest instead of wrapping");
    p.game_data_unused = MiB(900);
    Expect(BbEngine::VramCensus::GameDataUnused(p) == p.game_data, "unused never exceeds the game's data");
    p.cache_vulkan = MiB(600);
    Expect(BbEngine::VramCensus::OursAndUnregistered(p) == 0, "counted images over the total leave no wrap");
    Parts empty;
    char line[1024];
    BbEngine::VramCensus::Format(line, sizeof line, empty);
    Expect(Has(line, "VRAM: 0 of 0 MiB used"), "a driver without the budget extension prints zeros");
    char tiny[16];
    const int n = BbEngine::VramCensus::Format(tiny, sizeof tiny, Card750Ti());
    Expect(n > int(sizeof tiny) && tiny[sizeof tiny - 1] == '\0', "a short buffer is cut and terminated");
}

void TestCensusRestNamed() {
    Parts p;
    p.used = MiB(4140);
    p.images = MiB(1064);
    p.game_data = MiB(768);
    p.staging = MiB(304);
    p.engine_buffers = MiB(256);
    p.rt = MiB(700);
    p.rt_scratch = MiB(192);
    p.rt_positions = MiB(128);
    p.rt_structures = MiB(370);
    p.rt_images = MiB(10);
    p.rt_pool_held = MiB(384);
    p.rt_pool_used = MiB(240);
    p.upscaler = MiB(150);
    p.presenter = MiB(40);
    p.engine_owned = MiB(256 + 30);
    p.unnamed = MiB(20);
    p.vma_noted = MiB(2600);
    p.vma_allocations = MiB(2700);
    p.vma_blocks = MiB(2900);
    p.swapchain = MiB(32);
    const auto r = BbEngine::VramCensus::SplitRest(p);
    Expect(r.rt == MiB(700) && r.upscaler == MiB(150) && r.presenter == MiB(40), "owners outside the census are named");
    Expect(r.engine_other == MiB(30), "engine buffers past the page table and stream buffer, counted once");
    Expect(r.unnamed == MiB(20), "unnamed buffers");
    Expect(r.unseen == MiB(100), "VMA allocations no owner saw: 2700 - 2600");
    Expect(r.slack == MiB(200), "free room in VMA blocks: 2900 - 2700");
    Expect(r.swapchain == MiB(32), "the swapchain");
    Expect(r.driver == MiB(1748 - 700 - 150 - 40 - 30 - 20 - 100 - 200 - 32), "what is left is the driver's own");
    char line[1024];
    BbEngine::VramCensus::Format(line, sizeof line, p);
    Expect(Has(line, "rest 1748 MiB: ray tracing 700 (scratch 192, positions 128, structures 370 with pool chunks "
                     "of 384 holding 240, images 10), upscaler 150, presenter 40, other engine buffers 30, unnamed "
                     "buffers 20, VMA allocations no owner saw 100, free room in VMA blocks 200, swapchain "
                     "(estimated) 32, the driver's own"),
           "the minute line names the rest");
    Expect(Has(line, "frame generation libraries) 476"), "the driver's part closes the line");
    p.rt_pool_used = MiB(500);
    Expect(BbEngine::VramCensus::RtPoolUsed(p) == MiB(384), "the pool never holds more than its chunks");
    p.rt = MiB(5000);
    const auto big = BbEngine::VramCensus::SplitRest(p);
    Expect(big.rt == MiB(1748) && big.upscaler == 0 && big.driver == 0, "named parts never add up past the rest");
    p.rt = 0;
    p.vma_noted = MiB(3000);
    Expect(BbEngine::VramCensus::SplitRest(p).unseen == 0, "owners over VMA's count leave no wrap");
}

void TestRoomScanRules() {
    const auto play = Ret::PlanRoomScan(0, 180, 60, 1000, 980, false, kBlock);
    Expect(play.due && play.idle_seconds == 180, "with room, blocks unused for the cleanup time go back");
    Expect(play.cap_blocks == MiB(32) / kBlock, "in play at most 32 MiB a scan");
    Expect(play.walk_blocks == 4 * play.cap_blocks, "a scan looks at four times its cap at most");
    Expect(!Ret::PlanRoomScan(0, 180, 60, 1000, 999, false, kBlock).due, "in play one scan every 2 s");
    const auto loading = Ret::PlanRoomScan(0, 180, 60, 1000, 997, true, kBlock);
    Expect(loading.due && loading.cap_blocks == MiB(256) / kBlock, "a loading screen scans every 2 s, 256 MiB each");
    Expect(!Ret::PlanRoomScan(1, 180, 60, 1000, 0, false, kBlock).due, "tight VRAM keeps its own faster rules");
    Expect(!Ret::PlanRoomScan(0, 0, 60, 1000, 0, false, kBlock).due, "BB_VRAM_CLEANUP_SECONDS=0 keeps the copies");
    Expect(!Ret::PlanRoomScan(0, 180, 0, 1000, 0, false, kBlock).due, "BB_VRAM_IDLE_SECONDS=0 keeps the copies");
    Expect(Ret::PlanRoomScan(0, 30, 60, 1000, 0, false, kBlock).idle_seconds == 60,
           "a cleanup time under the idle time waits for the idle time");
    Expect(Ret::IdleFor(1180, 1000, 180) && !Ret::IdleFor(1179, 1000, 180), "idle is at least the threshold");
}

struct Block {
    std::uint32_t last_use = 0;
    bool resident = true;
    bool gpu_written = false;
    bool has_home = true;
    bool in_use = false;
    bool marked = false;
    std::uint32_t marked_use = 0;
    std::uint32_t checks = 0;
};

struct ScanStats {
    std::uint64_t largest_return = 0;
    std::uint64_t largest_walk = 0;
    std::uint64_t in_place = 0;
    std::uint64_t copied_back = 0;
    std::uint64_t evicted = 0;
    std::uint64_t touched_in_use = 0;
};

std::uint64_t RunScans(std::vector<Block>& blocks, std::uint32_t from, std::uint32_t to, bool loading,
                       ScanStats& stats) {
    std::uint32_t last_scan = 0;
    std::uint64_t cursor = 0;
    for (std::uint32_t now = from; now <= to; ++now) {
        for (Block& b : blocks) {
            if (b.in_use) b.last_use = now;
        }
        const auto scan = Ret::PlanRoomScan(0, Ret::kDefaultCleanupSeconds, 60, now, last_scan, loading, kBlock);
        if (!scan.due) continue;
        last_scan = now;
        std::uint64_t queued = 0, walked = 0;
        const std::uint64_t n = blocks.size();
        for (std::uint64_t k = 0; k < n && queued < scan.cap_blocks && walked < scan.walk_blocks; ++k) {
            Block& b = blocks[(cursor + k) % n];
            ++walked;
            if (!b.resident || !Ret::IdleFor(now, b.last_use, scan.idle_seconds)) continue;
            if (Ret::KnownIneligible(b.marked, b.marked_use, b.last_use)) continue;
            ++b.checks;
            const Ret::Fate fate = Ret::RoomFate(b.has_home, b.gpu_written, false);
            if (fate == Ret::Fate::Stay) {
                b.marked = true;
                b.marked_use = b.last_use;
                continue;
            }
            stats.in_place += fate == Ret::Fate::InPlace;
            stats.copied_back += fate == Ret::Fate::CopyBack;
            stats.evicted += fate == Ret::Fate::Evict;
            stats.touched_in_use += b.in_use;
            b.marked = false;
            b.resident = false;
            ++queued;
        }
        cursor = (cursor + walked) % n;
        stats.largest_return = std::max(stats.largest_return, queued);
        stats.largest_walk = std::max(stats.largest_walk, walked);
    }
    std::uint64_t resident = 0;
    for (const Block& b : blocks) resident += b.resident;
    return resident;
}

void TestAreaChange() {
    const std::uint64_t old_area = MiB(1400) / kBlock;
    const std::uint64_t new_area = MiB(300) / kBlock;
    constexpr std::uint64_t kGpuWritten = 64;
    std::vector<Block> blocks(old_area + new_area);
    for (std::uint64_t i = 0; i < old_area; ++i) blocks[i].last_use = 100;
    for (std::uint64_t i = 0; i < kGpuWritten; ++i) {
        blocks[i].gpu_written = true;
        blocks[i].has_home = false;
    }
    for (std::uint64_t i = old_area; i < blocks.size(); ++i) blocks[i].in_use = true;
    ScanStats stats;
    const std::uint64_t resident = RunScans(blocks, 290, 2000, false, stats);
    Expect(resident == new_area + kGpuWritten,
           "after an area change only the new area and GPU-written blocks without an in-place home stay in VRAM");
    Expect(stats.largest_return <= MiB(32) / kBlock, "no scan in play hands back more than 32 MiB");
    Expect(stats.largest_walk <= 4 * (MiB(64) / kBlock), "no scan in play walks more than four times its cap");
    std::uint32_t gpu_checks = 0;
    for (std::uint64_t i = 0; i < kGpuWritten; ++i) gpu_checks += blocks[i].checks;
    Expect(gpu_checks == kGpuWritten, "a GPU-written block is checked once until it is used again");
    blocks[0].gpu_written = false;
    blocks[0].last_use = 2000;
    RunScans(blocks, 2001, 2400, false, stats);
    Expect(!blocks[0].resident, "a block used again is checked again and goes back once it may");
    std::vector<Block> early(old_area);
    for (Block& b : early) b.last_use = 100;
    ScanStats early_stats;
    const std::uint64_t kept_early = RunScans(early, 150, 159, false, early_stats);
    Expect(kept_early == old_area, "nothing goes back before it was unused for the cleanup time");
    std::vector<Block> loading(old_area);
    for (Block& b : loading) b.last_use = 100;
    ScanStats loading_stats;
    const std::uint64_t kept_loading = RunScans(loading, 290, 300, true, loading_stats);
    std::vector<Block> play(old_area);
    for (Block& b : play) b.last_use = 100;
    ScanStats play_stats;
    const std::uint64_t kept_play = RunScans(play, 290, 300, false, play_stats);
    Expect(kept_loading < kept_play, "a loading screen hands back faster than play");
    Expect(kept_play > 0, "one play scan leaves most of a large old area for later scans");
    std::vector<Block> left(old_area + new_area);
    for (std::uint64_t i = 0; i < old_area; ++i) left[i].last_use = 100;
    for (std::uint64_t i = old_area; i < left.size(); ++i) left[i].in_use = true;
    ScanStats left_stats;
    Expect(Ret::kDefaultCleanupSeconds <= 60, "an area left is unused for a minute before it goes back");
    Expect(RunScans(left, 101, 270, false, left_stats) == new_area,
           "1400 MiB of an area left go back within 170 s of its last use, in play, with room");
}

void TestRoomFates() {
    Expect(Ret::RoomFate(true, false, false) == Ret::Fate::InPlace, "unused data with an in-place home goes back there");
    Expect(Ret::RoomFate(true, true, false) == Ret::Fate::CopyBack,
           "unused GPU-written data with an in-place home is copied back first");
    Expect(Ret::RoomFate(false, false, false) == Ret::Fate::Evict,
           "unused data without an in-place home is evicted and uploaded again when used");
    Expect(Ret::RoomFate(false, true, false) == Ret::Fate::Stay,
           "GPU-written data without an in-place home stays: VRAM holds the only copy");
    Expect(Ret::RoomFate(false, false, true) == Ret::Fate::Stay,
           "nothing is evicted while shaders read the game's memory through the page table");
    Expect(Ret::RoomFate(true, false, true) == Ret::Fate::InPlace, "a move in place keeps its address for those shaders");
}

void TestGarlicLeaves() {
    const std::uint64_t area = MiB(600) / kBlock;
    const std::uint64_t in_use = MiB(300) / kBlock;
    std::vector<Block> blocks(area + in_use);
    std::uint64_t kept = 0;
    for (std::uint64_t i = 0; i < area; ++i) {
        blocks[i].last_use = 100;
        blocks[i].has_home = i % 4 != 0;
        blocks[i].gpu_written = i % 3 == 0;
        kept += !blocks[i].has_home && blocks[i].gpu_written;
    }
    for (std::uint64_t i = area; i < blocks.size(); ++i) {
        blocks[i].in_use = true;
        blocks[i].has_home = i % 2 == 0;
        blocks[i].gpu_written = i % 5 == 0;
    }
    ScanStats stats;
    const std::uint64_t resident = RunScans(blocks, 101, 400, false, stats);
    Expect(resident == in_use + kept,
           "an area's Garlic data leaves VRAM after the area is left: moved in place, copied back or evicted");
    Expect(stats.in_place > 0 && stats.copied_back > 0 && stats.evicted > 0, "every way out is used");
    Expect(stats.touched_in_use == 0, "data in use is never touched");
    bool all_in_use_resident = true;
    for (std::uint64_t i = area; i < blocks.size(); ++i) all_in_use_resident = all_in_use_resident && blocks[i].resident;
    Expect(all_in_use_resident, "every block in use keeps its VRAM copy");
    Expect(stats.largest_return <= Ret::kPlayScanBytes / kBlock, "Garlic leaves in the same small steps");
}

void TestRoomGuard() {
    BbEngine::VramRelease::ThrashGuard guard;
    guard.Evicted(7, 1000);
    Expect(guard.Uploaded(7, 1010), "data back within 30 s of leaving counts as a thrash");
    Expect(guard.Keep(7, 1100, false) && !guard.Keep(7, 1131, false), "the scan leaves it in VRAM for 120 s");
    guard.Evicted(8, 1000);
    Expect(!guard.Uploaded(8, 1031) && !guard.Keep(8, 1032, false), "data back after 30 s is not held");
}

void TestUiRules() {
    Expect(!Ret::UiScanDue(false, 1000, 0), "UI art is never freed in play: a reload would hitch");
    Expect(Ret::UiScanDue(true, 1000, 999) && !Ret::UiScanDue(true, 1000, 1000), "once a second on a loading screen");
    Expect(Ret::UiMayFree(1120, 1000, false, false, 0) && !Ret::UiMayFree(1119, 1000, false, false, 0),
           "art whose game texture left the cache is freed after 120 s unused");
    Expect(!Ret::UiMayFree(5000, 0, true, false, 0), "the HUD's copies in use are never freed here");
    Expect(!Ret::UiMayFree(5000, 1000, false, true, 900),
           "art shown in the area just left stays while its game texture is cached: its menu may reopen");
    Expect(Ret::UiMayFree(5000, 800, false, true, 900), "art not shown since the last area change is freed");
}

int RunSuite() {
    failures = 0;
    TestCensusLine();
    TestCensusEdges();
    TestRoomScanRules();
    TestAreaChange();
    TestRoomFates();
    TestGarlicLeaves();
    TestRoomGuard();
    TestCensusRestNamed();
    TestUiRules();
    return failures;
}

template <typename MutantEnum>
int RunMutants(const char* name, MutantEnum& selected) {
    int survivors = 0;
    for (int m = 0; m < static_cast<int>(MutantEnum::kCount); ++m) {
        selected = static_cast<MutantEnum>(m);
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("low vram mutants (%s): the unmutated run failed %d checks\n", name, found);
                return 1;
            }
        } else if (!found) {
            std::printf("low vram mutants (%s): mutant %d survived\n", name, m);
            ++survivors;
        } else {
            std::printf("low vram mutants (%s): mutant %d caught by %d checks\n", name, m, found);
        }
    }
    selected = MutantEnum::None;
    return survivors;
}
}

int main() {
#if defined(LANTERN_LOW_VRAM_MUTANTS)
    if (RunMutants("census", BbEngine::VramCensus::selected_mutant)) return 1;
    std::printf("low vram mutants: every mutant caught\n");
    return 0;
#elif defined(LANTERN_VRAM_RETURN_MUTANTS)
    if (RunMutants("return", BbEngine::VramReturn::selected_mutant)) return 1;
    std::printf("vram return mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("low vram: %d failures\n", failures);
        return 1;
    }
    std::printf("low vram: all tests passed\n");
    return 0;
#endif
}
