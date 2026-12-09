// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>
#include <string>
#include <vector>

#include "gpu/shim/engine/vram_targets.h"

namespace {
namespace Targets = BbEngine::VramTargets;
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

Targets::Item Target(u64 address, unsigned w, unsigned h, unsigned format, u64 mib, bool idle = false) {
    Targets::Item item;
    item.address = address;
    item.width = w;
    item.height = h;
    item.format = format;
    item.bytes = MiB(mib);
    item.bound_as_target = true;
    item.attachment_usage = true;
    item.idle = idle;
    return item;
}

Targets::Item Texture(u64 address, u64 mib, bool uncompressed) {
    Targets::Item item;
    item.address = address;
    item.width = 512;
    item.height = 512;
    item.format = 9;
    item.bytes = MiB(mib);
    item.attachment_usage = uncompressed;
    item.idle = true;
    return item;
}

std::string Name(unsigned format) {
    return format == 1 ? "RGBA16F" : format == 2 ? "RGBA8" : format == 3 ? "D32S8" : "other";
}

void TestKinds() {
    std::vector<Targets::Item> items = {Target(0x1000, 1920, 1080, 1, 16), Texture(0x9000, 4, true),
                                        Texture(0xa000, 2, false), Texture(0xb000, 3, true)};
    const auto c = Targets::Count(items);
    Expect(c.count[0] == 1 && c.bytes[0] == MiB(16), "a bound target counts as a target");
    Expect(c.count[1] == 2 && c.bytes[1] == MiB(7), "an uncompressed texture never bound as a target is apart");
    Expect(c.count[2] == 1 && c.bytes[2] == MiB(2), "a compressed texture is apart");
    Expect(c.idle_targets == 0, "idle textures are not idle targets");
    Expect(c.duplicate_images == 0, "textures at other addresses are no duplicates");
}

void TestDuplicates() {
    std::vector<Targets::Item> items = {Target(0x1000, 1920, 1080, 1, 16), Target(0x1000, 1280, 720, 2, 4),
                                        Target(0x1000, 960, 540, 2, 2), Target(0x2000, 1920, 1080, 3, 12),
                                        Texture(0x2000, 8, true)};
    const auto c = Targets::Count(items);
    Expect(c.duplicate_images == 2, "two more targets at one address");
    Expect(c.duplicate_bytes == MiB(6), "the largest at an address is the one kept, the others count");
}

void TestIdleAndSizes() {
    std::vector<Targets::Item> items = {Target(0x1000, 1920, 1080, 1, 16, true), Target(0x2000, 1920, 1080, 1, 16),
                                        Target(0x3000, 640, 360, 2, 1), Target(0x4000, 1280, 720, 3, 8, true)};
    items[0].extra_copies = MiB(16);
    auto c = Targets::Count(items);
    Expect(c.idle_targets == 2 && c.idle_target_bytes == MiB(24), "idle targets counted with their bytes");
    Expect(c.extra_copy_bytes == MiB(16), "extra sample-count copies counted");
    Expect(c.sizes.size() == 3, "one group per size and format");
    Expect(!c.sizes.empty() && c.sizes[0].width == 1920 && c.sizes[0].count == 2 && c.sizes[0].bytes == MiB(32),
           "the largest group first");
    const std::string line = Targets::Format(c, Name);
    Expect(Has(line, "targets (bound as colour or depth) 4 images 41 MiB, 24 MiB of them not used for 10 s (2 images)"),
           "the line gives the targets and the idle ones");
    Expect(Has(line, "targets by size: 1920x1080 RGBA16F x2 32 MiB, 1280x720 D32S8 x1 8 MiB, 640x360 RGBA8 x1 1 MiB"),
           "sizes largest first with their format");
    Expect(Has(line, "extra sample-count copies 16 MiB"), "the line gives the extra copies");
}

int RunSuite() {
    failures = 0;
    TestKinds();
    TestDuplicates();
    TestIdleAndSizes();
    return failures;
}
}

int main() {
#ifdef LANTERN_VRAM_TARGETS_MUTANTS
    int survivors = 0;
    for (int m = 0; m < static_cast<int>(Targets::Mutant::kCount); ++m) {
        Targets::selected_mutant = static_cast<Targets::Mutant>(m);
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("vram targets mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("vram targets mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("vram targets mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("vram targets mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("vram targets: %d failures\n", failures);
        return 1;
    }
    std::printf("vram targets: all tests passed\n");
    return 0;
#endif
}
