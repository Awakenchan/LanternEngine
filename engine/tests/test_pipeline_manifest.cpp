// SPDX-License-Identifier: GPL-3.0-or-later
#include "video_core/renderer_vulkan/pipeline_manifest_rules.h"
#include <cstdio>
#include <string>
#include <algorithm>
#include <vector>

namespace M = Vulkan::PipelineManifest;

namespace {
int g_failed = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAILED: %s\n", what);
        ++g_failed;
    }
}

std::string Name(char kind, unsigned long long n) {
    char text[M::kNameChars + 1];
    std::snprintf(text, sizeof(text), "%c_0x%016llx", kind, n);
    return text;
}

void TestNames() {
    Check(M::ValidName(Name('g', 0x1234)), "a graphics key name");
    Check(M::ValidName(Name('c', 0xabcdef)), "a compute key name");
    Check(!M::ValidName("g_0x00000000000000AB"), "upper-case hex is not a key name");
    Check(!M::ValidName("x_0x0000000000000001"), "another prefix is not a key name");
    Check(!M::ValidName("g_0x001"), "a short name is not a key name");
}

void TestReadWrite() {
    M::Book book;
    book.run = 7;
    book.entries[Name('g', 1)] = {3, 7, 4};
    book.entries[Name('c', 2)] = {1, 2, M::kNoOrder};
    const std::string text = M::Write(book);
    M::Book back;
    Check(M::Read(text, back), "a written book reads back");
    Check(back.run == 7 && back.entries.size() == 2, "its run and entries");
    Check(back.entries[Name('g', 1)].uses == 3 && back.entries[Name('g', 1)].last_run == 7, "an entry's numbers");
    Check(back.entries[Name('g', 1)].order == 4 && back.entries[Name('c', 2)].order == M::kNoOrder,
          "an entry's place in its start's order reads back");
    std::string crlf;
    for (char c : text) {
        if (c == '\n') crlf += '\r';
        crlf += c;
    }
    M::Book windows;
    Check(M::Read(crlf, windows) && windows.entries.size() == 2, "line ends with carriage returns read too");
    M::Book bad;
    Check(!M::Read("other header\nrun 1\n", bad), "another header is refused");
    Check(!M::Read(std::string(M::kHeader), bad), "a header without a run is refused");
    Check(!M::Read(std::string(M::kHeader) + "\nrun 2\n" + Name('g', 1) + " 1 3 0\n", bad),
          "an entry from a later run than the file's is refused");
    Check(!M::Read(std::string(M::kHeader) + "\nrun 2\n" + Name('g', 1) + " 1\n", bad), "a short entry is refused");
    Check(!M::Read(std::string(M::kHeader) + "\nrun 2\n" + Name('g', 1) + " 1 1 0\n" + Name('g', 1) + " 1 1 0\n", bad),
          "a repeated entry is refused");
    Check(!M::Read(std::string(M::kHeader) + "\nrun x\n", bad), "a run that is not a number is refused");
    M::Book old;
    Check(M::Read(std::string(M::kHeaderV1) + "\nrun 3\n" + Name('g', 1) + " 2 3\n", old) &&
              old.entries[Name('g', 1)].uses == 2 && old.entries[Name('g', 1)].order == M::kNoOrder,
          "a first-version file reads, its entries without a place");
    Check(!M::Read(std::string(M::kHeaderV1) + "\nrun 3\n" + Name('g', 1) + " 2 3 0\n", bad),
          "a first-version entry with four fields is refused");
    Check(!M::Read(std::string(M::kHeader) + "\nrun 3\n" + Name('g', 1) + " 2 3\n", bad),
          "an entry without its place is refused");
    M::Book empty;
    Check(M::Read(std::string(M::kHeader) + "\nrun 0\n", empty) && empty.entries.empty(), "an empty book reads");
}

void TestPlan() {
    M::Book book;
    book.run = 20;
    book.entries[Name('g', 1)] = {5, 20, 0};
    book.entries[Name('g', 2)] = {1, 4, 0};
    book.entries[Name('g', 3)] = {1, 5, 0};
    book.entries[Name('g', 9)] = {1, 20, 1};
    const std::vector<std::string> names = {Name('g', 1), Name('g', 2), Name('g', 3), Name('g', 4), "profile"};
    const M::Plan plan = M::MakePlan(book, names);
    Check(plan.run == 21 && book.run == 21, "the plan is the next start");
    Check(plan.drop.contains(Name('g', 2)), "a pipeline no draw took for 17 starts is left out");
    Check(!plan.drop.contains(Name('g', 3)), "one no draw took for 16 starts is kept");
    Check(!plan.drop.contains(Name('g', 1)), "one the last start took is kept");
    Check(!plan.drop.contains(Name('g', 4)) && plan.adopted == 1, "a cached pipeline without a record is kept");
    Check(book.entries.contains(Name('g', 4)) && book.entries[Name('g', 4)].last_run == 20,
          "it is recorded as taken by the last start");
    Check(book.entries[Name('g', 4)].order == M::kNoOrder, "without a place in that start's order");
    Check(!book.entries.contains(Name('g', 9)), "a record whose pipeline is no longer cached goes");
    Check(!book.entries.contains(Name('g', 2)), "a left-out pipeline's record goes");
    Check(!plan.drop.contains("profile") && !book.entries.contains("profile"), "other blobs are left alone");
    Check(plan.kept == 3 && plan.idle == 1, "the counts");

    M::Book fresh;
    const M::Plan first = M::MakePlan(fresh, {Name('g', 1)});
    Check(first.run == 1 && first.drop.empty() && first.adopted == 1, "the first start keeps everything");
}

void TestCap() {
    M::Book book;
    book.run = 3;
    std::vector<std::string> names;
    for (std::size_t i = 0; i < M::kMaxEntries + 2; ++i) {
        names.push_back(Name('g', i));
        book.entries[names.back()] = {1, i < 2 ? 1u : 3u, 0};
    }
    const M::Plan plan = M::MakePlan(book, names);
    Check(plan.over_cap == 2 && plan.kept == M::kMaxEntries, "past the cap the excess is left out");
    Check(plan.drop.contains(Name('g', 0)) && plan.drop.contains(Name('g', 1)), "the least recently taken go first");
    Check(!plan.drop.contains(Name('g', 2)), "a recent one stays");
}

void TestTake() {
    M::Book book;
    book.run = 4;
    book.entries[Name('g', 1)] = {2, 3, 0};
    Check(!M::Take(book, Name('g', 1)), "a recorded pipeline is not new");
    Check(book.entries[Name('g', 1)].uses == 3 && book.entries[Name('g', 1)].last_run == 4, "taking it counts this start");
    M::Take(book, Name('g', 1));
    Check(book.entries[Name('g', 1)].uses == 3, "a second take in the same start counts once");
    Check(M::Take(book, Name('c', 5)), "an unrecorded pipeline is new");
    Check(book.entries[Name('c', 5)].uses == 1 && book.entries[Name('c', 5)].last_run == 4, "a new pipeline's record");
    M::Book zero;
    M::Take(zero, Name('g', 7));
    Check(zero.entries[Name('g', 7)].uses == 1, "a new pipeline counts in start 0 too");
    Check(!M::Take(book, "junk") && !book.entries.contains("junk"), "a bad name is not recorded");

    M::Book run;
    run.run = 9;
    run.entries[Name('g', 1)] = {1, 8, 5};
    M::Take(run, Name('g', 2));
    M::Take(run, Name('g', 1));
    M::Take(run, Name('g', 2));
    Check(run.entries[Name('g', 2)].order == 0 && run.entries[Name('g', 1)].order == 1,
          "each pipeline's place is the order of its first take in this start");
}

void TestOrder() {
    M::Book book;
    book.run = 6;
    book.entries[Name('g', 1)] = {4, 5, 2};
    book.entries[Name('g', 2)] = {4, 5, 0};
    book.entries[Name('g', 3)] = {1, 3, 0};
    book.entries[Name('g', 4)] = {1, 4, 7};
    book.entries[Name('g', 5)] = {1, 5, M::kNoOrder};
    book.entries[Name('g', 6)] = {1, 5, 1};
    std::vector<std::string> names = {Name('g', 3), Name('g', 7), Name('g', 1), Name('g', 4),
                                      Name('g', 5), Name('g', 2), Name('g', 6)};
    M::Order(book, names);
    const std::vector<std::string> want = {Name('g', 2), Name('g', 6), Name('g', 1), Name('g', 5),
                                           Name('g', 4), Name('g', 3), Name('g', 7)};
    Check(names == want, "the last start's first, in the order its draws took them, then older ones the "
                         "most recent first, then unrecorded");
    Check(names.front() == Name('g', 2), "the last start's first pipeline is built first");
    Check(std::find(names.begin(), names.end(), Name('g', 4)) <
              std::find(names.begin(), names.end(), Name('g', 3)),
          "a start's pipelines before an older start's");
}

int RunSuite() {
    g_failed = 0;
    TestNames();
    TestReadWrite();
    TestPlan();
    TestCap();
    TestTake();
    TestOrder();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_PIPELINE_MANIFEST_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= M::kMutants; ++m) {
        M::g_mutant = m;
        const int found = RunSuite();
        if (m == 0) {
            if (found) {
                std::printf("pipeline manifest mutants: the unmutated run failed %d checks\n", found);
                return 1;
            }
        } else if (!found) {
            std::printf("pipeline manifest mutants: mutant %d survived\n", m);
            ++survivors;
        } else {
            std::printf("pipeline manifest mutants: mutant %d caught by %d checks\n", m, found);
        }
    }
    if (survivors) return 1;
    std::printf("pipeline manifest mutants: every mutant caught\n");
    return 0;
#else
    if (RunSuite()) {
        std::printf("pipeline manifest: %d failures\n", g_failed);
        return 1;
    }
    std::printf("pipeline manifest: all tests passed\n");
    return 0;
#endif
}
