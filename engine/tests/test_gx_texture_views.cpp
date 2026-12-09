// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "gpu/shim/engine/gx_texture_views.h"
#include "gpu/shim/engine/stage_a_split.h"

namespace {
namespace V = BbEngine::GxTextureViews;
namespace S = BbEngine::StageASplit;
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
int g_failed = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_GX_TEXTURE_VIEWS_MUTANTS
        std::printf("FAILED: %s\n", what);
#else
        (void)what;
#endif
    }
}

bool Contains(const char* text, const char* part) {
    return std::strstr(text, part) != nullptr;
}

V::Sharp Key(u64 base) {
    return {base, 0x1111, 0x2222, 0x3333};
}

V::Entry Filled(const V::Sharp& key, u32 epoch, u32 tick) {
    V::Entry e;
    V::Fill(e, key, 2, {0xabc0, 5, 17, 3}, epoch, tick);
    return e;
}

void TestLook() {
    const V::Sharp key = Key(0x1000);
    V::Entry empty;
    Expect(V::Look(empty, key, 2, 1, 1) == V::Empty, "an empty entry is a miss");
    const V::Entry e = Filled(key, 7, 3);
    Expect(V::Look(e, key, 2, 7, 3) == V::Hit, "the same key, flags, epoch and GC period hit");
    Expect(e.view == 0xabc0 && e.layout == 5 && e.image_index == 17 && e.layout_version == 3, "the entry holds what was served");
    Expect(V::Look(e, Key(0x2000), 2, 7, 3) == V::OtherKey, "another T# base is another view");
    V::Sharp later = key;
    later[3] ^= 1;
    Expect(V::Look(e, later, 2, 7, 3) == V::OtherKey, "a later T# word decides too");
    Expect(V::Look(e, key, 1, 7, 3) == V::OtherFlags, "other view flags miss");
    Expect(V::Look(e, key, 2, 8, 3) == V::EpochMoved, "a moved epoch misses");
    Expect(V::Look(e, key, 2, 7, 4) == V::TickMoved, "a new GC period misses");
}

void TestEpoch() {
    u8 held = 0;
    const u32 before = V::Epoch();
    V::Moved(held);
    Expect(V::Epoch() == before, "a change to an image no entry holds moves nothing");
    V::Hold(held);
    V::Moved(held);
    Expect(V::Epoch() == before + 1 && held == 0, "a change to a held image moves the epoch once and lets go");
    V::Moved(held);
    Expect(V::Epoch() == before + 1, "the next change moves nothing until an entry holds it again");
    std::vector<u8> flags(64, 0);
    for (u8& f : flags) V::Hold(f);
    const u32 start = V::Epoch();
    std::thread a([&] {
        for (u32 i = 0; i < 64; i += 2) V::Moved(flags[i]);
    });
    std::thread b([&] {
        for (u32 i = 1; i < 64; i += 2) V::Moved(flags[i]);
    });
    a.join();
    b.join();
    Expect(V::Epoch() == start + 64, "changes on two threads each move the epoch");
}

void TestFillRace() {
    u8 held = 0;
    V::Hold(held);
    const u32 filled_at = V::Epoch();
    const V::Entry e = Filled(Key(0x3000), filled_at, 9);
    V::Moved(held);
    Expect(V::Look(e, Key(0x3000), 2, V::Epoch(), 9) == V::EpochMoved, "a change right after the fill reads its epoch misses");
}

void TestHash() {
    std::vector<u8> bytes(200 << 10);
    for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = u8(i * 31);
    std::vector<u8> copy = bytes;
    const u64 h = V::GuestHash(bytes.data(), bytes.size());
    Expect(h == V::GuestHash(copy.data(), copy.size()), "the same bytes at another address hash the same");
    copy[5000] ^= 1;
    Expect(V::GuestHash(copy.data(), copy.size()) != h, "a change in the first half is seen");
    copy = bytes;
    copy[bytes.size() - 3] ^= 1;
    Expect(V::GuestHash(copy.data(), copy.size()) != h, "a change at the end is seen");
    std::vector<u8> small(100, 7);
    const u64 hs = V::GuestHash(small.data(), small.size());
    small[99] = 8;
    Expect(V::GuestHash(small.data(), small.size()) != hs, "a small texture is hashed whole");
}

void TestContrast() {
    const V::Entry e = Filled(Key(0x4000), 1, 1);
    V::Old old;
    old.served = true;
    old.s = {0xabc0, 5, 17, 3};
    Expect(V::Contrast(e, old, true, false) == V::Same, "the object path serving the same is the same");
    V::Old other = old;
    other.s.view = 0xdef0;
    Expect(V::Contrast(e, other, false, false) == V::View, "another view differs");
    other = old;
    other.s.layout = 7;
    Expect(V::Contrast(e, other, false, false) == V::Layout, "another layout differs");
    other = old;
    other.s.image_index = 18;
    Expect(V::Contrast(e, other, false, false) == V::Image, "another image differs");
    V::Old refused;
    Expect(V::Contrast(e, refused, false, false) == V::OldRefused, "a binding the object path refuses differs");
    Expect(V::Contrast(e, refused, true, true) == V::Guest, "changed guest bytes the old path saw are named");
    Expect(V::Contrast(e, old, true, true) == V::Same, "bytes the old path also missed are no entry difference");
    V::Old collided = old;
    collided.other_key = true;
    collided.s.view = 0xdef0;
    Expect(V::Contrast(e, collided, false, false) == V::OtherObject, "an object slot holding another view is named apart");
    V::Tally t;
    V::Count(t, V::Same);
    V::Count(t, V::Layout);
    V::Count(t, V::OtherObject);
    Expect(t.checked == 3 && t.differ == 1 && t.differences[V::Layout] == 1 && t.differences[V::OtherObject] == 1,
           "differences are counted by kind, another view in the object slot is no difference");
    char line[1024];
    t.looked = 10;
    t.answers[V::Hit] = 8;
    t.answers[V::EpochMoved] = 2;
    V::CountBytes(t, true);
    V::CountBytes(t, false);
    V::Format(line, sizeof line, V::Compare, t, 4);
    Expect(Contains(line, "10 looked up, 8 hits, 2 a change moved the epoch") && Contains(line, "checked 3, differ 1 (1 its object slot") &&
               Contains(line, "(1 another layout)") && Contains(line, "epoch moved 4 times") &&
               Contains(line, "descriptor bytes compared 2, differ 1"),
           "the stats line");
    V::Format(line, sizeof line, V::On, t, 4);
    Expect(!Contains(line, "descriptor bytes"), "the compare counts only in compare mode");
}

void TestDescriptorBytes() {
    const u64 h = V::DescriptorHash(0, 0xabc0, 5);
    Expect(h == V::DescriptorHash(0, 0xabc0, 5) && h != 0, "the same descriptor hashes the same");
    Expect(V::DescriptorHash(0, 0xabd0, 5) != h, "another view is other bytes");
    Expect(V::DescriptorHash(0, 0xabc0, 7) != h, "another layout is other bytes");
    Expect(V::DescriptorHash(0x99, 0xabc0, 5) != h, "a sampler in the descriptor is other bytes");
    Expect(V::SameBytes(h, V::DescriptorHash(0, 0xabc0, 5)), "the same bytes compare the same");
    Expect(!V::SameBytes(h, V::DescriptorHash(0, 0xabc0, 7)), "other bytes compare as a difference");
    V::Tally t;
    V::CountBytes(t, V::SameBytes(h, V::DescriptorHash(0, 0xabc0, 1)));
    V::CountBytes(t, V::SameBytes(h, h));
    Expect(t.bytes_checked == 2 && t.bytes_differ == 1, "descriptor compares are counted");
    V::Tally later = t;
    V::CountBytes(later, false);
    const V::Tally d = V::Since(later, t);
    Expect(d.bytes_checked == 1 && d.bytes_differ == 1, "a line shows only what came since the last");
}

void TestSplit() {
    S::Tally t;
    S::Stamps s{100, 110, 130, 160, 200, 1200, 1210};
    S::Add(t, s, true);
    S::Count(t, true);
    S::Stamps o{2000, 2005, 2015, 2035, 2035, 2055, 2060};
    S::Add(t, o, false);
    S::Count(t, false);
    Expect(t.ticks[S::Commands] == 15 && t.ticks[S::Checks] == 30 && t.ticks[S::Apply] == 50 && t.ticks[S::Drain] == 40 &&
               t.ticks[S::DrawHandler] == 1000 && t.ticks[S::OtherHandler] == 20 && t.ticks[S::Tail] == 15,
           "each span goes to its part, the handler by packet kind");
    Expect(S::UsPerDraw(t, S::Apply, 16, 1000.0) == 0.8, "a part is scaled by the sampling and spread over the draws");
    char line[1024];
    Expect(S::Format(line, sizeof line, t, 16, 1000.0) > 0 && Contains(line, "2.00 packets a draw") &&
               Contains(line, "draw handlers 16.000") && Contains(line, "walk without the draw handlers 2.720"),
           "the split line");
    S::Tally none;
    Expect(S::Format(line, sizeof line, none, 16, 1000.0) == 0, "no draws print nothing");
    S::Stamps back{50, 40, 40, 40, 40, 40, 40};
    S::Tally b;
    S::Add(b, back, false);
    Expect(b.ticks[S::Commands] == 0, "a stamp before its start counts nothing");
}

int RunSuite() {
    g_failed = 0;
    TestLook();
    TestEpoch();
    TestFillRace();
    TestHash();
    TestContrast();
    TestDescriptorBytes();
    TestSplit();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_GX_TEXTURE_VIEWS_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= V::kMutants; ++m) {
        V::g_mutant = m;
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("gx-texture-views mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m && !found) {
            std::printf("gx-texture-views mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) return 1;
    std::printf("gx-texture-views mutants: all %d caught\n", V::kMutants);
    return 0;
#else
    if (RunSuite()) {
        std::printf("gx-texture-views: %d checks failed\n", g_failed);
        return 1;
    }
    std::printf("gx-texture-views: all tests passed\n");
    return 0;
#endif
}
