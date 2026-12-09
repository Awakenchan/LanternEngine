// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <map>
#include <vector>

#include "gpu/shim/engine/light_feed.h"

namespace {
namespace F = BbEngine::LightList;
namespace L = Vulkan::RtLamps;
using u8 = std::uint8_t;
using u64 = std::uint64_t;
int g_failed = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_LIGHT_FEED_MUTANTS
        std::printf("FAILED: %s\n", what);
#else
        (void)what;
#endif
    }
}

constexpr u64 kImage = 0x100000000, kRender = 0x200000000, kManager = 0x300000000, kList = 0x400000000,
              kLights = 0x500000000, kLightStride = 0x200, kLightBytes = F::kUsesPlaced + 1, kListSlots = 2048;

struct Memory {
    std::map<u64, std::vector<u8>> regions;
    u64 trip_at = 0, trip_write = 0, trip_value = 0;

    u8* At(u64 at, std::size_t n) {
        auto it = regions.upper_bound(at);
        if (it == regions.begin()) {
            return nullptr;
        }
        --it;
        if (at + n > it->first + it->second.size()) {
            return nullptr;
        }
        return it->second.data() + (at - it->first);
    }
    template <typename T> void Put(u64 at, const T& v) {
        std::memcpy(At(at, sizeof v), &v, sizeof v);
    }
    static bool Read(void* context, u64 at, void* out, std::size_t n) {
        auto* m = static_cast<Memory*>(context);
        const u8* p = m->At(at, n);
        if (!p) {
            return false;
        }
        std::memcpy(out, p, n);
        if (m->trip_at && at == m->trip_at) {
            m->trip_at = 0;
            m->Put(m->trip_write, m->trip_value);
        }
        return true;
    }
};

struct Spec {
    float x = 0, y = 0, z = 0, radius = 5;
    u64 vtable = L::PointVtable;
    std::uint32_t kind = L::KindPoint;
    u8 casts_shadow = 1;
    float strength = 1;
    bool placed = false;
    float px = 0, py = 0, pz = 0, pw = 0;
};

struct World {
    Memory memory;
    F::Feeder feeder{F::MemoryReader{&Memory::Read, &memory}, kImage};

    World() {
        memory.regions[kImage + F::kRenderSystem] = std::vector<u8>(8);
        memory.regions[kRender] = std::vector<u8>(F::kLightManager + 8);
        memory.regions[kManager] = std::vector<u8>(F::kListEnd + 8);
        memory.regions[kList] = std::vector<u8>(kListSlots * 8);
        memory.Put(kImage + F::kRenderSystem, kRender);
        memory.Put(kRender + F::kLightManager, kManager);
        SetList({});
    }
    static u64 Address(std::size_t i) {
        return kLights + i * kLightStride;
    }
    u64 Light(std::size_t i, const Spec& s) {
        const u64 at = Address(i);
        memory.regions[at] = std::vector<u8>(kLightBytes);
        Write(i, s);
        return at;
    }
    void Write(std::size_t i, const Spec& s) {
        const u64 at = Address(i);
        memory.Put(at, kImage + s.vtable);
        memory.Put(at + F::kDiffuse, std::array<float, 4>{1, 0.5f, 0.25f, 2});
        memory.Put(at + F::kStrength, s.strength);
        memory.Put(at + F::kKind, s.kind);
        memory.Put(at + F::kEnabled, u8(1));
        memory.Put(at + F::kCastsShadow, s.casts_shadow);
        memory.Put(at + F::kPosition, std::array<float, 4>{s.x, s.y, s.z, s.radius});
        memory.Put(at + F::kPlacedPosition, std::array<float, 4>{s.px, s.py, s.pz, s.pw});
        memory.Put(at + F::kUsesPlaced, u8(s.placed ? 1 : 0));
    }
    void SetList(const std::vector<u64>& pointers) {
        for (std::size_t i = 0; i < pointers.size(); ++i) {
            memory.Put(kList + i * 8, pointers[i]);
        }
        SetRange(kList, kList + pointers.size() * 8);
    }
    void SetRange(u64 begin, u64 end) {
        memory.Put(kManager + F::kListBegin, begin);
        memory.Put(kManager + F::kListEnd, end);
    }
    void Frames(int n) {
        for (int i = 0; i < n; ++i) {
            (void)feeder.Feed();
        }
    }
};

Spec At(float x, float y = 0, float z = 0) {
    Spec s;
    s.x = x;
    s.y = y;
    s.z = z;
    return s;
}

bool Has(std::span<const L::WorldLight> lights, float x) {
    for (const auto& l : lights) {
        if (l.position[0] == x) {
            return true;
        }
    }
    return false;
}

void TestKinds() {
    World w;
    Spec directional = At(2);
    directional.vtable = L::DirectionalVtable;
    directional.kind = L::KindDirectional;
    Spec line = At(3);
    line.vtable = L::LineVtable;
    line.kind = L::KindLine;
    w.SetList({w.Light(0, At(1)), w.Light(1, directional), w.Light(2, line)});
    Expect(w.feeder.Feed(), "a readable list feeds");
    Expect(w.feeder.Published().size() == 1 && w.feeder.Published()[0].position[0] == 1.0f &&
               w.feeder.Published()[0].radius == 5.0f,
           "only the point light is published");
}

void TestPlaced() {
    World w;
    Spec s = At(1, 2, 3);
    s.radius = 4;
    s.placed = true;
    s.px = 7;
    s.py = 8;
    s.pz = 9;
    s.pw = 99;
    Spec plain = At(10);
    plain.px = 70;
    w.SetList({w.Light(0, s), w.Light(1, plain)});
    w.Frames(1);
    const auto out = w.feeder.Published();
    Expect(out.size() == 2, "both lights are published");
    Expect(out.size() == 2 && out[0].position == std::array<float, 3>{7, 8, 9},
           "with +0x160 set the position comes from +0x120");
    Expect(out.size() == 2 && out[0].radius == 4.0f, "with +0x160 set the radius stays the +0x110 w");
    Expect(out.size() == 2 && out[1].position[0] == 10.0f, "with +0x160 clear the position is +0x110");
}

void TestShadow() {
    World w;
    Spec shadowed = At(1), no_strength = At(2), no_flag = At(3);
    no_strength.strength = 0;
    no_flag.casts_shadow = 0;
    w.SetList({w.Light(0, shadowed), w.Light(1, no_strength), w.Light(2, no_flag)});
    w.Frames(1);
    Expect(w.feeder.Published().size() == 3, "lights without a game shadow are still published");
    Expect(w.feeder.PublishedWithoutShadow() == 2, "+0xb1 counts only with a +0x94 strength above 0");
    const auto out = w.feeder.Published();
    Expect(out.size() == 3 && out[0].flags == L::LightGameShadow && out[1].flags == 0 && out[2].flags == 0,
           "the game's shadow flag is published with each light");
}

void TestNearestPick() {
    const std::vector<L::WorldLight> two{{{10, 0, 0}, 9, {1, 1, 1}, 1}, {{5, 0, 0}, 1, {1, 1, 1}, 1}};
    const auto one = F::Nearest(two, {0, 0, 0}, 1);
    Expect(one.size() == 1 && one[0] == 0, "nearness is measured to the light's reach, not its centre");
    const std::vector<L::WorldLight> three{{{50, 0, 0}, 1, {1, 1, 1}, 1}, {{2, 0, 0}, 1, {1, 1, 1}, 1},
                                           {{9, 0, 0}, 1, {1, 1, 1}, 1}};
    const auto near = F::Nearest(three, {0, 0, 0}, 2);
    Expect(near == std::vector<std::size_t>{1, 2}, "the nearest lights are kept in list order");
    Expect(F::Nearest(three, {0, 0, 0}, 5).size() == 3, "under the cap every light is kept");
}

void TestNearestFeed() {
    World w;
    constexpr std::size_t kMany = 1100;
    std::vector<u64> list;
    for (std::size_t i = 0; i < kMany; ++i) {
        list.push_back(w.Light(i, At(float(kMany - i))));
    }
    w.SetList(list);
    const u64 camera = L::PackPosition({0, 0, 0});
    for (int i = 0; i < int(kMany / F::kPerFrame) + 2; ++i) {
        (void)w.feeder.Feed(camera);
    }
    auto out = w.feeder.Published();
    Expect(out.size() == L::FeedCapacity && Has(out, 1) && !Has(out, float(kMany)),
           "over the cap the lights nearest the camera are published");
    Expect(w.feeder.NearestOn() && w.feeder.Usable() == kMany, "the feeder says it picked by distance");
    w.Write(0, At(0.5f));
    for (int i = 0; i < int(F::kReselectFrames) + int(kMany / F::kPerFrame) + 2; ++i) {
        (void)w.feeder.Feed(camera);
    }
    Expect(Has(w.feeder.Published(), 0.5f), "a light that came near is picked again within the reselect time");
}

void TestVtableChangedMidRead() {
    World w;
    const u64 p = w.Light(0, At(1));
    w.SetList({p});
    w.Frames(1);
    Expect(w.feeder.Published().size() == 1, "the light is published before it is replaced");
    w.memory.trip_at = p + F::kSpanFirst;
    w.memory.trip_write = p;
    w.memory.trip_value = kImage + L::DirectionalVtable;
    w.Frames(1);
    Expect(w.feeder.Published().empty(), "a vtable that changes while the entry is read drops the light");
}

void TestSwapRemoval() {
    World w;
    const u64 a = w.Light(0, At(1)), b = w.Light(1, At(2)), c = w.Light(2, At(3)), d = w.Light(3, At(4));
    w.SetList({a, b, c, d});
    w.Frames(1);
    Expect(w.feeder.Published().size() == 4, "four lights are published");
    w.SetList({a, d, c});
    w.Frames(1);
    const auto out = w.feeder.Published();
    Expect(out.size() == 3 && !Has(out, 2) && Has(out, 1) && Has(out, 3) && Has(out, 4),
           "a light removed by swap-with-last is no longer published");
    Expect(out.size() == 3 && out[1].position[0] == 4.0f, "published order follows the new list order");
    w.Write(3, At(40));
    w.Frames(1);
    const auto moved = w.feeder.Published();
    Expect(moved.size() == 3 && moved[1].position[0] == 40.0f && moved[0].position[0] == 1.0f &&
               moved[2].position[0] == 3.0f,
           "the swapped light updates its own new published slot");
}

void TestReusedAddress() {
    World w;
    const u64 p = w.Light(0, At(1)), q = w.Light(1, At(2));
    w.SetList({p, q});
    w.Frames(1);
    Spec directional = At(1);
    directional.vtable = L::DirectionalVtable;
    directional.kind = L::KindDirectional;
    w.Write(0, directional);
    w.Frames(1);
    Expect(w.feeder.Published().size() == 1 && !Has(w.feeder.Published(), 1),
           "an address reused by a directional light in place is dropped");
    w.Write(0, At(1));
    w.Frames(1);
    w.Write(0, At(5));
    w.Frames(1);
    Expect(w.feeder.Movers() == 1, "a point light that moves is a mover");
    bool flagged = false;
    for (const auto& light : w.feeder.Published()) {
        flagged = flagged || (light.flags & L::LightMoving) != 0;
    }
    Expect(flagged, "a light that moves is published as moving, so it is never added as a lamp of its own");
    w.Frames(int(F::kMovingFrames) + 30);
    bool still_flagged = false;
    for (const auto& light : w.feeder.Published()) {
        still_flagged = still_flagged || (light.flags & L::LightMoving) != 0;
    }
    Expect(w.feeder.Movers() == 0 && still_flagged,
           "a light that moved stays published as moving while the hunter stands still, past the fast re-reads");
    w.Write(0, At(6));
    w.Frames(1);
    Expect(w.feeder.Movers() == 1, "a light that moves again is a mover again");
    w.SetList({q});
    w.Frames(1);
    Expect(w.feeder.Movers() == 0, "a removed mover is no longer a mover");
    w.Write(0, At(50));
    w.SetList({q, p});
    w.Frames(1);
    Expect(Has(w.feeder.Published(), 50) && !Has(w.feeder.Published(), 5),
           "an address that comes back is read as a new light");
    Expect(w.feeder.Movers() == 0, "an address that comes back is not taken for a light that moved");
}

void TestOverCapacity() {
    World w;
    constexpr std::size_t kMany = 1500;
    std::vector<u64> list;
    for (std::size_t i = 0; i < kMany; ++i) {
        list.push_back(w.Light(i, At(float(i + 1))));
    }
    w.SetList(list);
    w.Frames(int(kMany / F::kPerFrame) + 2);
    const auto out = w.feeder.Published();
    Expect(w.feeder.Listed() == kMany, "the whole list is read");
    Expect(out.size() == L::FeedCapacity, "at most the feed's capacity is published");
    Expect(out.size() == L::FeedCapacity && out.front().position[0] == 1.0f &&
               out.back().position[0] == float(L::FeedCapacity),
           "the first usable lights in list order are kept");
}

void TestTornRange() {
    World w;
    const u64 p = w.Light(0, At(1));
    w.SetList({p});
    w.Frames(1);
    const u64 unreadable = w.feeder.Unreadable();
    w.SetRange(kList + 8, kList);
    Expect(!w.feeder.Feed(), "an end before the begin is not read");
    w.SetRange(kList, kList + 12);
    Expect(!w.feeder.Feed(), "a range that is not whole pointers is not read");
    w.SetRange(kList, kList + (F::kMaxLights + 1) * 8);
    Expect(!w.feeder.Feed(), "a range longer than any light list is not read");
    w.SetRange(0, 0);
    Expect(!w.feeder.Feed(), "an empty begin is not read");
    Expect(w.feeder.Unreadable() == unreadable + 4, "every torn range counts as unreadable");
    Expect(w.feeder.Published().size() == 1 && w.feeder.Published()[0].position[0] == 1.0f,
           "a torn range keeps what was published");
    w.SetRange(kList, kList + 8);
    Expect(w.feeder.Feed() && w.feeder.Published().size() == 1, "a whole range feeds again");
}

int RunSuite() {
    g_failed = 0;
    TestKinds();
    TestPlaced();
    TestShadow();
    TestVtableChangedMidRead();
    TestSwapRemoval();
    TestReusedAddress();
    TestOverCapacity();
    TestTornRange();
    TestNearestPick();
    TestNearestFeed();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_LIGHT_FEED_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= F::kMutants; ++m) {
        F::g_mutant = m;
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("light-feed mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m && !found) {
            std::printf("light-feed mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) {
        return 1;
    }
    std::printf("light-feed mutants: all %d caught\n", F::kMutants);
    return 0;
#else
    if (RunSuite()) {
        std::printf("light-feed: %d checks failed\n", g_failed);
        return 1;
    }
    std::printf("light-feed: all tests passed\n");
    return 0;
#endif
}
