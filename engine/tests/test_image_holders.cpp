// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "gpu/shim/engine/image_holders.h"

namespace {
namespace IH = BbEngine::ImageHolders;
using u64 = std::uint64_t;

int failures = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
#ifndef LANTERN_IMAGE_HOLDERS_MUTANTS
        std::printf("FAIL: %s\n", what);
#else
        (void)what;
#endif
        ++failures;
    }
}

IH::Freed SceneDepth() {
    IH::Freed f;
    f.uid = 4242;
    f.slot = 17;
    f.width = 852;
    f.height = 480;
    f.format = "D32SfloatS8Uint";
    f.guest = 0x105bc38000;
    f.AddImage(0x1cd07ed0);
    f.AddView(0x2000);
    f.AddView(0x2001);
    return f;
}

struct ViewCache {
    struct Entry {
        u64 image;
        u64 uid;
        u64 view;
    };
    std::vector<Entry> entries;
    bool Query(const IH::Freed& f, char* detail, std::size_t size) const {
        for (const auto& e : entries) {
            if (f.IsUid(e.uid) || f.HasImage(e.image) || f.HasView(e.view)) {
                std::snprintf(detail, size, "view %#llx", static_cast<unsigned long long>(e.view));
                return true;
            }
        }
        return false;
    }
};

void TestSwitch() {
    Expect(!IH::Enabled(nullptr), "LANTERN_IMAGE_HOLDERS unset: off");
    Expect(!IH::Enabled("0"), "LANTERN_IMAGE_HOLDERS=0: off");
    Expect(!IH::Enabled("2"), "LANTERN_IMAGE_HOLDERS=2: off");
    Expect(!IH::Enabled("11"), "LANTERN_IMAGE_HOLDERS=11: off");
    Expect(IH::Enabled("1"), "LANTERN_IMAGE_HOLDERS=1: on");
}

void TestMatches() {
    const IH::Freed f = SceneDepth();
    Expect(f.IsUid(4242) && !f.IsUid(4243) && !f.IsUid(0), "the uid matches only itself");
    Expect(f.HasImage(0x1cd07ed0) && !f.HasImage(0x1cd07ed1) && !f.HasImage(0), "the VkImage matches only itself");
    Expect(f.HasView(0x2001) && !f.HasView(0x2002) && !f.HasView(0), "each view of the image matches");
    Expect(f.IsSlot(17, 4242) && f.IsSlot(17, 0) && !f.IsSlot(17, 99) && !f.IsSlot(18, 4242),
           "a slot matches with its uid or none, not another image's uid");
    IH::Freed none;
    Expect(!none.IsUid(0) && !none.IsSlot(IH::kNoSlot, 0), "an empty record matches nothing");
    IH::Freed many;
    for (u64 v = 1; v <= 40; ++v) many.AddView(v);
    Expect(many.view_count == IH::kViews, "views past the limit are dropped, not overflowed");
}

void TestCheckFindsHolders() {
    IH::Registry registry;
    ViewCache by_uid{{{0x999, 4242, 0x7000}}};
    ViewCache by_view{{{0x999, 1, 0x2001}}};
    ViewCache by_image{{{0x1cd07ed0, 2, 0x7001}}};
    ViewCache clean{{{0x999, 3, 0x7002}}};
    registry.Add("view-cache uid", [&](const IH::Freed& f, char* d, std::size_t n) { return by_uid.Query(f, d, n); });
    registry.Add("view-cache view", [&](const IH::Freed& f, char* d, std::size_t n) { return by_view.Query(f, d, n); });
    registry.Add("view-cache image", [&](const IH::Freed& f, char* d, std::size_t n) { return by_image.Query(f, d, n); });
    registry.Add("clean", [&](const IH::Freed& f, char* d, std::size_t n) { return clean.Query(f, d, n); });
    std::vector<std::string> lines;
    const auto found = registry.Check(SceneDepth(), [&](const char* line) { lines.emplace_back(line); });
    Expect(found == 3, "three holders still refer to the freed image");
    Expect(lines.size() == 3, "one line per holder found");
    Expect(!lines.empty() &&
               lines[0] == "Image holders: freed image 4242 852x480 D32SfloatS8Uint guest 0x105bc38000 still held by "
                           "view-cache uid (view 0x7000)",
           "the line names the image, its size, format, guest address, holder and detail");
    Expect(registry.Held("view-cache view") == 1 && registry.Held("clean") == 0, "each holder keeps its count");
    Expect(registry.Checked() == 1, "every freed image is counted");
}

void TestRemove() {
    IH::Registry registry;
    const auto id = registry.Add("gone", [](const IH::Freed&, char*, std::size_t) { return true; });
    registry.Add("kept", [](const IH::Freed&, char*, std::size_t) { return false; });
    registry.Remove(id);
    registry.Remove(0);
    int lines = 0;
    registry.Check(SceneDepth(), [&](const char*) { ++lines; });
    Expect(lines == 0 && registry.Count() == 1, "a removed holder is not asked again");
}

void TestReport() {
    IH::Registry registry;
    registry.Add("scene-targets", [](const IH::Freed& f, char*, std::size_t) { return f.uid == 4242; });
    int printed = 0;
    std::string last;
    const auto print = [&](const char* line) {
        ++printed;
        last = line;
    };
    Expect(!registry.Report(40000, print), "no report before any freed image");
    registry.Check(SceneDepth(), [](const char*) {});
    Expect(!registry.Report(10000, print), "no report before 30 s");
    Expect(registry.Report(31000, print), "a report after 30 s");
    Expect(last == "Image holders (LANTERN_IMAGE_HOLDERS=1): 1 freed images checked, 1 still held; scene-targets 1",
           "the report gives the checks and the count per holder");
    registry.Check(SceneDepth(), [](const char*) {});
    Expect(!registry.Report(45000, print), "the next report waits another 30 s");
    Expect(registry.Report(61000, print), "and comes after it");
    Expect(!registry.Report(95000, print), "nothing new, no report");
    Expect(printed == 2, "two reports in all");
}

void TestRegistration() {
    const auto before = IH::Global().Count();
    {
        IH::Registration off{false, "off", [](const IH::Freed&, char*, std::size_t) { return true; }};
        Expect(IH::Global().Count() == before, "switched off, a holder does not register");
        IH::Registration on{true, "on", [](const IH::Freed&, char*, std::size_t) { return true; }};
        Expect(IH::Global().Count() == before + 1, "switched on, it does");
        IH::Registration moved{std::move(on)};
        Expect(IH::Global().Count() == before + 1, "a moved registration stays one");
    }
    Expect(IH::Global().Count() == before, "a destroyed holder leaves the registry");
}

int RunSuite() {
    failures = 0;
    TestSwitch();
    TestMatches();
    TestCheckFindsHolders();
    TestRemove();
    TestReport();
    TestRegistration();
    return failures;
}

}

int main() {
#ifdef LANTERN_IMAGE_HOLDERS_MUTANTS
    int survivors = 0;
    for (int m = 0; m < int(IH::Mutant::kCount); ++m) {
        IH::selected_mutant = static_cast<IH::Mutant>(m);
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("image holders mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("image holders mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("image holders mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("image holders mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("image holders: %d failures\n", failures);
        return 1;
    }
    std::printf("image holders: all tests passed\n");
    return 0;
#endif
}
