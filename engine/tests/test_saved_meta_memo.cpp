// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

#include "gpu/shim/engine/saved_meta_memo.h"

namespace {
namespace M = BbEngine::SavedMetaMemo;
using Bytes = std::vector<std::uint8_t>;

int g_failed = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_SAVED_META_MEMO_MUTANTS
        std::printf("  failed: %s\n", what);
#else
        (void)what;
#endif
    }
}

std::unordered_map<std::string, Bytes> Folder() {
    return {{"0x0000000000000011.meta", {1, 2, 3}},
            {"0x0000000000000022.meta", {4}},
            {"g_0x0000000000000033.key", {9, 9}},
            {"0x0000000000000011_0.spv", {7}},
            {".meta", {5}}};
}

void TestUnseededReadsDisk() {
    M::Memo memo;
    Bytes out{8};
    Expect(memo.Find("0x0000000000000011", out) == M::Answer::Disk, "an unseeded memo sends every read to the disk");
    memo.Hold("0x0000000000000011", out.data(), out.size());
    Expect(memo.Find("0x0000000000000011", out) == M::Answer::Disk, "a write before the seed does not make the memo answer");
    Expect(memo.Size() == 0, "a write before the seed is not kept");
}

void TestSeedKeepsMetasOnly() {
    M::Memo memo;
    memo.Seed(Folder(), true);
    Expect(memo.Size() == 2, "only the .meta files are kept");
    Bytes out;
    Expect(memo.Find("0x0000000000000011", out) == M::Answer::Held && out == Bytes{1, 2, 3},
           "a saved record is answered from memory with its bytes");
    Expect(memo.Find("0x0000000000000033", out) == M::Answer::Missing, "a key file is not a record");
    Expect(out.empty(), "a missing record leaves no bytes");
    Expect(memo.Find("0x0000000000000099", out) == M::Answer::Missing, "a name the folder did not hold is known missing");
    Expect(memo.Bytes() == 4, "the kept bytes are counted");
}

void TestIncompleteSeedReadsDisk() {
    M::Memo memo;
    memo.Seed(Folder(), false);
    Bytes out;
    Expect(memo.Find("0x0000000000000011", out) == M::Answer::Disk, "a seed that missed files sends reads to the disk");
    Expect(memo.Find("0x0000000000000099", out) == M::Answer::Disk, "a seed that missed files never claims a record is missing");
    Expect(!memo.Complete(), "an incomplete seed is not complete");
}

void TestWritesAndRemovals() {
    M::Memo memo;
    memo.Seed(Folder(), true);
    const Bytes fresh{6, 6};
    memo.Hold("0x0000000000000099", fresh.data(), fresh.size());
    Bytes out;
    Expect(memo.Find("0x0000000000000099", out) == M::Answer::Held && out == fresh, "a record saved in play is answered");
    memo.Hold("0x0000000000000011", fresh.data(), fresh.size());
    Expect(memo.Find("0x0000000000000011", out) == M::Answer::Held && out == fresh, "a record saved again replaces the old bytes");
    memo.Drop("0x0000000000000022");
    Expect(memo.Find("0x0000000000000022", out) == M::Answer::Missing, "a removed record is missing");
}

void TestCleared() {
    M::Memo memo;
    memo.Cleared();
    Bytes out;
    Expect(memo.Complete(), "a cleared folder is known whole");
    Expect(memo.Find("0x0000000000000011", out) == M::Answer::Missing, "a cleared folder holds no record");
    const Bytes fresh{3};
    memo.Hold("0x0000000000000011", fresh.data(), fresh.size());
    Expect(memo.Find("0x0000000000000011", out) == M::Answer::Held, "a record saved after the clear is answered");
}

void TestWindow() {
    M::Window window;
    M::Counts done;
    double seconds = 0.0;
    Expect(!M::Roll(window, 5'000'000'000ull, done, seconds), "a closed window prints nothing");
    M::Note(window, 1'000'000'000ull, M::Answer::Held, 0);
    M::Note(window, 1'100'000'000ull, M::Answer::Missing, 0);
    M::Note(window, 1'200'000'000ull, M::Answer::Disk, 8'000'000ull);
    M::Note(window, 1'300'000'000ull, M::Answer::Disk, 2'000'000ull);
    Expect(!M::Roll(window, 1'900'000'000ull, done, seconds), "a window under a second keeps counting");
    Expect(M::Roll(window, 2'500'000'000ull, done, seconds), "a window of a second or more prints");
    Expect(done.held == 1 && done.missing == 1 && done.disk == 2, "the window counts each answer");
    Expect(done.disk_ns == 10'000'000ull && done.longest_disk_ns == 8'000'000ull, "the window adds disk time and keeps the longest read");
    Expect(seconds > 1.49 && seconds < 1.51, "the window says how long it ran");
    Expect(!window.open, "a printed window starts again");
    const std::string line = M::Line(done, seconds, true);
    Expect(line.find("2 files read from disk in 10.0 ms (longest 8.0 ms)") != std::string::npos, "the line names the disk reads");
    Expect(line.find("LANTERN_CACHE_META_MEMORY=1") != std::string::npos, "the line names the switch");
    Expect(!line.empty() && line.back() == '\n', "the line ends with a newline");
}

int RunSuite() {
    g_failed = 0;
    TestUnseededReadsDisk();
    TestSeedKeepsMetasOnly();
    TestIncompleteSeedReadsDisk();
    TestWritesAndRemovals();
    TestCleared();
    TestWindow();
    return g_failed;
}

}

int main() {
#ifdef LANTERN_SAVED_META_MEMO_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= M::kMutants; ++m) {
        M::g_mutant = m;
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("saved meta memo mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("saved meta memo mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("saved meta memo mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("saved meta memo mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("saved meta memo: %d failures\n", g_failed);
        return 1;
    }
    std::printf("saved meta memo: all tests passed\n");
    return 0;
#endif
}
