// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>
#include <string>

#include "gpu/shim/engine/vram_area.h"

namespace {
namespace Area = BbEngine::VramArea;
using BbEngine::VramOwners::Owner;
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

bool Has(const std::string& text, const char* part) {
    return text.find(part) != std::string::npos;
}

Area::Sample Make(u64 driver, u64 targets, u64 textures, u64 data) {
    Area::Sample s;
    s.driver = MiB(driver);
    s.bytes[std::size_t(Owner::Targets)] = MiB(targets);
    s.bytes[std::size_t(Owner::Textures)] = MiB(textures);
    s.bytes[std::size_t(Owner::GameData)] = MiB(data);
    return s;
}

std::size_t CountWith(const std::vector<std::string>& lines, const char* part) {
    std::size_t n = 0;
    for (const auto& line : lines) n += Has(line, part);
    return n;
}

void TestSwitch() {
    Expect(!Area::Enabled(nullptr), "the release switch is off unless set");
    Expect(!Area::Enabled("0"), "0 keeps it off");
    Expect(Area::Enabled("1"), "1 turns it on");
}

void TestLeave() {
    Area::Tracker t;
    std::vector<std::string> all;
    for (u32 s = 100; s < 110; ++s) {
        const u64 driver = s == 105 ? 3500 : 3000;
        for (auto& l : t.Note(s, 0x18010000, Make(driver, 900, 600, 1000))) all.push_back(l);
    }
    Expect(all.empty(), "no line while the area stays");
    const auto lines = t.Note(110, 0x19000000, Make(2000, 100, 100, 100), "; extra");
    Expect(lines.size() == 1, "one line when the area is left");
    const std::string line = lines.empty() ? std::string() : lines[0];
    Expect(Has(line, "VRAM area 18010000: left after 10 s for area 19000000"), "the line names both areas and the stay");
    Expect(Has(line, "3000 MiB by the driver's count"), "the leave line takes the area's last second, not the next area's");
    Expect(Has(line, "peak 3500"), "the leave line gives the peak in the area");
    Expect(Has(line, "the game's data copies 1000, render targets 900, textures 600"), "owners largest first");
    Expect(Has(line, "; extra"), "the caller's extra text ends the line");
}

void TestAfter() {
    Area::Tracker t;
    t.Note(10, 0x18010000, Make(4000, 900, 700, 1000));
    t.Note(11, 0x18010000, Make(4000, 900, 700, 1000));
    t.Note(12, 0x19000000, Make(4000, 900, 700, 1000));
    std::vector<std::string> early;
    for (u32 s = 13; s < 32; ++s) {
        for (auto& l : t.Note(s, 0x19000000, Make(3500, 950, 400, 900))) early.push_back(l);
    }
    Expect(CountWith(early, "after leaving") == 1, "one after line before 20 s");
    Expect(CountWith(early, "VRAM area 18010000, 10 s after leaving") == 1, "the first after line comes 10 s after leaving");
    const auto lines = t.Note(32, 0x19000000, Make(3500, 950, 400, 900));
    Expect(lines.size() == 1, "the after line comes 20 s after leaving");
    const std::string line = lines.empty() ? std::string() : lines[0];
    Expect(Has(line, "VRAM area 18010000, 20 s after leaving (now area 19000000): 4000 -> 3500 MiB"),
           "the after line gives the driver's count then and now");
    Expect(Has(line, "down 500"), "a fall is down");
    Expect(Has(line, "released by owner 400 MiB: textures 300, the game's data copies 100"),
           "released by owner adds only the owners that fell");
    Expect(Has(line, "grew: render targets 50"), "an owner that grew is apart");
    Expect(t.Pending() == 0, "a reported leave is gone");
}

void TestLoading() {
    Area::Tracker t;
    std::vector<std::string> all;
    const auto add = [&](u32 s, u32 area) {
        for (auto& l : t.Note(s, area, Make(3000, 900, 600, 800))) all.push_back(l);
    };
    add(1, 0);
    add(2, 0x18010000);
    add(3, 0x18010000);
    add(4, 0);
    add(5, 0);
    add(6, 0x1a000000);
    Expect(CountWith(all, "left after") == 1, "a loading screen is no area of its own");
    Expect(CountWith(all, "for a loading screen or the menu") == 1, "leaving for a load says so");
    Expect(t.Pending() == 1, "one leave waits for its 20 s");
}

void TestPending() {
    Area::Tracker t;
    std::vector<std::string> all;
    const u32 areas[] = {0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16};
    u32 s = 1;
    for (const u32 a : areas) {
        for (auto& l : t.Note(s++, a, Make(3000, 900, 600, 800))) all.push_back(l);
    }
    Expect(t.Pending() == Area::kMostPending, "the leaves waiting are capped");
    for (u32 i = 0; i < 30; ++i) {
        for (auto& l : t.Note(s++, 0x16, Make(3000, 900, 600, 800))) all.push_back(l);
    }
    Expect(CountWith(all, "VRAM area 00000015, 20 s after leaving") == 1, "the newest leave is kept when the cap is hit");
    Expect(CountWith(all, "VRAM area 00000010, 20 s after leaving") == 0, "the oldest leave is the one dropped");
}

void TestEntered() {
    Area::Tracker t;
    Expect(t.Entered() == 0, "nothing entered yet");
    t.Note(100, 0x18010000, Make(3000, 900, 600, 800));
    Expect(t.Entered() == 100, "an area is entered when it starts");
    t.Note(130, 0, Make(3000, 900, 600, 800));
    Expect(t.Entered() == 0, "a loading screen is no area entered");
    Expect(t.Current() == 0, "the loading screen is current");
    t.Note(140, 0x18010000, Make(3000, 900, 600, 800));
    Expect(t.Entered() == 100, "the same area after a load keeps its first entry");
    t.Note(150, 0, Make(3000, 900, 600, 800));
    t.Note(160, 0x19000000, Make(3000, 900, 600, 800));
    Expect(t.Entered() == 160, "another area is entered anew");
    Expect(t.Current() == 0x19000000, "and is current");
}

void TestLeftBehind() {
    Expect(!Area::LeftBehind(false, 0x19, 100, 200, 50), "the switch off releases nothing");
    Expect(Area::LeftBehind(true, 0x19, 100, 110, 90), "data unused since the area was entered goes 10 s in");
    Expect(!Area::LeftBehind(true, 0x19, 100, 109, 50), "not before the area settled for 10 s");
    Expect(!Area::LeftBehind(true, 0x19, 100, 200, 100), "data used since entering stays");
    Expect(!Area::LeftBehind(true, 0x19, 100, 200, 150), "data used later in the area stays");
    Expect(!Area::LeftBehind(true, 0, 100, 200, 50), "nothing goes during a loading screen");
    Expect(!Area::LeftBehind(true, 0x19, 0, 200, 50), "nothing goes before an area was entered");
    Expect(Area::LeftBehind(true, 0x19, 100, 110, 99), "used just before entering still goes once settled");
}

int RunSuite() {
    failures = 0;
    TestSwitch();
    TestLeave();
    TestAfter();
    TestLoading();
    TestPending();
    TestEntered();
    TestLeftBehind();
    return failures;
}
}

int main() {
#ifdef LANTERN_VRAM_AREA_MUTANTS
    int survivors = 0;
    for (int m = 0; m < static_cast<int>(Area::Mutant::kCount); ++m) {
        Area::selected_mutant = static_cast<Area::Mutant>(m);
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("vram area mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("vram area mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("vram area mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("vram area mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("vram area: %d failures\n", failures);
        return 1;
    }
    std::printf("vram area: all tests passed\n");
    return 0;
#endif
}
