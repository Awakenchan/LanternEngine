// SPDX-License-Identifier: GPL-3.0-or-later
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <span>

#include "gpu/shadps4/video_core/renderer_vulkan/rt_reflect_rules.h"
#include "start/reflection_heaps.h"

namespace {
namespace R = Vulkan::RtReflect;
int g_failed = 0;

void Expect(bool ok, [[maybe_unused]] const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_RT_REFLECT_MUTANTS
        std::printf("FAILED: %s\n", what);
#endif
    }
}

void TestWanted() {
    Expect(R::Wanted(true, true), "ray scene on and the switch on runs reflections");
    Expect(!R::Wanted(true, false), "LANTERN_RT_REFLECTIONS=0 turns only reflections off");
    Expect(!R::Wanted(false, true) && !R::Wanted(false, false), "no ray scene, no reflections");
}

void TestRoughness() {
    Expect(std::fabs(R::Roughness(0.0f) - std::sqrt(2.0f / 3.0f)) < 1e-5f, "gloss 0 is power 1");
    Expect(std::fabs(R::Roughness(1.0f) - std::sqrt(2.0f / (std::exp2(R::GlossPowerScale) + 2.0f))) < 1e-6f,
           "gloss 1 is the full specular power");
    Expect(R::Roughness(-1.0f) == R::Roughness(0.0f) && R::Roughness(2.0f) == R::Roughness(1.0f), "gloss clamps");
    float last = 2.0f;
    bool falling = true;
    for (int i = 0; i <= 100; ++i) {
        const float r = R::Roughness(float(i) / 100.0f);
        falling = falling && r < last;
        last = r;
    }
    Expect(falling, "roughness falls as gloss rises");
}

void TestTraced() {
    const float edge_gloss = std::log2(2.0f / (R::RoughCut * R::RoughCut) - 2.0f) / R::GlossPowerScale;
    Expect(R::Traced(edge_gloss + 0.01f, R::RoughCut), "a surface glossier than the cut is traced");
    Expect(!R::Traced(edge_gloss - 0.01f, R::RoughCut), "a rougher surface keeps the game's specular");
    Expect(R::Traced(0.5f, R::Roughness(0.5f)), "a surface exactly at the cut is traced");
    Expect(!R::Traced(0.05f, R::RoughCut), "a matte surface is not traced");
}

void TestFlags() {
    Expect(R::Flags(false, false, false) == 0u, "no flags");
    Expect(R::Flags(true, false, false) == R::FlagHistory, "history flag");
    Expect(R::Flags(false, true, false) == R::FlagSun, "sun flag");
    Expect(R::Flags(false, false, true) == R::FlagFallback, "fallback flag");
    Expect(R::Flags(true, true, true) == (R::FlagHistory | R::FlagSun | R::FlagFallback), "all flags");
}

void TestRun() {
    const R::Inputs all{true, true, true, true, true, true, true, true, true, true};
    Expect(R::Run(all), "every input present runs");
    bool R::Inputs::* const fields[] = {&R::Inputs::wanted, &R::Inputs::scene, &R::Inputs::pipelines,
                                        &R::Inputs::constants, &R::Inputs::normals, &R::Inputs::color,
                                        &R::Inputs::depth, &R::Inputs::gloss, &R::Inputs::spec,
                                        &R::Inputs::sizes_match};
    for (const auto field : fields) {
        R::Inputs in = all;
        in.*field = false;
        Expect(!R::Run(in), "one missing input skips the frame");
        Expect(R::Run(all), "the next frame with every input runs again (no latch)");
    }
}

void TestHistory() {
    Expect(R::History(true, true, true), "history kept");
    Expect(!R::History(false, true, true), "no history yet");
    Expect(!R::History(true, false, true), "a new size drops history");
    Expect(!R::History(true, true, false), "no camera drops history");
}

void TestSwap() {
    Expect(R::Swap(true, R::CompositeImages), "a result this frame swaps into the composite");
    Expect(!R::Swap(false, R::CompositeImages), "no result this frame leaves the game's image");
    Expect(!R::Swap(true, R::CompositeImages + 1) && !R::Swap(true, R::CompositeImages - 1),
           "an unexpected composite layout is left alone");
}

void TestSun() {
    Expect(R::SunUsable(true, true), "sun switch with this frame's constants");
    Expect(!R::SunUsable(true, false), "constants from an earlier frame are not used");
    Expect(!R::SunUsable(false, true), "sun switch off");
}

void TestGBuffer() {
    Expect(R::GBufferUsable(1280, 720, 1280, 720), "same size");
    Expect(R::GBufferUsable(1920, 1080, 1280, 720), "larger target");
    Expect(!R::GBufferUsable(1280, 700, 1280, 720), "short target refused");
    Expect(!R::GBufferUsable(1200, 720, 1280, 720), "narrow target refused");
}

void TestOffset() {
    Expect(R::ConstantOffset(0x1240u) == 0x40u, "only the low byte is the constant offset");
    Expect(R::ConstantOffset(0x10u) == 0x10u, "small offsets pass");
}

void TestPush() {
    R::Push p;
    Expect(p.rough_cut == R::RoughCut && p.max_distance == R::MaxDistance && p.blend == R::HistoryBlend,
           "push defaults are the rule constants");
}

void TestBootSites() {
    for (const auto& site : R::PassSites) {
        Expect(R::Classify(site, std::span(site.original).first(site.bytes)) == R::SiteState::Original,
               "the 1.09 bytes read as original");
        Expect(R::Classify(site, std::span(site.patched).first(site.bytes)) == R::SiteState::Patched,
               "the reflection-pass bytes read as already patched");
        auto last = site.original;
        last[site.bytes - 1] ^= 0x5au;
        Expect(R::Classify(site, std::span(last).first(site.bytes)) == R::SiteState::Other,
               "a different last byte is neither");
        Expect(R::Classify(site, std::span(site.original).first(site.bytes - 1)) == R::SiteState::Other,
               "a short read is neither");
        Expect(site.original != site.patched, "every site changes something");
    }
}

void TestBootSitesMatchThePatch() {
    std::ifstream file("patches/Bloodborne.xml");
    Expect(file.good(), "patches/Bloodborne.xml is readable from the engine folder");
    const std::string xml((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const auto start = xml.find("Name=\"Enable Screen Space Reflections (READ NOTE)\"");
    const auto end = xml.find("</PatchList>", start);
    Expect(start != std::string::npos && end != std::string::npos, "the SSR patch is in the patch file");
    if (start == std::string::npos || end == std::string::npos) {
        return;
    }
    std::size_t lines = 0;
    for (auto at = xml.find("<Line ", start); at != std::string::npos && at < end; at = xml.find("<Line ", at + 1)) {
        const auto address_at = xml.find("Address=\"0x", at) + 11;
        const auto value_at = xml.find("Value=\"", at) + 7;
        const std::size_t address = std::stoull(xml.substr(address_at, xml.find('"', address_at) - address_at), nullptr, 16);
        const std::string value = xml.substr(value_at, xml.find('"', value_at) - value_at);
        ++lines;
        bool found = false;
        for (const auto& site : R::PassSites) {
            if (site.offset + R::PatchAddressBase != address) {
                continue;
            }
            found = true;
            std::string hex;
            for (std::size_t i = 0; i < site.bytes; ++i) {
                char two[3];
                std::snprintf(two, sizeof two, "%02x", site.patched[i]);
                hex += two;
            }
            Expect(hex == value, "the engine writes the same bytes as the SSR patch line");
        }
        Expect(found, "every SSR patch line has an engine site");
    }
    Expect(lines == R::PassSiteCount, "the engine writes exactly the SSR patch's lines");
}

void TestBootSitesMatchTheGame() {
    const char* path = std::getenv("LANTERN_TEST_EBOOT_ELF");
    if (!path || !*path) {
        return;
    }
    constexpr std::size_t ElfLoadOffset = 0x4000;
    std::ifstream file(path, std::ios::binary);
    const std::string elf((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    for (const auto& site : R::PassSites) {
        const auto at = site.offset + ElfLoadOffset;
        Expect(at + site.bytes <= elf.size() &&
                   std::memcmp(elf.data() + at, site.original.data(), site.bytes) == 0,
               "the original bytes are the 1.09 executable's");
    }
}

void TestBootPlan() {
    using S = R::SiteState;
    const S original[] = {S::Original, S::Original, S::Original, S::Original, S::Original};
    const S patched[] = {S::Patched, S::Patched, S::Patched, S::Patched, S::Patched};
    const S mixed[] = {S::Patched, S::Original, S::Patched, S::Original, S::Patched};
    const S other[] = {S::Original, S::Original, S::Other, S::Original, S::Original};
    Expect(R::Plan(false, original) == R::BootPlan::Leave, "reflections off leaves the game as it is");
    Expect(R::Plan(false, other) == R::BootPlan::Leave, "reflections off never refuses or writes");
    Expect(R::Plan(true, original) == R::BootPlan::Write, "reflections on writes the original sites");
    Expect(R::Plan(true, patched) == R::BootPlan::AlreadyOn, "the SSR patch already on is not written twice");
    Expect(R::Plan(true, mixed) == R::BootPlan::Write, "a partly patched image writes the rest");
    Expect(R::Plan(true, other) == R::BootPlan::Refuse, "unknown bytes refuse the whole write");
    Expect(R::WriteSite(S::Original) && !R::WriteSite(S::Patched) && !R::WriteSite(S::Other),
           "only original sites are written");
    Expect(R::PassWanted(true, true), "setting and ray scene want the pass");
    Expect(!R::PassWanted(true, false), "no ray tracing at start, no pass");
    Expect(!R::PassWanted(false, true), "reflections off, no pass");
}

void TestHeaps() {
    using std::nullopt;
    const std::optional<std::string> one{"1"}, zero{"0"};
    Expect(start::RtReflectionPassAtStart(nullopt, one, nullopt, nullopt, nullopt),
           "ray traced lighting with reflections at their default enlarges the heaps");
    Expect(start::RtReflectionPassAtStart(one, nullopt, one, nullopt, nullopt), "path tracing with reflections enlarges them");
    Expect(!start::RtReflectionPassAtStart(zero, one, one, nullopt, nullopt), "reflections off keeps the PS4 heaps");
    Expect(!start::RtReflectionPassAtStart(one, zero, zero, nullopt, nullopt), "no ray tracing keeps the PS4 heaps");
    Expect(!start::RtReflectionPassAtStart(nullopt, nullopt, nullopt, nullopt, nullopt), "a fresh lantern.ini keeps them");
    Expect(!start::RtReflectionPassAtStart(one, one, nullopt, zero, nullopt), "LANTERN_RT_REFLECTIONS=0 wins over the file");
    Expect(start::RtReflectionPassAtStart(zero, one, nullopt, one, nullopt), "LANTERN_RT_REFLECTIONS=1 wins over the file");
    Expect(!start::RtReflectionPassAtStart(one, zero, one, nullopt, zero), "BB_PATH_TRACING=0 blocks path tracing");
}

int RunSuite() {
    g_failed = 0;
    TestWanted();
    TestRoughness();
    TestTraced();
    TestFlags();
    TestRun();
    TestHistory();
    TestSwap();
    TestSun();
    TestGBuffer();
    TestOffset();
    TestPush();
    TestBootSites();
    TestBootSitesMatchThePatch();
    TestBootSitesMatchTheGame();
    TestBootPlan();
    TestHeaps();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_RT_REFLECT_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= R::kMutants; ++m) {
        R::g_mutant = m;
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("rt reflect rules mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m && !found) {
            std::printf("rt reflect rules mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) {
        return 1;
    }
    std::printf("rt reflect rules mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("rt reflect rules: %d checks failed\n", g_failed);
        return 1;
    }
    std::printf("rt reflect rules: all tests passed\n");
    return 0;
#endif
}
