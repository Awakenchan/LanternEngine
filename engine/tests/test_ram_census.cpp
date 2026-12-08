// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>

#include "gpu/shim/engine/ram_census.h"

namespace {
namespace Census = BbEngine::RamCensus;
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

void TestWindow() {
    Expect(Census::ImportWindowBytes(nullptr) == MiB(16), "unset: 16 MiB windows, only what the GPU uses");
    Expect(Census::ImportWindowBytes("") == MiB(16), "empty: 16 MiB");
    Expect(Census::ImportWindowBytes("256") == MiB(256), "256: whole chunks as before");
    Expect(Census::ImportWindowBytes("16") == MiB(16), "16 MiB windows");
    Expect(Census::ImportWindowBytes("64") == MiB(64), "64 MiB windows");
    Expect(Census::ImportWindowBytes("128") == MiB(128), "128 MiB windows");
    Expect(Census::ImportWindowBytes("8") == MiB(16), "below 16: the default");
    Expect(Census::ImportWindowBytes("48") == MiB(16), "not a power of two: the default");
    Expect(Census::ImportWindowBytes("512") == MiB(16), "above 256: the default");
    Expect(Census::ImportWindowBytes("16x") == MiB(16), "junk: the default");
    Expect(Census::WindowCount(MiB(5056), MiB(256)) == 20, "5056 MiB in 256 MiB windows: 20");
    Expect(Census::WindowCount(MiB(16384), MiB(16)) == 1024, "the largest pool in 16 MiB windows fits 1024 slots");
}

void TestOnce() {
    Census::PoolPages pool(MiB(64));
    Census::Tally t;
    Census::AddWorkingSetPage(pool, t, 0);
    Census::AddWorkingSetPage(pool, t, 4096);
    Census::AddWorkingSetPage(pool, t, 0);
    Census::Finish(pool, t);
    Expect(t.seen_ws == 3 * 4096, "three working set entries seen");
    Expect(t.once_ws == 2 * 4096, "two pages once");
    Expect(Census::Twice(t) == 4096, "a page seen through two views counts twice once");
    Expect(t.once_total == 2 * 4096, "RAM holds two pages");
}

void TestPinned() {
    Census::PoolPages pool(MiB(64));
    Census::Tally t;
    Census::AddWorkingSetPage(pool, t, MiB(1));
    Census::AddPinned(pool, t, 0, MiB(16));
    Census::AddPinned(pool, t, MiB(32), MiB(16));
    Census::Finish(pool, t);
    Expect(t.pinned == MiB(32), "two 16 MiB windows pinned");
    Expect(t.pinned_outside_ws == MiB(32) - 4096, "the page in the working set is not pinned twice");
    Expect(t.once_total == MiB(32), "RAM holds the pinned windows once");
}

void TestEdges() {
    Census::PoolPages pool(MiB(1));
    Census::Tally t;
    Census::AddWorkingSetPage(pool, t, MiB(2));
    Census::AddPinned(pool, t, MiB(1) - 4096, MiB(4));
    Census::Finish(pool, t);
    Expect(t.once_ws == 0, "a page past the pool is not counted");
    Expect(t.once_total == 4096, "a pinned range stops at the pool's end");
    Census::PoolPages empty(0);
    Census::Tally e;
    Census::AddWorkingSetPage(empty, e, 0);
    Census::Finish(empty, e);
    Expect(e.once_total == 0 && e.seen_ws == 4096, "no pool: nothing counted once");
}
}

int main() {
    TestWindow();
    TestOnce();
    TestPinned();
    TestEdges();
    if (failures) {
        std::printf("ram census: %d failures\n", failures);
        return 1;
    }
    std::printf("ram census: ok\n");
    return 0;
}
