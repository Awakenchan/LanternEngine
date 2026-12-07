// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>

#include "gpu/shim/engine/graphics_heaps_rules.h"
#include "start/game_heaps.h"

namespace {
using namespace start::game_heaps;

constexpr std::uint64_t kGxDefault = 128 * kMiB;
constexpr std::uint64_t kGxMax = 256 * kMiB;
constexpr std::uint64_t kReflection1080p = 255 * kMiB;

int Failures() {
    int failures = 0;
    const auto expect = [&](bool ok, const char* what) {
        if (!ok) {
            std::printf("FAIL: %s\n", what);
            ++failures;
        }
    };
    expect(SunShadowQuality(0) == 0 && SunShadowQuality(1) == 1 && SunShadowQuality(2) == 2, "qualities 0 to 2 kept");
    expect(SunShadowQuality(9) == 2, "a quality above 2 is 2, as the engine clamps it");
    expect(SunShadowQuality(-3) == 0, "a negative quality is the game's own");
    expect(SunAtlasSide(0) == 2048 && SunAtlasSide(1) == 4096 && SunAtlasSide(2) == 8192,
           "atlas sides 2048, 4096 and 8192 as the engine writes them");
    expect(RoundUpToMiB(0) == 0 && RoundUpToMiB(kMiB) == kMiB, "whole MiB stay");
    expect(RoundUpToMiB(1) == kMiB && RoundUpToMiB(kMiB + 1) == 2 * kMiB, "a partial MiB rounds up");
    expect(SunShadowExtraBytes(0) == 0, "the game's own atlas needs no room");
    expect(SunShadowExtraBytes(-1) == 0, "a negative quality needs no room");
    expect(SunShadowExtraBytes(1) == 60 * kMiB, "4096 atlas: (4096^2 - 1024^2) x 4 B = 60 MiB");
    expect(SunShadowExtraBytes(2) == 252 * kMiB, "8192 atlas: (8192^2 - 1024^2) x 4 B = 252 MiB");
    expect(Plan(Base::Ps4, 0, 0) == kPs4, "nothing chosen keeps the PS4 heaps");
    expect(Plan(Base::Enlarged, 0, 0) == kEnlarged, "enlarged heaps stay 3952 and 2560 MiB");
    expect(Plan(Base::Ps4, kGxDefault, 0) == Sizes{kGraphicsPrivatePs4 + kGxDefault, kGraphicsPrivateBPs4},
           "the GX range adds to the first heap only");
    expect(Plan(Base::Ps4, kGxDefault, 252 * kMiB) == Sizes{kGraphicsPrivatePs4 + 380 * kMiB, kGraphicsPrivateBPs4},
           "PS4 heaps grow by the GX range and the sun atlas");
    expect(Plan(Base::Enlarged, kGxDefault, 60 * kMiB) ==
               Sizes{kGraphicsPrivateEnlarged + 60 * kMiB, kGraphicsPrivateBEnlarged},
           "enlarged heaps grow by the sun atlas and already hold the GX range");

    expect(DirectMemoryNeed(kPs4) == 4594 * kMiB, "PS4 heaps: 1068 + 2287 + 886 + 353 = 4594 MiB");
    expect(DirectMemoryNeed(Plan(Base::Ps4, kGxDefault, 252 * kMiB)) == 4974 * kMiB,
           "default GX range and 8192 atlas: 4974 MiB");
    expect(Fits(Plan(Base::Ps4, kGxDefault, 252 * kMiB), kPoolPs4Mib), "4974 MiB fits the 5056 MiB pool");
    expect(!Fits(Plan(Base::Ps4, kGxMax, 252 * kMiB), kPoolPs4Mib), "5102 MiB does not fit the 5056 MiB pool");
    expect(Fits(Sizes{kGraphicsPrivatePs4 + 462 * kMiB, kGraphicsPrivateBPs4}, kPoolPs4Mib),
           "exactly 5056 MiB fits");
    expect(PoolMib(false, 0, Base::Ps4) == 5056 && PoolMib(false, 0, Base::Enlarged) == 9152,
           "the start's pools when BB_DMEM_MB is unset");
    expect(PoolMib(true, 6000, Base::Ps4) == 6000 && PoolMib(true, 100, Base::Enlarged) == 5056 &&
               PoolMib(true, 20000, Base::Ps4) == 5056,
           "BB_DMEM_MB is taken as the runtime takes it");

    Decision d = Decide({});
    expect(d.outcome == Outcome::Sized && d.sizes == kPs4 && !d.write_private && !d.write_private_b && !d.heap_patch,
           "nothing chosen writes nothing");
    d = Decide({.gx_region_extra = kGxDefault});
    expect(d.write_private && !d.write_private_b && !d.heap_patch, "the GX range writes the first heap only");
    d = Decide({.enlarge_wanted = true});
    expect(d.base == Base::Enlarged && d.sizes == kEnlarged && d.write_private && d.write_private_b && d.heap_patch,
           "enlarged heaps write both words and ask for the large pool");
    d = Decide({.gx_region_extra = kGxDefault, .sun_quality = 2});
    expect(d.base == Base::Ps4 && d.sun_quality == 2 && !d.sun_room_reduced && d.fits && !d.heap_patch,
           "8192 atlas on the default GX range stays in the PS4 pool");
    d = Decide({.enlarge_allowed = true, .gx_region_extra = kGxMax, .sun_quality = 2});
    expect(d.base == Base::Enlarged && d.enlarged_for_room && d.sun_quality == 2 && d.fits && d.heap_patch,
           "8192 atlas on the largest GX range enlarges the heaps when the large pool is allowed");
    d = Decide({.gx_region_extra = kGxMax, .sun_quality = 2});
    expect(d.base == Base::Ps4 && !d.enlarged_for_room && d.sun_room_reduced && d.sun_quality == 1 && d.fits &&
               d.sizes == Plan(Base::Ps4, kGxMax, 60 * kMiB),
           "without the large pool the heaps hold the largest atlas that fits");
    d = Decide({.table_written_by_patch = true, .sun_quality = 2});
    expect(d.outcome == Outcome::PatchOwnsTable && !d.write_private && !d.write_private_b && d.heap_patch,
           "a patch that writes the heap table owns it");
    d = Decide({.table_is_ps4 = false, .enlarge_wanted = true, .sun_quality = 2});
    expect(d.outcome == Outcome::TableDiffers && !d.write_private && !d.heap_patch,
           "an executable with another table is left alone");
    expect(LazyStartMib(kPoolEnlargedMib) == 7933 + kLazyStartMarginMib,
           "the enlarged heaps end 7933 MiB into the pool, as the start log reports");
    expect(LazyStartMib(kPoolPs4Mib) == 4594 + kLazyStartMarginMib, "the PS4 heaps end 4594 MiB into the pool");
    expect(LazyCommitShort(kPoolEnlargedMib, 7933 + kLazyStartMarginMib - 1) &&
               !LazyCommitShort(kPoolEnlargedMib, 7933 + kLazyStartMarginMib),
           "a lazy pool needs the heaps' commit and the margin left at the start");
    expect(!LazyCommitShort(kPoolPs4Mib, 7000) && LazyCommitShort(kPoolEnlargedMib, 7000),
           "7000 MiB of commit holds the PS4 heaps, not the enlarged ones");

    expect(ReflectionPassBytes(kScenePixels1080p) == kReflection1080p,
           "the reflection pass at 1080p: 1920 x 1080 x 64 B = 127 MiB, and 128 MiB margin");
    expect(ReflectionPassBytes(1280ull * 720) == kReflection1080p, "a scene under 1080p gets the 1080p room");
    expect(ReflectionPassBytes(2560ull * 1440) == 353 * kMiB, "1440p: 225 MiB and the margin");
    expect(NeedFor({}) == Need::Ps4, "no feature keeps the PS4 heaps");
    expect(NeedFor({.reflection_pass = true}) == Need::ReflectionPass,
           "the reflection pass alone sizes the heaps for its targets");
    expect(NeedFor({.highest_lod = true}) == Need::Enlarged, "highest model detail keeps the enlarged heaps");
    expect(NeedFor({.large_scene = true, .reflection_pass = true}) == Need::Enlarged,
           "a scene above 1080p keeps the enlarged heaps, reflections or not");
    expect(NeedFor({.mod_models = true}) == Need::Enlarged, "mod models keep the enlarged heaps");
    expect(FeatureExtraBytes({.reflection_pass = true}) == kReflection1080p, "the reflection pass adds its room");
    expect(FeatureExtraBytes({.highest_lod = true, .reflection_pass = true}) == 0,
           "enlarged heaps hold the reflection pass already");
    expect(FeatureExtraBytes({}) == 0, "no feature adds nothing");
    expect(Plan(Base::Ps4, kGxDefault, 0, kReflection1080p) ==
               Sizes{kGraphicsPrivatePs4 + kGxDefault + kReflection1080p, kGraphicsPrivateBPs4},
           "the reflection room goes to the first heap, which takes allocations of 1 MiB and more");
    expect(Plan(Base::Enlarged, kGxDefault, 0, kReflection1080p) == kEnlarged, "enlarged heaps add no reflection room");
    d = Decide({.gx_region_extra = kGxDefault, .feature_extra = kReflection1080p});
    expect(d.base == Base::Ps4 && d.fits && !d.heap_patch && d.write_private && !d.write_private_b &&
               DirectMemoryNeed(d.sizes) == 4977 * kMiB,
           "ray traced reflections at 1080p: 2670 and 886 MiB, 4977 of the 5056 MiB pool, no large pool");
    d = Decide({.gx_region_extra = kGxDefault, .sun_quality = 2, .feature_extra = kReflection1080p});
    expect(d.base == Base::Ps4 && d.sun_room_reduced && d.sun_quality == 1 && d.fits,
           "with the 8192 atlas and no large pool the atlas steps down to 4096");
    d = Decide({.enlarge_allowed = true, .gx_region_extra = kGxDefault, .sun_quality = 2,
                .feature_extra = kReflection1080p});
    expect(d.base == Base::Enlarged && d.enlarged_for_room && d.sun_quality == 2 && d.heap_patch,
           "with the 8192 atlas and the large pool allowed the heaps are enlarged");
    d = Decide({.enlarge_wanted = true, .feature_extra = kReflection1080p});
    expect(d.sizes == kEnlarged && d.heap_patch, "enlarged heaps stay 3952 and 2560 MiB with the reflection pass");
    return failures;
}

int WatchFailures() {
    namespace W = BbEngine::GraphicsHeapsRules;
    int failures = 0;
    const auto expect = [&](bool ok, const char* what) {
        if (!ok) {
            std::printf("FAIL: %s\n", what);
            ++failures;
        }
    };
    constexpr std::uint64_t base = 0x1000000000ull, size = 2670 * kMiB;
    const W::Core core{.free = size - 1000 * kMiB, .total = size, .count = 4000, .start = base, .end = base + size};
    W::Sample s = W::Measure(core, {.address = base + 1500 * kMiB, .free = true}, size);
    expect(s.ok && s.used == 1000 * kMiB && s.top == 1500 * kMiB && s.count == 4000 && s.total == size,
           "a free last block puts the top where it starts");
    s = W::Measure(core, {.address = base + 1500 * kMiB, .free = false}, size);
    expect(s.ok && s.top == size, "a used last block puts the top at the heap's end");
    expect(!W::Measure(core, {.address = base + 1500 * kMiB, .free = true}, 2287 * kMiB).ok,
           "a heap whose size is not the table's is not read");
    expect(!W::Measure(core, {.address = base + 500 * kMiB, .free = true}, size).ok,
           "a top below the bytes in use is a torn read");
    expect(!W::Measure(core, {.address = base + size + 16, .free = true}, size).ok, "a last block past the end is refused");
    W::Core torn = core;
    torn.free = size + 1;
    expect(!W::Measure(torn, {.address = base + 1500 * kMiB, .free = true}, size).ok,
           "more free than the heap holds is refused");

    W::Peak peak;
    W::Sample a{.ok = true, .total = size, .used = 100 * kMiB, .top = 300 * kMiB, .count = 1};
    expect(W::Raise(peak, a) && peak.used == 100 * kMiB && peak.top == 300 * kMiB && peak.total == size,
           "the first sample is the peak");
    W::Sample b{.ok = true, .total = size, .used = 50 * kMiB, .top = 400 * kMiB, .count = 1};
    expect(W::Raise(peak, b) && peak.used == 100 * kMiB && peak.top == 400 * kMiB, "the top rises on its own");
    W::Sample c{.ok = false, .total = size, .used = 900 * kMiB, .top = 900 * kMiB, .count = 1};
    expect(!W::Raise(peak, c) && peak.used == 100 * kMiB, "a refused sample changes nothing");

    W::Peak printed;
    expect(W::Due(peak, printed), "the first peak is printed");
    printed = peak;
    expect(!W::Due(peak, printed), "an unchanged peak is not printed again");
    W::Peak more = peak;
    more.used += 32 * kMiB;
    expect(W::Due(more, printed), "32 MiB more in use is printed");
    more = peak;
    more.top += 31 * kMiB;
    expect(!W::Due(more, printed), "31 MiB higher is not");
    expect(W::Room(peak) == size - 400 * kMiB, "the room is what lies above the top");
    expect(W::Room(W::Peak{.used = 10, .top = size, .total = size}) == 0, "a full heap has no room");
    return failures;
}
}

int main() {
#ifdef GAME_HEAPS_TRIALS
    int survived = 0;
    for (int trial = 1; trial <= kTrials; ++trial) {
        game_heaps_trial = trial;
        const int failures = Failures();
        std::printf("game heaps trial %d: %s (%d checks failed)\n", trial, failures ? "caught" : "SURVIVED", failures);
        if (!failures) ++survived;
    }
    game_heaps_trial = 0;
    for (int trial = 1; trial <= BbEngine::GraphicsHeapsRules::kTrials; ++trial) {
        heap_watch_trial = trial;
        const int failures = WatchFailures();
        std::printf("heap watch trial %d: %s (%d checks failed)\n", trial, failures ? "caught" : "SURVIVED", failures);
        if (!failures) ++survived;
    }
    heap_watch_trial = 0;
    const int all = kTrials + BbEngine::GraphicsHeapsRules::kTrials;
    const int shipped = Failures() + WatchFailures();
    std::printf("game heaps trials: %d of %d caught, shipped lines %s\n", all - survived, all,
                shipped ? "FAIL" : "pass");
    return survived || shipped ? 1 : 0;
#else
    const int failures = Failures() + WatchFailures();
    std::printf("game heaps: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
#endif
}
