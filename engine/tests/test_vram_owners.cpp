// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>
#include <string>

#include "gpu/shim/engine/vram_owners.h"

namespace {
namespace Own = BbEngine::VramOwners;
using Own::Owner;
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

bool Has(const std::string& text, const char* part) {
    return text.find(part) != std::string::npos;
}

void TestLedger() {
    Own::Ledger ledger;
    ledger.Add(Owner::Textures, MiB(300));
    ledger.Add(Owner::Textures, MiB(20));
    ledger.Sub(Owner::Textures, MiB(20));
    Expect(ledger.Snapshot()[std::size_t(Owner::Textures)] == MiB(300), "adds and frees balance");
    ledger.Sub(Owner::Targets, MiB(5));
    Expect(ledger.Snapshot()[std::size_t(Owner::Targets)] == 0, "a free never seen does not wrap the count");
    ledger.Set(Owner::GameData, MiB(700));
    Expect(ledger.Snapshot()[std::size_t(Owner::GameData)] == MiB(700), "the game's data copies are set from their counter");
}

void TestClasses() {
    Expect(Own::IsCache(Owner::Textures) && Own::IsCache(Owner::GameData) && Own::IsCache(Owner::UiArt) &&
               Own::IsCache(Owner::Staging),
           "textures, the game's data copies, UI art and staging are cache we give back");
    Expect(!Own::IsCache(Owner::Targets) && !Own::IsCache(Owner::PageTable) && !Own::IsCache(Owner::RtScratch),
           "render targets, the page table and RT scratch are held");
}

void TestSummary() {
    std::array<u64, Own::kOwners> bytes{};
    bytes[std::size_t(Owner::Targets)] = MiB(600);
    bytes[std::size_t(Owner::PageTable)] = MiB(128);
    bytes[std::size_t(Owner::Textures)] = MiB(900);
    bytes[std::size_t(Owner::GameData)] = MiB(1200);
    bytes[std::size_t(Owner::Unnamed)] = MiB(40);
    const auto s = Own::Summarize(bytes, MiB(3200));
    Expect(s.held == MiB(728) && s.cache == MiB(2100), "held and cache add up by owner");
    Expect(s.other == MiB(3200) - MiB(2828), "what no owner names is the rest of the driver's count");
    Expect(Own::Summarize(bytes, MiB(1000)).other == 0, "a driver count under ours gives no wrap");
    const std::string line = Own::Format(bytes, MiB(3200));
    Expect(Has(line, "render targets 600") && Has(line, "page table 128") && Has(line, "the game's data copies 1200"),
           "the line names each owner with its MiB");
    Expect(line.find("the game's data copies") < line.find("textures"), "the largest owner comes first");
    Expect(line.find("render targets") < line.find("page table"), "owners are ordered by size, not by kind");
    Expect(Has(line, "unnamed buffers 40"), "unnamed buffers show, so the gaps are found");
}

void TestOutside() {
    std::array<u64, Own::kOwners> bytes{};
    bytes[std::size_t(Owner::Textures)] = MiB(1000);
    bytes[std::size_t(Owner::Targets)] = MiB(500);
    bytes[std::size_t(Owner::GameData)] = MiB(768);
    bytes[std::size_t(Owner::Unnamed)] = MiB(30);
    Own::Outside outside;
    outside.vma_allocations = MiB(1530 + 70);
    outside.vma_blocks = MiB(1600 + 200);
    outside.swapchain = Own::SwapchainBytes(2560, 1440, 4, 4);
    Expect(outside.swapchain == u64(2560) * 1440 * 4 * 4, "the swapchain is width x height x pixel size x images");
    const u64 used = MiB(4140);
    const auto s = Own::Summarize(bytes, used);
    const auto split = Own::SplitOther(bytes, s.other, outside);
    Expect(split.unnamed == MiB(30), "unnamed buffers are part of what no owner names");
    Expect(split.unseen == MiB(70), "VMA allocations no owner saw: VMA's count over the ones we noted, not our chunks");
    Expect(split.slack == MiB(200), "free room in VMA blocks is blocks less allocations");
    Expect(split.swapchain == outside.swapchain, "the swapchain estimate is named");
    Expect(split.unnamed + split.unseen + split.slack + split.swapchain + split.driver == s.other,
           "the split adds up to what no owner names, so the line sums to the driver's count");
    Expect(split.driver == s.other - MiB(300) - outside.swapchain, "the driver's own is what is left");
    Own::Outside huge;
    huge.vma_allocations = MiB(9000);
    huge.vma_blocks = MiB(9000);
    huge.swapchain = MiB(9000);
    const auto small = Own::SplitOther(bytes, MiB(100), huge);
    Expect(small.unnamed + small.unseen + small.slack + small.swapchain + small.driver == MiB(100),
           "estimates over the rest are cut to it, nothing is counted twice");
    const std::string line = Own::Format(bytes, used, outside);
    Expect(Has(line, "free room in VMA blocks 200") && Has(line, "VMA allocations no owner saw 70") &&
               Has(line, "swapchain (estimated) 56"),
           "the line names the parts outside our owners");
}

void TestScope() {
    Expect(Own::FromScopeOr(Owner::Textures) == Owner::Textures, "no scope: the site's own owner");
    {
        const Own::Scope ui{Owner::UiArt};
        Expect(Own::FromScopeOr(Owner::Textures) == Owner::UiArt, "a scope names what is made inside it");
        {
            const Own::Scope staging{Owner::Staging};
            Expect(Own::FromScopeOr(Owner::Unnamed) == Owner::Staging, "the innermost scope wins");
        }
        Expect(Own::FromScopeOr(Owner::Textures) == Owner::UiArt, "an inner scope gives the outer one back");
    }
    Expect(Own::FromScopeOr(Owner::Textures) == Owner::Textures, "after the scope its owner no longer applies");
    Expect(Own::FromBufferName("BDA Page Table Buffer", Owner::EngineBuffers) == Owner::PageTable,
           "the page table is named by its buffer");
}

int RunSuite() {
    failures = 0;
    TestLedger();
    TestClasses();
    TestSummary();
    TestOutside();
    TestScope();
    return failures;
}
}

int main() {
#ifdef LANTERN_VRAM_OWNERS_MUTANTS
    int survivors = 0;
    for (int m = 0; m < int(Own::Mutant::kCount); ++m) {
        Own::selected_mutant = static_cast<Own::Mutant>(m);
        Own::current_scope = Owner::Unnamed;
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("vram owners mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("vram owners mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("vram owners mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("vram owners mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("vram owners: %d failures\n", failures);
        return 1;
    }
    std::printf("vram owners: all tests passed\n");
    return 0;
#endif
}
