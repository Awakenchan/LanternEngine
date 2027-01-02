// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdint>
#include <cstdio>
#include <vector>

#include "gpu/shim/engine/held_image.h"

namespace {
namespace HI = BbEngine::HeldImage;
using u64 = std::uint64_t;
using u32 = std::uint32_t;

int failures = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
#ifndef LANTERN_HELD_IMAGE_MUTANTS
        std::printf("FAIL: %s\n", what);
#else
        (void)what;
#endif
        ++failures;
    }
}

struct Slot {
    bool allocated = false;
    bool registered = false;
    u64 uid = 0;
};

struct Cache {
    std::vector<Slot> slots;
    u64 next_uid = 1;
    u32 Create() {
        for (u32 i = 0; i < slots.size(); ++i) {
            if (!slots[i].allocated) {
                slots[i] = {true, true, next_uid++};
                return i;
            }
        }
        slots.push_back({true, true, next_uid++});
        return u32(slots.size() - 1);
    }
    void Unregister(u32 id) {
        slots[id].registered = false;
    }
    void Reclaim(u32 id) {
        slots[id].allocated = false;
    }
    bool OldRule(u32 id) const {
        return id < slots.size();
    }
    bool NewRule(u32 id, u64 held_uid) const {
        if (id >= slots.size()) return false;
        const Slot& s = slots[id];
        return HI::Usable(s.allocated, s.uid, s.registered, held_uid);
    }
};

struct Held {
    u32 id;
    u64 uid;
};

Held Hold(const Cache& cache, u32 id) {
    return {id, cache.slots[id].uid};
}

void TestLiveImageIsUsed() {
    Cache cache;
    const u32 depth = cache.Create();
    const Held held = Hold(cache, depth);
    Expect(cache.OldRule(held.id), "the old rule uses a live depth");
    Expect(cache.NewRule(held.id, held.uid), "the new rule uses a live depth the same way");
}

void TestFreedImageIsSkipped() {
    Cache cache;
    const u32 depth = cache.Create();
    const Held held = Hold(cache, depth);
    cache.Unregister(depth);
    Expect(cache.OldRule(held.id), "the old rule still uses an unregistered depth");
    Expect(!cache.NewRule(held.id, held.uid), "the new rule skips an unregistered depth");
    cache.Reclaim(depth);
    Expect(cache.OldRule(held.id), "the old rule reads a destroyed slot");
    Expect(!cache.NewRule(held.id, held.uid), "the new rule skips a destroyed slot");
}

void TestReusedSlotIsSkipped() {
    Cache cache;
    const u32 depth = cache.Create();
    const Held held = Hold(cache, depth);
    cache.Unregister(depth);
    cache.Reclaim(depth);
    const u32 other = cache.Create();
    Expect(other == depth, "the freed slot is reused by the next image");
    Expect(cache.OldRule(held.id), "the old rule takes the new image for the old depth");
    Expect(!cache.NewRule(held.id, held.uid), "the new rule sees another uid and skips it");
    const Held fresh = Hold(cache, other);
    Expect(cache.NewRule(fresh.id, fresh.uid), "the new image, held with its own uid, is used");
}

void TestRule() {
    Expect(HI::Usable(true, 7, true, 7), "a live registered image with its uid is used");
    Expect(!HI::Usable(false, 7, true, 7), "a destroyed slot is never used, whatever its last flags");
    Expect(!HI::Usable(true, 7, false, 7), "an unregistered image is not used");
    Expect(!HI::Usable(true, 8, true, 7), "another uid in the slot is not used");
    Expect(!HI::Usable(true, 7, true, 0), "a hold without a uid is not used");
}

void TestNoUidIsSkipped() {
    Cache cache;
    const u32 depth = cache.Create();
    Expect(!cache.NewRule(depth, 0), "a hold without a uid is never used");
}

void TestLoadingScreen() {
    Cache cache;
    const u32 depth = cache.Create();
    const Held held = Hold(cache, depth);
    u32 old_uses = 0, new_uses = 0;
    for (u32 frame = 0; frame < 600; ++frame) {
        if (frame == 30) {
            cache.Unregister(depth);
        }
        if (frame == 62) {
            cache.Reclaim(depth);
        }
        if (frame == 100) {
            cache.Create();
        }
        old_uses += frame >= 30 && cache.OldRule(held.id);
        new_uses += frame >= 30 && cache.NewRule(held.id, held.uid);
    }
    Expect(old_uses == 570, "the old rule used the freed depth on every loading frame");
    Expect(new_uses == 0, "the new rule never used it after the free");
}

int RunSuite() {
    failures = 0;
    TestRule();
    TestLiveImageIsUsed();
    TestFreedImageIsSkipped();
    TestReusedSlotIsSkipped();
    TestNoUidIsSkipped();
    TestLoadingScreen();
    return failures;
}

}

int main() {
#ifdef LANTERN_HELD_IMAGE_MUTANTS
    int survivors = 0;
    for (int m = 0; m < int(HI::Mutant::kCount); ++m) {
        HI::selected_mutant = static_cast<HI::Mutant>(m);
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("held image mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("held image mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("held image mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("held image mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("held image: %d failures\n", failures);
        return 1;
    }
    std::printf("held image: all tests passed\n");
    return 0;
#endif
}
