// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>

#include "gpu/shadps4/video_core/texture_cache/rt_region_rules.h"

namespace {
namespace R = VideoCore::RtRegionRules;
int g_failed = 0;

void Expect(bool ok, [[maybe_unused]] const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_RT_REGION_MUTANTS
        std::printf("FAILED: %s\n", what);
#endif
    }
}

constexpr std::uint32_t kB10G11R11 = 122;

R::Shape Asked() {
    return {.base = 0x105f540000ull, .width = 40, .height = 34, .format = kB10G11R11};
}

R::Shape Target() {
    return {.base = 0x105f540000ull, .width = 60, .height = 34, .format = kB10G11R11};
}

void TestYaharGul() {
    Expect(R::SamplesTopLeft(Asked(), Target(), {}),
           "a 40x34 T# over a drawn 60x34 target at its base samples the top-left region");
    R::Shape tall = Target();
    tall.width = 40;
    tall.height = 42;
    Expect(R::SamplesTopLeft(Asked(), tall, {}), "a T# shorter than the target samples its top rows");
    R::Shape both = Target();
    both.height = 42;
    Expect(R::SamplesTopLeft(Asked(), both, {}), "a T# smaller both ways samples the top-left region");
}

void TestSameShape() {
    R::Shape same = Target();
    same.width = 40;
    Expect(!R::SamplesTopLeft(Asked(), same, {}), "a T# of the target's own shape samples the target");
}

void TestLarger() {
    R::Shape wide = Asked();
    wide.width = 64;
    Expect(!R::SamplesTopLeft(wide, Target(), {}), "a T# wider than the target is not a region");
    R::Shape high = Asked();
    high.height = 40;
    Expect(!R::SamplesTopLeft(high, Target(), {}), "a T# taller than the target is not a region");
}

void TestOtherUses() {
    R::Use storage;
    storage.texture = false;
    Expect(!R::SamplesTopLeft(Asked(), Target(), storage), "storage and target bindings keep the image");
    R::Use cold;
    cold.gpu_written = false;
    Expect(!R::SamplesTopLeft(Asked(), Target(), cold), "only a GPU-written image is the only copy");
    R::Use level;
    level.view_level = 1;
    Expect(!R::SamplesTopLeft(Asked(), Target(), level), "a view into a mip level is not a top-left region");
    R::Use layer;
    layer.view_layer = 2;
    Expect(!R::SamplesTopLeft(Asked(), Target(), layer), "a view into a layer is not a top-left region");
}

void TestShapes() {
    R::Shape other = Target();
    other.base += 0x8000;
    Expect(!R::SamplesTopLeft(Asked(), other, {}), "an image at another base is not this rule's");
    R::Shape format = Target();
    format.format = 37;
    Expect(!R::SamplesTopLeft(Asked(), format, {}), "another format is not copied");
    R::Shape depth = Target();
    depth.is_depth = true;
    Expect(!R::SamplesTopLeft(Asked(), depth, {}), "a depth target is not copied");
    R::Shape msaa = Target();
    msaa.samples = 4;
    Expect(!R::SamplesTopLeft(Asked(), msaa, {}), "a multisampled target is not copied");
    R::Shape layered = Target();
    layered.layers = 6;
    Expect(!R::SamplesTopLeft(Asked(), layered, {}), "a layered target is not copied");
    R::Shape levels = Asked();
    levels.levels = 3;
    Expect(!R::SamplesTopLeft(levels, Target(), {}), "a T# of several levels is not a single region");
    R::Shape chain = Target();
    chain.levels = 4;
    Expect(R::SamplesTopLeft(Asked(), chain, {}), "the target's own mips do not stop a level-0 region");
    R::Shape volume = Target();
    volume.depth = 4;
    Expect(!R::SamplesTopLeft(Asked(), volume, {}), "a volume is not copied");
}

void TestKeys() {
    Expect(R::KeyOf(Asked()) == R::Key{0x105f540000ull, 40, 34, kB10G11R11}, "a region is keyed by base, size and format");
    Expect(!(R::KeyOf(Asked()) == R::KeyOf(Target())), "regions of other sizes are other images");
    Expect(R::KeepRegion(6162, 6162), "a region follows its target");
    Expect(!R::KeepRegion(6162, 7339), "a new target at the base gets a new region");
}

int RunSuite() {
    g_failed = 0;
    TestYaharGul();
    TestSameShape();
    TestLarger();
    TestOtherUses();
    TestShapes();
    TestKeys();
    return g_failed;
}

}

int main() {
#ifdef LANTERN_RT_REGION_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= R::kMutants; ++m) {
        R::g_mutant = m;
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("rt region mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m && !found) {
            std::printf("rt region mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) {
        return 1;
    }
    std::printf("rt region mutants: all %d killed\n", R::kMutants);
    return 0;
#else
    const int failed = RunSuite();
    if (failed) {
        std::printf("rt-region-rules-test: %d checks failed\n", failed);
        return 1;
    }
    std::printf("rt-region-rules-test: ok\n");
    return 0;
#endif
}
