// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "gpu/shim/engine/const_submit.h"

namespace {
namespace C = BbEngine::ConstSubmit;
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
int g_failed = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_CONST_SUBMIT_MUTANTS
        std::printf("FAILED: %s\n", what);
#else
        (void)what;
#endif
    }
}

constexpr u32 kBuffers = 24;
constexpr u32 kBufferBytes = 64;
constexpr u64 kRingWindow = 40 * kBufferBytes;
constexpr u32 kSubmissions = 300;
constexpr u32 kDrawsPerSubmission = 40;

struct Guest {
    std::vector<std::vector<u8>> buffers;
    u64 Address(u32 b) const {
        return 0x10000 + u64(b) * 0x1000;
    }
};

struct Ring {
    u64 position = 0;
    std::map<u64, std::vector<u8>> copies;
    bool Reusable(u64 at) const {
        return at + kRingWindow >= position;
    }
    u64 Copy(const std::vector<u8>& bytes) {
        const u64 at = position;
        copies[at] = bytes;
        position += bytes.size();
        while (!copies.empty() && copies.begin()->first + kRingWindow < position) copies.erase(copies.begin());
        return at;
    }
};

struct System {
    Guest guest;
    Ring ring;
    std::vector<C::Entry> entries = std::vector<C::Entry>(C::kSlots);
    C::Tally tally;
    C::Now now;
};

void Seed(System& sys, std::mt19937& rng) {
    sys.guest.buffers.assign(kBuffers, std::vector<u8>(kBufferBytes));
    for (auto& b : sys.guest.buffers)
        for (auto& v : b) v = u8(rng());
}

struct Bound {
    u64 at = 0;
    bool shared = false;
    bool checked = false;
    bool changed = false;
};

Bound Bind(System& sys, C::Mode mode, u32 b) {
    const u64 address = sys.guest.Address(b);
    const u64 size = kBufferBytes;
    C::Entry& entry = sys.entries[C::SlotOf(address, size)];
    const C::Miss miss = C::Classify(entry, address, size, sys.now, [&](u64 at) { return sys.ring.Reusable(at); });
    const C::Use use = C::Judge(mode, miss);
    sys.tally.Note(miss, use);
    Bound out;
    if (use == C::Use::Share) {
        out.at = entry.offset;
        out.shared = true;
        return out;
    }
    const auto kept = sys.ring.copies.find(entry.offset);
    const std::vector<u8> earlier = kept != sys.ring.copies.end() ? kept->second : std::vector<u8>(size, 0xee);
    out.at = sys.ring.Copy(sys.guest.buffers[b]);
    if (use == C::Use::CopyAndCheck) {
        const u64 first = C::FirstDiffering(earlier.data(), sys.ring.copies[out.at].data(), size);
        sys.tally.NoteCheck(size, first);
        out.checked = true;
        out.changed = first < size;
        return out;
    }
    C::Remember(entry, address, size, sys.now, out.at, out.at);
    return out;
}

void RunModel(C::Mode mode, bool cpu_writes_inside, u32 seed, int& shared, int& checked, int& changed) {
    std::mt19937 rng(seed);
    System sys;
    Seed(sys, rng);
    for (u32 s = 0; s < kSubmissions; ++s) {
        ++sys.now.submission;
        for (u32 w = 0; w < 3; ++w) sys.guest.buffers[rng() % kBuffers][rng() % kBufferBytes] ^= u8(1 + rng() % 255);
        std::vector<std::vector<u8>> first_seen(kBuffers);
        for (u32 d = 0; d < kDrawsPerSubmission; ++d) {
            const u32 event = rng() % 16;
            if (event == 0) {
                const u32 b = rng() % kBuffers;
                sys.guest.buffers[b][rng() % kBufferBytes] ^= 0x5a;
                ++sys.now.gpu_writes;
                first_seen[b].clear();
            } else if (event == 1 && cpu_writes_inside) {
                sys.guest.buffers[rng() % kBuffers][kBufferBytes - 1] ^= 0x11;
            } else if (event == 2) {
                for (u32 k = 0; k < 8; ++k) sys.ring.Copy(std::vector<u8>(kBufferBytes, 0x33));
            }
            const u32 b = rng() % (kBuffers / 3);
            const Bound got = Bind(sys, mode, b);
            shared += got.shared;
            checked += got.checked;
            changed += got.changed;
            const std::vector<u8>& bytes = sys.ring.copies[got.at];
            if (first_seen[b].empty()) first_seen[b] = sys.guest.buffers[b];
            if (mode == C::On) {
                Expect(bytes == first_seen[b], "a bound copy holds the guest's bytes at the submission's first copy after the last GPU write");
            } else {
                Expect(!got.shared, "compare mode never shares");
                Expect(bytes == sys.guest.buffers[b], "compare mode binds a fresh copy");
            }
        }
    }
}

void ModelRuns() {
    int shared = 0, checked = 0, changed = 0;
    for (u32 seed = 1; seed <= 5; ++seed) RunModel(C::On, false, seed, shared, checked, changed);
    Expect(shared > int(kSubmissions * kDrawsPerSubmission), "mode 1 shares bindings within submissions");
    Expect(checked == 0, "mode 1 checks nothing");
    shared = checked = changed = 0;
    for (u32 seed = 1; seed <= 5; ++seed) RunModel(C::Compare, false, seed, shared, checked, changed);
    Expect(checked > int(kSubmissions * kDrawsPerSubmission) && changed == 0, "mode 2 checks shares and finds no change without CPU writes inside a submission");
    shared = checked = changed = 0;
    for (u32 seed = 1; seed <= 5; ++seed) RunModel(C::Compare, true, seed, shared, checked, changed);
    Expect(changed > 0 && changed < checked, "mode 2 sees CPU writes inside a submission");
}

void ClassifyEdges() {
    C::Entry e;
    const auto yes = [](u64) { return true; };
    const auto no = [](u64) { return false; };
    C::Now now{5, 9};
    Expect(C::Classify(e, 0x1000, 64, now, yes) == C::Unseen, "an empty slot is unseen");
    C::Remember(e, 0x1000, 64, now, 100, 36);
    Expect(C::Classify(e, 0x1000, 64, now, yes) == C::Hit, "the same range in the same submission shares");
    Expect(e.offset == 36 && e.at == 100, "the copy's place is kept");
    Expect(C::Classify(e, 0x1000, 32, now, yes) == C::Unseen, "a shorter range is another binding");
    Expect(C::Classify(e, 0x1000, 128, now, yes) == C::Unseen, "a longer range is another binding");
    Expect(C::Classify(e, 0x1040, 64, now, yes) == C::Unseen, "another address is another binding");
    Expect(C::Classify(e, 0x1000, 64, C::Now{6, 9}, yes) == C::OtherSubmission, "a later submission copies again");
    Expect(C::Classify(e, 0x1000, 64, C::Now{5, 10}, yes) == C::GpuWrite, "a GPU write noted since copies again");
    Expect(C::Classify(e, 0x1000, 64, now, no) == C::RingMoved, "ring space no longer held copies again");
    Expect(C::Judge(C::Off, C::Hit) == C::Use::Copy, "off copies");
    Expect(C::Judge(C::On, C::Hit) == C::Use::Share, "on shares a hit");
    Expect(C::Judge(C::Compare, C::Hit) == C::Use::CopyAndCheck, "compare checks a hit");
    Expect(C::Judge(C::On, C::GpuWrite) == C::Use::Copy, "a miss copies");
    u8 a[64] = {}, b[64] = {};
    Expect(C::FirstDiffering(a, b, 64) == 64, "equal bytes do not differ");
    b[60] = 1;
    Expect(C::FirstDiffering(a, b, 64) == 60, "a late byte is found");
}

void TallyAndReport() {
    C::Tally t;
    t.Note(C::Hit, C::Use::Share);
    t.Note(C::Hit, C::Use::CopyAndCheck);
    t.Note(C::Unseen, C::Use::Copy);
    t.NoteCheck(64, 64);
    t.NoteCheck(64, 63);
    Expect(t.counts.c[C::Seen] == 3 && t.counts.c[C::Shared] == 1 && t.counts.c[C::Copied] == 2, "uses are counted");
    Expect(t.counts.c[C::Checked] == 2 && t.counts.c[C::Changed] == 1 && t.counts.c[C::ChangedBytes] == 64, "a change in the last byte is counted");
    C::Totals totals;
    C::Publish(t, totals);
    C::Counts last;
    const C::Counts w = C::Take(totals, last);
    Expect(w.c[C::Seen] == 3 && C::Take(totals, last).c[C::Seen] == 0, "takes are deltas");
    Expect(C::Suspect(C::On, C::Counts{}) == nullptr, "an empty window is not suspect");
    Expect(C::Suspect(C::Compare, w) == nullptr, "a window with one clean check is not suspect");
    C::Counts all = w;
    all.c[C::Changed] = all.c[C::Checked];
    Expect(C::Suspect(C::Compare, all) != nullptr, "every check changed is suspect");
    C::Counts none{};
    none.c[C::Seen] = 4;
    none.c[C::Why(C::Unseen)] = 4;
    Expect(C::Suspect(C::On, none) != nullptr, "no share at all is suspect");
    char line[1024];
    C::Format(line, sizeof line, C::On, w, 1.0);
    Expect(std::string(line).find("first copy in the submission 1") != std::string::npos, "the line names the reasons");
    C::FormatDifference(line, sizeof line, C::Difference{0x1000, 64, 7, 63, 1, 2});
    Expect(std::string(line).find("LANTERN_CONST_SUBMIT=0") != std::string::npos, "the difference names the switch");
    int due = 0;
    C::Tally t2;
    for (u32 i = 0; i < C::kPublishEvery; ++i) due += t2.Due();
    Expect(due == 1, "publishing is due once per batch");
}

int RunSuite() {
    g_failed = 0;
    ClassifyEdges();
    TallyAndReport();
    ModelRuns();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_CONST_SUBMIT_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= C::kMutants; ++m) {
        C::g_mutant = m;
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("const-submit mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m && !found) {
            std::printf("const-submit mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) return 1;
    std::printf("const-submit mutants: all %d caught\n", C::kMutants);
    return 0;
#else
    if (RunSuite()) {
        std::printf("const-submit: %d checks failed\n", g_failed);
        return 1;
    }
    std::printf("const-submit: all tests passed\n");
    return 0;
#endif
}
