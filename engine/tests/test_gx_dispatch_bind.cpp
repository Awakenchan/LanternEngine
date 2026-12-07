// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/gx_dispatch_bind.h"
#include <cstdio>
#include <cstring>

namespace D = BbEngine::GxDispatchBind;
using u64 = std::uint64_t;

namespace {
int g_failed = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAILED: %s\n", what);
        ++g_failed;
    }
}

D::Facts Held(D::Mode mode) {
    D::Facts f;
    f.mode = mode;
    f.compute = true;
    f.memoizable = true;
    f.registered = true;
    f.held_uid = 42;
    f.found_uid = 42;
    return f;
}

void TestDecide() {
    Check(D::Decide(Held(D::On)) == D::Path::ByObject, "a dispatch image its GX object still holds is served by object");
    D::Facts f = Held(D::On);
    f.memo_served = true;
    Check(D::Decide(f) == D::Path::Memo, "the old memo keeps what it serves");
    f = Held(D::On);
    f.compute = false;
    Check(D::Decide(f) == D::Path::NotCompute, "draws are left to the texture lanes");
    Check(D::Decide(Held(D::Off)) == D::Path::NotTried, "off tries nothing");
    f = Held(D::On);
    f.taken_off = true;
    Check(D::Decide(f) == D::Path::NotTried, "after the take-off nothing is tried");
    f = Held(D::On);
    f.first = true;
    Check(D::Decide(f) == D::Path::NoMemo, "a first use has no image to keep");
    f = Held(D::On);
    f.memoizable = false;
    Check(D::Decide(f) == D::Path::NoMemo, "a mip override is never served");
    f = Held(D::On);
    f.registered = false;
    Check(D::Decide(f) == D::Path::Unregistered, "an image that went is never served");
    f = Held(D::On);
    f.held_uid = 0;
    Check(D::Decide(f) == D::Path::NoObject, "without a GX object the lookup runs");
    f = Held(D::On);
    f.held_uid = 43;
    Check(D::Decide(f) == D::Path::OtherObject, "a GX object holding another image sends the binding to the lookup");
}

void TestAction() {
    Check(D::ActionOf(D::Path::Memo, D::On, 1) == D::Action::Serve, "the memo serves");
    Check(D::ActionOf(D::Path::NoObject, D::On, 1) == D::Action::Lookup, "a miss looks up");
    Check(D::ActionOf(D::Path::ByObject, D::Compare, 1) == D::Action::Check, "=2 checks every by-object binding");
    Check(D::ActionOf(D::Path::ByObject, D::On, 1) == D::Action::Serve, "=1 serves");
    Check(D::ActionOf(D::Path::ByObject, D::On, 0) == D::Action::Check &&
              D::ActionOf(D::Path::ByObject, D::On, D::kSampleEvery) == D::Action::Check,
          "=1 checks one in kSampleEvery");
}

void TestSame() {
    Check(D::Same(5, 42, 5, 42), "same image and uid are the same");
    Check(!D::Same(5, 42, 6, 42), "another image differs");
    Check(!D::Same(5, 42, 5, 43), "the slot reused by another image differs");
}

void TestFormat() {
    D::Counts c;
    c.served = 10;
    c.checked = 3;
    c.paths[static_cast<int>(D::Path::ByObject)] = 13;
    c.paths[static_cast<int>(D::Path::NoObject)] = 2;
    char line[512];
    D::FormatLine(line, sizeof line, 2, false, c);
    Check(std::strcmp(line, "Dispatch binds by GX object (LANTERN_GX_DISPATCH_BIND=2): 10 served by GX object, 3 checked against the "
                            "lookup, 0 differ; paths: by GX object 13, no GX object 2") == 0,
          "the line reads as documented");
}

void TestWhyUnchecked() {
    D::Counts c;
    Check(std::strcmp(D::WhyUnchecked(c), "no dispatch bound an image") == 0, "nothing bound");
    c.paths[static_cast<int>(D::Path::Memo)] = 1500;
    Check(std::strcmp(D::WhyUnchecked(c), "every binding served by the binding memo") == 0,
          "the 22:48 window: every compute binding served by the memo");
    c.paths[static_cast<int>(D::Path::NoMemo)] = 1;
    Check(std::strcmp(D::WhyUnchecked(c), "every binding served by the binding memo, apart from first uses") == 0,
          "a first use is never the step's case");
    c.paths[static_cast<int>(D::Path::Unregistered)] = 2;
    Check(std::strcmp(D::WhyUnchecked(c), "no binding reached the GX object path") == 0, "tries that fell back are named");
    D::Counts firsts;
    firsts.paths[static_cast<int>(D::Path::NoMemo)] = 3;
    Check(std::strcmp(D::WhyUnchecked(firsts), "every binding a first use") == 0, "only first uses");
    c.paths[static_cast<int>(D::Path::ByObject)] = 4;
    Check(D::WhyUnchecked(c) == nullptr, "bindings by object with no checks yet: no reason given");
    c.checked = 4;
    Check(D::WhyUnchecked(c) == nullptr, "checked: nothing to explain");
}

int RunSuite() {
    g_failed = 0;
    TestDecide();
    TestAction();
    TestSame();
    TestFormat();
    TestWhyUnchecked();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_GX_DISPATCH_BIND_MUTANTS
    using D::Mutant;
    int survivors = 0;
    for (int m = 0; m < static_cast<int>(Mutant::kCount); ++m) {
        D::selected_mutant = static_cast<Mutant>(m);
        const int found = RunSuite();
        if (m == static_cast<int>(Mutant::None)) {
            if (found) {
                std::printf("gx dispatch bind mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("gx dispatch bind mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("gx dispatch bind mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("gx dispatch bind mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("gx dispatch bind: %d failures\n", g_failed);
        return 1;
    }
    std::printf("gx dispatch bind: all tests passed\n");
    return 0;
#endif
}
