// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/image_bounds.h"
#include <cstdint>
#include <cstdio>
#include <iterator>

namespace B = BbEngine::ImageBounds;

namespace {
int g_failed = 0;

void Check(bool ok, const char* what) {
    if (ok) return;
    ++g_failed;
#ifndef LANTERN_IMAGE_BOUNDS_MUTANTS
    std::printf("FAIL: %s\n", what);
#else
    (void)what;
#endif
}

bool BoxInside(const B::Box& b, const B::Extent& e) {
    return b.x >= 0 && b.y >= 0 && b.z >= 0 && std::uint64_t(b.x) + b.width <= e.width &&
           std::uint64_t(b.y) + b.height <= e.height && std::uint64_t(b.z) + b.depth <= e.depth;
}

bool CornersInside(const B::Corners& c, const B::Extent& e) {
    const auto in = [](std::int32_t v, std::uint32_t limit) { return v >= 0 && std::uint32_t(v) <= limit; };
    return in(c.x0, e.width) && in(c.x1, e.width) && in(c.y0, e.height) && in(c.y1, e.height) && in(c.z0, e.depth) &&
           in(c.z1, e.depth);
}

constexpr B::Extent kDepth{852, 480, 1};

void TestMipExtent() {
    const B::Extent m1 = B::MipExtent(kDepth, 1);
    Check(m1.width == 426 && m1.height == 240 && m1.depth == 1, "mip 1 of the 852x480 depth is 426x240");
    const B::Extent tiny = B::MipExtent({4, 2, 1}, 5);
    Check(tiny.width == 1 && tiny.height == 1, "a mip past the chain is 1x1, never 0");
    const B::Extent vol = B::MipExtent({64, 64, 16}, 2);
    Check(vol.depth == 4, "a volume's depth halves per mip");
}

void TestRange() {
    Check(B::Same(B::ClampRange(0, 1, 1), {0, 1}), "one level of a one-level image is kept");
    Check(B::Same(B::ClampRange(0, 2, 1), {0, 1}), "a view asking two levels of the one-level depth gets one");
    Check(B::Same(B::ClampRange(1, 1, 1), {0, 1}), "a view based past the last level starts at the last level");
    Check(B::Same(B::ClampRange(2, 4, 6), {2, 4}), "a range inside the image is kept");
    Check(B::Same(B::ClampRange(4, 4, 6), {4, 2}), "a range running past the last layer ends at it");
    Check(B::Same(B::ClampRange(0, ~0u, 6), {0, 6}), "the remaining-layers count stops at the image's layers");
    Check(B::Same(B::ClampRange(0, 0, 3), {0, 1}), "a zero count is one subresource");
    Check(B::Same(B::ClampRange(5, 1, 0), {0, 0}), "an image with no subresources gives none");
}

void TestBox() {
    const B::Box whole = B::ClampBox({0, 0, 0, 852, 480, 1}, kDepth);
    Check(B::Same(whole, {0, 0, 0, 852, 480, 1}), "a copy of exactly the image is kept");
    const B::Box pitch = B::ClampBox({0, 0, 0, 896, 512, 1}, kDepth);
    Check(B::Same(pitch, {0, 0, 0, 852, 480, 1}), "a copy of the padded 896x512 pitch stops at the 852x480 image");
    Check(BoxInside(pitch, kDepth), "no texel of the padded copy lies past the image");
    const B::Box corner = B::ClampBox({800, 470, 0, 100, 100, 1}, kDepth);
    Check(B::Same(corner, {800, 470, 0, 52, 10, 1}), "a copy over the corner keeps the part inside");
    const B::Box neg = B::ClampBox({-16, -8, 0, 100, 100, 1}, kDepth);
    Check(B::Same(neg, {0, 0, 0, 84, 92, 1}), "a copy starting before the image starts at 0, 0 and keeps its far edges");
    const B::Box past = B::ClampBox({900, 10, 0, 16, 16, 1}, kDepth);
    Check(B::Empty(past) && BoxInside(past, kDepth), "a copy wholly past the image copies nothing");
    const B::Box slices = B::ClampBox({0, 0, 2, 8, 8, 8}, {8, 8, 4});
    Check(B::Same(slices, {0, 0, 2, 8, 8, 2}), "a volume copy past the last slice ends at it");
}

void TestBlitInside() {
    const B::Blit same{{0, 0, 0, 852, 480, 1}, {0, 0, 0, 2560, 1440, 1}};
    Check(B::Same(B::ClampBlit(same, kDepth, {2560, 1440, 1}), same), "a blit inside both images is kept exactly");
    const B::Blit flipped{{0, 480, 0, 852, 0, 1}, {0, 0, 0, 852, 480, 1}};
    Check(B::Same(B::ClampBlit(flipped, kDepth, kDepth), flipped), "a flipped blit inside both images is kept");
}

void TestBlitSourcePast() {
    const B::Blit stale{{0, 0, 0, 1280, 720, 1}, {0, 0, 0, 2560, 1440, 1}};
    const B::Blit out = B::ClampBlit(stale, kDepth, {2560, 1440, 1});
    Check(CornersInside(out.src, kDepth), "a blit from a stale 1280x720 size stays inside the 852x480 source");
    Check(out.src.x1 == 852 && out.src.y1 == 480, "the source stops at the image's last column and row");
    Check(out.dst.x1 == 1704 && out.dst.y1 == 960, "the destination shrinks by the same factor, the scale kept");
    Check(out.dst.x0 == 0 && out.dst.y0 == 0, "the destination still starts at the corner");
}

void TestBlitDestinationPast() {
    const B::Blit big{{0, 0, 0, 852, 480, 1}, {0, 0, 0, 3840, 2160, 1}};
    const B::Extent ui{2560, 1440, 1};
    const B::Blit out = B::ClampBlit(big, kDepth, ui);
    Check(CornersInside(out.dst, ui), "a blit into a stale 3840x2160 size stays inside the 2560x1440 target");
    Check(out.src.x1 == 568 && out.src.y1 == 320, "the source shrinks by the same factor as the destination");
}

void TestBlitSlices() {
    const B::Blit deep{{0, 0, 0, 852, 480, 4}, {0, 0, 0, 852, 480, 1}};
    const B::Blit out = B::ClampBlit(deep, kDepth, kDepth);
    Check(out.src.z1 <= 1 && out.src.z0 == 0, "a blit of four slices from a one-slice image reads one");
}

void TestBlitWhollyOutside() {
    const B::Blit away{{900, 0, 0, 1000, 100, 1}, {0, 0, 0, 100, 100, 1}};
    const B::Blit out = B::ClampBlit(away, kDepth, kDepth);
    Check(B::Empty(out) && CornersInside(out.src, kDepth), "a blit wholly past the source copies nothing");
}

void TestCopyExtent() {
    const B::Extent inside = B::ClampCopyExtent({852, 480, 1}, {}, kDepth, {}, kDepth, true);
    Check(B::Same(inside, {852, 480, 1}), "a copy of exactly both images is kept");
    const B::Extent guest = B::ClampCopyExtent({896, 512, 1}, {}, kDepth, {}, {1920, 1080, 1}, true);
    Check(B::Same(guest, {852, 480, 1}), "a copy sized from the guest stops at the real 852x480 source");
    const B::Extent small_dst = B::ClampCopyExtent({852, 480, 1}, {}, kDepth, {}, {640, 360, 1}, true);
    Check(B::Same(small_dst, {640, 360, 1}), "a copy into a smaller real target stops at the target");
    const B::Extent blocks = B::ClampCopyExtent({64, 64, 1}, {}, {256, 256, 1}, {}, {16, 16, 1}, false);
    Check(B::Same(blocks, {64, 64, 1}), "a texel-to-block copy is measured in source texels only");
    const B::Extent offset = B::ClampCopyExtent({100, 100, 1}, {800, 470, 0}, kDepth, {}, kDepth, true);
    Check(B::Same(offset, {52, 10, 1}), "a copy from an offset keeps the part inside the source");
    const B::Extent slices = B::ClampCopyExtent({8, 8, 4}, {}, {8, 8, 2}, {}, {8, 8, 4}, true);
    Check(slices.depth == 2, "a volume copy stops at the source's slices");
}

void TestRenderArea() {
    const B::Extent area = B::AreaOf({1920, 1080, 1}, kDepth);
    Check(B::Same(area, {852, 480, 1}), "a 1920x1080 render area over the real 852x480 depth is cut to it");
    Check(B::Same(B::AreaOf({852, 480, 1}, {1920, 1080, 1}), {852, 480, 1}), "an area inside the attachment is kept");
}

void TestReports() {
    B::Counters c;
    int reported = 0;
    for (int i = 0; i < 20; ++i) {
        reported += c.ShouldReport(B::Site::UiDepthBlit) ? 1 : 0;
    }
    Check(reported == int(B::kReportsPerSite), "a site prints its first eight clamps");
    Check(c.Clamped(B::Site::UiDepthBlit) == 20, "every clamp is counted");
    Check(c.Clamped(B::Site::View) == 0, "another site's count is its own");
}

int RunSuite() {
    g_failed = 0;
    TestMipExtent();
    TestRange();
    TestBox();
    TestBlitInside();
    TestBlitSourcePast();
    TestBlitDestinationPast();
    TestBlitSlices();
    TestBlitWhollyOutside();
    TestCopyExtent();
    TestRenderArea();
    TestReports();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_IMAGE_BOUNDS_MUTANTS
    static const char* names[] = {"none",
                                  "mip ignored",
                                  "count runs past the last subresource",
                                  "base past the last subresource kept",
                                  "far edge unclamped",
                                  "negative offsets kept",
                                  "blit edges clamped without keeping the scale",
                                  "blit destination unclamped",
                                  "copy slices unclamped",
                                  "blit slices unclamped",
                                  "copy destination unclamped",
                                  "render area unclamped"};
    static_assert(std::size(names) == B::kMutants + 1);
    int survivors = 0;
    for (int m = 0; m <= B::kMutants; ++m) {
        B::g_mutant = m;
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("image bounds mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("image bounds mutants: mutant %d (%s) survived\n", m, names[m]);
            ++survivors;
        } else {
            std::printf("image bounds mutants: mutant %d (%s) caught by %d checks\n", m, names[m], found);
        }
    }
    if (survivors) return 1;
    std::printf("image bounds mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("image bounds: %d failures\n", g_failed);
        return 1;
    }
    std::printf("image bounds: all tests passed\n");
    return 0;
#endif
}
