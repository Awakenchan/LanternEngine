// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/shim/engine/dispatch_census.h"
#include <cstdio>
#include <cstring>

namespace C = BbEngine::DispatchCensus;
using u64 = std::uint64_t;

namespace {
int g_failed = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAILED: %s\n", what);
        ++g_failed;
    }
}

void TestTable() {
    C::Table table;
    C::Row* a = table.At(0x9a9cf8a8);
    C::Row* b = table.At(0x306ce628);
    Check(a && b && a != b, "two shaders get two rows");
    Check(table.At(0x9a9cf8a8) == a, "the same shader finds its row again");
    a->cycles[C::Bind] = 10;
    b->cycles[C::Bind] = 30;
    for (u64 k = 1; k <= C::kRows; ++k) table.At(0x100000 + k * 2);
    Check(table.Dropped() == 2, "a full table drops new shaders and counts them");
    Check(table.At(0x9a9cf8a8) == a && a->cycles[C::Bind] == 10, "a full table keeps the rows it has");
    std::array<C::Row, C::kTop> top;
    const std::size_t n = table.Top(top);
    Check(n == C::kTop && (top[0].key & ~1ull) == 0x306ce628 && (top[1].key & ~1ull) == 0x9a9cf8a8,
          "the top rows are the costliest first");
    table.Clear();
    Check(table.Top(top) == 0 && table.Dropped() == 0, "a cleared table is empty");
}

void TestMemo() {
    Check(C::MemoOf({false, true, true, false, true}) == C::NotMemoized, "a binding outside the memo is not memoized");
    Check(C::MemoOf({true, true, false, false, true}) == C::SameGeneration, "an unchanged registry serves the memo");
    Check(C::MemoOf({true, false, true, false, true}) == C::Revalidated, "a revalidated exact match is served");
    Check(C::MemoOf({true, false, false, true, false}) == C::First, "a first use is not a change");
    Check(C::MemoOf({true, false, false, false, false}) == C::Unregistered, "a memo whose image went is unregistered");
    Check(C::MemoOf({true, false, false, false, true}) == C::Changed, "a registered image not served changed or was not exact");
}

void TestHeld() {
    Check(C::HeldOf(0, 7) == C::HeldNone, "no GX object");
    Check(C::HeldOf(7, 7) == C::HeldSame, "the GX object holds the bound image");
    Check(C::HeldOf(8, 7) == C::HeldOther, "the GX object holds another image");
}

void TestFormat() {
    C::Row row;
    row.key = 0x9a9cf8a8 | 1;
    row.dispatches = 2;
    row.images = 2;
    row.storage = 2;
    row.cycles = {600, 400, 100, 50};
    row.memo[C::Changed] = 2;
    row.held[C::HeldSame] = 2;
    char line[512];
    C::FormatRow(line, sizeof line, row, 1.0);
    Check(std::strcmp(line, "Dispatch census cs 000000009a9cf8a8: 2 dispatches, 2 images (2 storage); us per dispatch: bind 300.0 "
                            "find image 200.0 find view 50.0 transit 25.0; binding memo: changed, not exact 2; image: held by its GX "
                            "object 2") == 0,
          "the census line reads as documented");
    char tiny[10];
    const std::size_t used = C::FormatRow(tiny, sizeof tiny, row, 1.0);
    Check(used < sizeof tiny && tiny[used] == '\0', "a short buffer is cut and terminated");
}

int RunSuite() {
    g_failed = 0;
    TestTable();
    TestMemo();
    TestHeld();
    TestFormat();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_DISPATCH_CENSUS_MUTANTS
    using C::Mutant;
    int survivors = 0;
    for (int m = 0; m < static_cast<int>(Mutant::kCount); ++m) {
        C::selected_mutant = static_cast<Mutant>(m);
        const int found = RunSuite();
        if (m == static_cast<int>(Mutant::None)) {
            if (found) {
                std::printf("dispatch census mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("dispatch census mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("dispatch census mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("dispatch census mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("dispatch census: %d failures\n", g_failed);
        return 1;
    }
    std::printf("dispatch census: all tests passed\n");
    return 0;
#endif
}
