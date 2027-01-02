// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "gpu/shim/engine/free_trace.h"

namespace {
namespace FT = BbEngine::FreeTrace;
using u64 = std::uint64_t;

int failures = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

void TestSwitch() {
    Expect(!FT::Enabled(nullptr), "BB_FREE_TRACE unset: off");
    Expect(!FT::Enabled("0"), "BB_FREE_TRACE=0: off");
    Expect(!FT::Enabled("2"), "BB_FREE_TRACE=2: off");
    Expect(!FT::Enabled("10"), "BB_FREE_TRACE=10: off");
    Expect(FT::Enabled("1"), "BB_FREE_TRACE=1: on");
}

void TestDisabledRecordsNothing() {
    FT::Trace trace{false};
    trace.Note(FT::Path::StagingLarge, FT::Kind::Free, 5, 0x1000, 0x1000, 0, 7, 3);
    Expect(trace.Total(FT::Path::StagingLarge) == 0, "off: nothing recorded");
    Expect(trace.Snapshot(FT::Path::StagingLarge).empty(), "off: an empty ring");
    int lines = 0;
    const u64 marked = FT::Report(trace, 0x1800, 9, [](const FT::Entry&) { return FT::Resolved{}; },
                                  [&](const char*) { ++lines; });
    Expect(marked == 0 && lines == 0, "off: the device-lost report prints nothing");
}

void TestRingPerPathAndOrder() {
    FT::Trace trace{true};
    for (u64 i = 0; i < 100; ++i) {
        trace.Note(FT::Path::Promotions, FT::Kind::Rebind, static_cast<std::uint32_t>(i), 0x10000 * i, 0x10000, 0, 0, i);
    }
    trace.Note(FT::Path::StagingRing, FT::Kind::Trim, 7, 0x5000, 0x1000, 0, 0, 1);
    const auto promotions = trace.Snapshot(FT::Path::Promotions);
    Expect(trace.Total(FT::Path::Promotions) == 100, "every promotion counted");
    Expect(promotions.size() == FT::kPerPath, "a path keeps its last 64");
    Expect(!promotions.empty() && promotions.front().frame == 36, "the oldest kept is the 37th");
    Expect(!promotions.empty() && promotions.back().frame == 99, "the newest is last");
    bool ordered = true;
    for (std::size_t i = 1; i < promotions.size(); ++i) {
        ordered &= promotions[i].seq > promotions[i - 1].seq;
    }
    Expect(ordered, "a path's entries oldest first");
    const auto staging = trace.Snapshot(FT::Path::StagingRing);
    Expect(staging.size() == 1 && staging[0].kind == FT::Kind::Trim, "a busy path does not push out another path");
}

void TestMerge() {
    FT::Trace trace{true};
    trace.Note(FT::Path::Promotions, FT::Kind::Rebind, 3, 0x800000000, 0x10000, 0x1000000, 0x9, 10);
    trace.Note(FT::Path::Promotions, FT::Kind::Rebind, 3, 0x800010000, 0x10000, 0x1010000, 0x9, 11);
    trace.Note(FT::Path::Promotions, FT::Kind::Rebind, 3, 0x800020000, 0x10000, 0x1020000, 0xa, 11);
    trace.Note(FT::Path::Promotions, FT::Kind::Rebind, 4, 0x800030000, 0x10000, 0x1030000, 0xa, 12);
    trace.Note(FT::Path::Promotions, FT::Kind::Rebind, 4, 0x800050000, 0x10000, 0x1050000, 0xa, 12);
    const auto entries = trace.Snapshot(FT::Path::Promotions);
    Expect(trace.Total(FT::Path::Promotions) == 5, "merged events still counted one by one");
    Expect(entries.size() == 4, "a run of one frame and memory merges, another memory, frame or a gap does not");
    Expect(!entries.empty() && entries[0].size == 0x20000 && entries[0].tick == 11, "the merged run grows");
    Expect(!entries.empty() && FT::MarkFor(entries[0].gpu, entries[0].size, 0x800018000) == FT::Mark::Covers,
           "the merged run covers its second block");
}

void TestMarks() {
    Expect(FT::MarkFor(0x1000, 0x1000, 0x1000) == FT::Mark::Covers, "the first byte is covered");
    Expect(FT::MarkFor(0x1000, 0x1000, 0x1fff) == FT::Mark::Covers, "the last byte is covered");
    Expect(FT::MarkFor(0x1000, 0x1000, 0x2000) == FT::Mark::Touches, "the byte past the end touches");
    Expect(FT::MarkFor(0x10000, 0x1000, 0xf000) == FT::Mark::Touches, "the page before touches");
    Expect(FT::MarkFor(0x10000, 0x1000, 0x12000) == FT::Mark::Near, "a page further is near, not touching");
    Expect(FT::MarkFor(0x10000, 0x1000, 0x10000 + 0x1000 + (u64(1) << 20)) == FT::Mark::None,
           "past a MiB is not marked");
    Expect(FT::MarkFor(0x10000, 0, 0x10000) == FT::Mark::None, "an empty range marks nothing");
    Expect(FT::MarkFor(0, 0x1000, 0x800) == FT::Mark::Covers, "a range at zero");
}

void TestDeviceLostReport() {
    FT::Trace trace{true};
    const u64 depth = 0x24a566000, depth_size = 0x230000, fault = depth + depth_size + 0x4000;
    trace.Note(FT::Path::StagingLarge, FT::Kind::Free, 100, 0, 0x4000000, 0, 0xabc, 40);
    trace.Note(FT::Path::VramCleanup, FT::Kind::Free, 120, 0, 0x4000000, 0, 0xdef, 50);
    trace.Note(FT::Path::Promotions, FT::Kind::Rebind, 130, 0x800000000, 0x10000, 0x105cdb8000, 0x1, 60);
    trace.Note(FT::Path::TextureRegions, FT::Kind::Free, 140, 0, 0x50000, 0x105b288000, 0x77, 70);
    std::vector<std::string> lines;
    const u64 marked = FT::Report(
        trace, fault, 200,
        [&](const FT::Entry& e) {
            if (e.handle == 0xabc) {
                return FT::Resolved{depth + depth_size, 0x4000000, true};
            }
            if (e.handle == 0x77) {
                return FT::Resolved{fault + 0x800000, 0x50000, true};
            }
            return FT::Resolved{};
        },
        [&](const char* line) { lines.emplace_back(line); });
    Expect(marked == 1, "only the freed staging buffer after the image is marked");
    int covers = 0, unknown = 0, headers = 0;
    for (const auto& line : lines) {
        covers += line.find("COVERS") != std::string::npos;
        unknown += line.find("(unknown)") != std::string::npos;
        headers += line.find("free trace ") != std::string::npos;
    }
    Expect(covers == 1, "one COVERS line");
    Expect(unknown == 1, "the chunk without a known address says so");
    Expect(headers == int(FT::kPaths), "every path has a header line");
    bool staging_line = false;
    for (const auto& line : lines) {
        staging_line |= line.find("COVERS frame 100 staging-large free") != std::string::npos;
    }
    Expect(staging_line, "the marked line names the frame, path and kind");
}

void TestImagePath() {
    Expect(std::string(FT::PathName(FT::Path::ImageFree)) == "image-free", "the image path is named image-free");
    Expect(std::string(FT::KindName(FT::Kind::Unregister)) == "unregister", "an unregistered image says so");
    Expect(std::string(FT::KindName(FT::Kind::Reclaim)) == "reclaim", "a destroyed image says reclaim");
    FT::Trace trace{true};
    const u64 depth = 0x1cd07ed0, memory = 0x2a0000c0;
    trace.Note(FT::Path::ImageFree, FT::Kind::Unregister, 50, 0, 0x230000, 0x105bc38000, depth, 7, 4242, memory, 0x10000);
    trace.Note(FT::Path::ImageFree, FT::Kind::Reclaim, 82, 0, 0x230000, 0x105bc38000, depth, 9, 4242, memory, 0x10000);
    for (u64 i = 0; i < 200; ++i) {
        trace.Note(FT::Path::ImageFree, FT::Kind::Reclaim, 100 + static_cast<std::uint32_t>(i), 0, 0x1000,
                   0x2000000 + i * 0x1000, 0x5000 + i, 20 + i, 9000 + i, 0x700, i * 0x1000);
    }
    const auto entries = trace.Snapshot(FT::Path::ImageFree);
    Expect(entries.size() == 202, "the image path keeps more than 64 frees");
    Expect(!entries.empty() && entries[0].uid == 4242 && entries[0].memory == memory && entries[0].offset == 0x10000,
           "an image free keeps its uid and device memory range");
    Expect(entries.size() > 1 && entries[1].kind == FT::Kind::Reclaim && entries[1].frame == 82,
           "the unregister and the reclaim of one image are two entries");
    const u64 fault = 0x2c94ee000;
    std::vector<std::string> lines;
    const u64 marked = FT::Report(
        trace, fault, 300,
        [&](const FT::Entry& e) {
            if (e.handle == depth) {
                return FT::Resolved{0x2c93a7000, 0x230000, true};
            }
            return FT::Resolved{};
        },
        [&](const char* line) { lines.emplace_back(line); });
    Expect(marked == 2, "both entries of the freed depth cover the fault");
    int image_lines = 0, covers = 0;
    bool uid_line = false;
    for (const auto& line : lines) {
        image_lines += line.find(" image-free ") != std::string::npos;
        covers += line.find("COVERS") != std::string::npos;
        uid_line |= line.find("COVERS frame 82 image-free reclaim") != std::string::npos &&
                    line.find("uid 4242 memory 0x2a0000c0+0x10000") != std::string::npos;
    }
    Expect(covers == 2, "the unregister and the reclaim are marked");
    Expect(uid_line, "the marked reclaim line names the uid and memory");
    Expect(image_lines == int(FT::kPerPath) + 2, "the image path prints its last 64 and the older marked ones");
}

int RunSuite() {
    failures = 0;
    TestSwitch();
    TestDisabledRecordsNothing();
    TestRingPerPathAndOrder();
    TestMerge();
    TestMarks();
    TestDeviceLostReport();
    TestImagePath();
    return failures;
}

}

int main() {
#ifdef LANTERN_FREE_TRACE_MUTANTS
    int survivors = 0;
    for (int m = 0; m < int(FT::Mutant::kCount); ++m) {
        FT::selected_mutant = static_cast<FT::Mutant>(m);
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("free trace mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("free trace mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("free trace mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("free trace mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("free trace: %d failures\n", failures);
        return 1;
    }
    std::printf("free trace: all tests passed\n");
    return 0;
#endif
}
