// SPDX-License-Identifier: GPL-3.0-or-later
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <set>
#include <thread>
#include <vector>

#include "gpu/shim/engine/presolve.h"

namespace {
namespace P = BbEngine::Presolve;
using u64 = std::uint64_t;
using u32 = std::uint32_t;
int g_failed = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_PRESOLVE_MUTANTS
        std::printf("FAILED: %s\n", what);
#else
        (void)what;
#endif
    }
}

void ReaderThreadsRule() {
    Expect(P::ReaderThreads(4) == 0, "no reader below 8 hardware threads");
    Expect(P::ReaderThreads(7) == 0, "no reader at 7 hardware threads");
    Expect(P::ReaderThreads(8) == 1, "one reader at 8 hardware threads");
    Expect(P::ReaderThreads(32) == 1, "one reader at 32 hardware threads");
}

void Keys() {
    const u64 key = P::KeyOf(P::Sampler, ~0ull);
    Expect(P::KindOf(key) == P::Sampler, "a key's top byte is its kind, whatever the cache key's top byte");
    Expect((key & P::kKeyMask) == P::kKeyMask, "the cache key's low 56 bits are kept");
    Expect(P::KeyOf(P::Sampler, 5) != P::KeyOf(P::Sampler, 6), "different cache keys stay different");
}

void SinkBounds() {
    P::Sink sink;
    for (u32 i = 0; i < P::kMost + 3; ++i) sink.Add(P::Sampler, i, i + 100);
    Expect(sink.n == P::kMost, "the sink keeps kMost entries");
    Expect(sink.lost == 3, "entries past kMost are counted lost");
    Expect(sink.Entries().size() == P::kMost, "Entries spans what was kept");
    Expect(sink.e[P::kMost - 1].answer == P::kMost - 1 + 100, "the last kept entry is the kMost-th added");
    sink.Clear();
    Expect(sink.n == 0 && sink.lost == 0, "Clear empties the sink and its lost count");
}

void SlotsAndWindow() {
    const u64 consumed = 3 * P::kPacketAlign * 1000;
    std::set<u32> slots;
    for (u64 k = 0; k < P::kSlots; ++k) slots.insert(P::SlotOf(consumed + k * P::kPacketAlign));
    Expect(slots.size() == P::kSlots, "packet starts inside one window have distinct record slots");
    Expect(P::InWindow(consumed, consumed), "stage B's own packet is in the window");
    Expect(P::InWindow(consumed + P::kWindowBytes - P::kPacketAlign, consumed), "the window's last packet start is in it");
    Expect(!P::InWindow(consumed + P::kWindowBytes, consumed), "a packet one window ahead is not");
    Expect(!P::InWindow(consumed - P::kPacketAlign, consumed), "a packet stage B passed is not");
    Expect(P::IdOf(0) != 0, "the first packet's id is not the empty pin");
}

void PinAfterTakeFails() {
    P::PinGate gate;
    Expect(!gate.Take(640), "a take with no reader pinned does not wait");
    Expect(!gate.TryPin(640), "the reader cannot pin a packet stage B took");
    Expect(!gate.TryPin(576), "nor one before it");
    Expect(gate.TryPin(704), "it can pin the next one");
    gate.Unpin();
}

void TakeWaitsForThePin() {
    P::PinGate gate;
    std::atomic<u64> inside{0};
    std::atomic<bool> taking{false};
    const u64 position = 64 * 77;
    Expect(gate.TryPin(position), "the reader pins a packet stage B has not taken");
    std::thread reader([&] {
        inside.store(position, std::memory_order_seq_cst);
        while (!taking.load(std::memory_order_seq_cst)) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        inside.store(0, std::memory_order_seq_cst);
        gate.Unpin();
    });
    while (inside.load(std::memory_order_seq_cst) != position) std::this_thread::yield();
    taking.store(true, std::memory_order_seq_cst);
    const bool waited = gate.Take(position);
    Expect(inside.load(std::memory_order_seq_cst) != position, "a take returns only once the reader let the packet go");
    Expect(waited, "a take that met the pin says it waited");
    reader.join();
}

struct Shared {
    std::atomic<u64> a{0}, b{0}, id{0};
};

void PinStress() {
    P::PinGate gate;
    constexpr u64 kPackets = 200000;
    std::vector<Shared> records(P::kSlots);
    std::atomic<u64> consumed{0};
    std::atomic<u64> torn{0}, matched{0}, pinned{0};
    std::thread reader([&] {
        u64 at = 0;
        while (at < kPackets * P::kPacketAlign) {
            const u64 now = consumed.load(std::memory_order_acquire);
            if (at < now) at = now;
            if (!P::InWindow(at, now)) {
                std::this_thread::yield();
                continue;
            }
            if (!gate.TryPin(at)) {
                at += P::kPacketAlign;
                continue;
            }
            pinned.fetch_add(1, std::memory_order_relaxed);
            Shared& r = records[P::SlotOf(at)];
            r.a.store(at, std::memory_order_relaxed);
            for (int spin = 0; spin < 32; ++spin) std::atomic_signal_fence(std::memory_order_seq_cst);
            r.b.store(at, std::memory_order_relaxed);
            r.id.store(P::IdOf(at), std::memory_order_relaxed);
            gate.Unpin();
            at += P::kPacketAlign;
        }
    });
    for (u64 k = 0; k < kPackets; ++k) {
        const u64 at = k * P::kPacketAlign;
        gate.Take(at);
        const Shared& r = records[P::SlotOf(at)];
        if (r.id.load(std::memory_order_relaxed) == P::IdOf(at)) {
            matched.fetch_add(1, std::memory_order_relaxed);
            if (r.a.load(std::memory_order_relaxed) != at || r.b.load(std::memory_order_relaxed) != at) {
                torn.fetch_add(1, std::memory_order_relaxed);
            }
        }
        consumed.store(at + P::kPacketAlign, std::memory_order_release);
    }
    reader.join();
    Expect(torn.load() == 0, "stage B never reads a record the reader is still writing");
    Expect(pinned.load() > 0, "the reader pinned packets in the stress run");
}

void Classes() {
    Expect(P::Classify(false, 0, 7, false) == P::ReaderOnly, "a key stage B did not look up is the reader's only");
    Expect(P::Classify(true, 7, 7, true) == P::Equal, "the same identity is equal, written or not");
    Expect(P::Classify(true, 7, 0, true) == P::NotMade, "the reader's miss with a write since is not made yet");
    Expect(P::Classify(true, 7, 0, false) == P::Missed, "the reader's miss with no write since is missed");
    Expect(P::Classify(true, 7, 8, true) == P::Changed, "another identity with a write since is changed since");
    Expect(P::Classify(true, 7, 8, false) == P::Different, "another identity with no write since is different");
    Expect(P::Bad(P::Missed) && P::Bad(P::Different), "missed and different are the faults");
    Expect(!P::Bad(P::Equal) && !P::Bad(P::NotMade) && !P::Bad(P::Changed) && !P::Bad(P::ReaderOnly),
           "the other classes are not");
}

void LastAnswerStands() {
    const std::array<P::Entry, 3> entries = {{{P::KeyOf(P::Sampler, 1), 10}, {P::KeyOf(P::Sampler, 2), 20},
                                              {P::KeyOf(P::Sampler, 1), 11}}};
    const P::Entry* e = P::LastFor(entries, P::KeyOf(P::Sampler, 1));
    Expect(e && e->answer == 11, "the draw's last answer for a key stands");
    Expect(P::LastFor(entries, P::KeyOf(P::Sampler, 3)) == nullptr, "a key not looked up has no answer");
}

P::Record MakeRecord(u64 position, std::initializer_list<P::Entry> entries, u64 writes) {
    P::Record r;
    r.id = P::IdOf(position);
    r.writes[P::Sampler] = writes;
    for (const P::Entry& e : entries) r.sink.Add(P::KindOf(e.key), e.key, e.answer);
    return r;
}

void CompareDraws() {
    const u64 position = 64 * 9;
    const auto key = [](u64 k) { return P::KeyOf(P::Sampler, k); };
    const auto no_write = [](P::Kind, u64) { return false; };
    {
        P::Tally tally;
        const P::Record record = MakeRecord(position, {{key(1), 5}, {key(2), 6}, {key(3), 0}}, 40);
        const std::array<P::Entry, 3> stage_b = {{{key(1), 5}, {key(2), 6}, {key(3), 9}}};
        const P::DrawResult r = P::CompareDraw(stage_b, record, P::IdOf(position), no_write, tally);
        const P::Counts c = P::Read(tally);
        Expect(r.compared, "a draw with a record and answers on both sides is compared");
        Expect(r.bad && r.what == P::Missed && r.stage_b_answer == 9, "the reader's miss with no write is reported");
        Expect(c.classes[P::Sampler][P::Equal] == 2 && c.classes[P::Sampler][P::Missed] == 1, "classes counted per entry");
        Expect(P::Checked(c) == 3 && P::Differ(c) == 1, "checked and differ count the entries");
    }
    {
        P::Tally tally;
        const P::Record record = MakeRecord(position, {{key(1), 5}, {key(4), 7}}, 40);
        const std::array<P::Entry, 1> stage_b = {{{key(1), 6}}};
        const auto written = [](P::Kind, u64 writes) { return writes != 41; };
        const P::DrawResult r = P::CompareDraw(stage_b, record, P::IdOf(position), written, tally);
        const P::Counts c = P::Read(tally);
        Expect(!r.bad, "a changed answer after a write is not a fault");
        Expect(c.classes[P::Sampler][P::Changed] == 1 && c.classes[P::Sampler][P::ReaderOnly] == 1,
               "changed since and the reader's only");
        Expect(P::Differ(c) == 0 && P::Checked(c) == 1, "the reader's only entries are not checked");
    }
    {
        P::Tally tally;
        const P::Record record = MakeRecord(position + 64, {{key(1), 5}}, 40);
        const std::array<P::Entry, 1> stage_b = {{{key(1), 5}}};
        const P::DrawResult r = P::CompareDraw(stage_b, record, P::IdOf(position), no_write, tally);
        Expect(!r.compared && P::Read(tally).no_record == 1, "another packet's record is no record");
    }
    {
        P::Tally tally;
        const P::Record record = MakeRecord(position, {{key(1), 5}}, 40);
        const std::array<P::Entry, 1> stage_b = {{{key(1), 8}}};
        const P::DrawResult r = P::CompareDraw(stage_b, record, P::IdOf(position), no_write, tally);
        Expect(r.bad && r.what == P::Different && P::Differ(P::Read(tally)) == 1, "a different identity is a fault");
    }
}

void Report() {
    P::Tally tally;
    P::Bump(tally.taken, 10);
    char line[1024];
    P::Format(line, sizeof line, P::Read(tally), P::On);
    Expect(std::strstr(line, "INSTRUMENT SUSPECT") != nullptr, "takes with nothing looked at are suspect");
    P::Bump(tally.looked, 10);
    P::Format(line, sizeof line, P::Read(tally), P::On);
    Expect(std::strstr(line, "INSTRUMENT SUSPECT") == nullptr, "looked and taken is not suspect in mode 1");
    P::Format(line, sizeof line, P::Read(tally), P::Compare);
    Expect(std::strstr(line, "INSTRUMENT SUSPECT") != nullptr, "looked and never compared is suspect in mode 2");
    P::Bump(tally.compared, 2);
    P::Bump(tally.classes[P::Sampler][P::Equal], 4);
    P::Format(line, sizeof line, P::Read(tally), P::Compare);
    Expect(std::strstr(line, "INSTRUMENT SUSPECT") == nullptr && std::strstr(line, "checked 4, differ 0") != nullptr,
           "a compared run with equal answers is reported");
    P::DrawResult bad;
    bad.bad = true;
    bad.what = P::Different;
    bad.reader = {P::KeyOf(P::Sampler, 0xabc), 3};
    bad.stage_b_answer = 4;
    P::FormatDifference(line, sizeof line, bad, 128);
    Expect(std::strstr(line, "samplers key 0x00000000000abc") != nullptr && std::strstr(line, "different") != nullptr,
           "the difference names the kind, the key and the class");
}

int RunSuite() {
    g_failed = 0;
    ReaderThreadsRule();
    Keys();
    SinkBounds();
    SlotsAndWindow();
    PinAfterTakeFails();
    TakeWaitsForThePin();
    PinStress();
    Classes();
    LastAnswerStands();
    CompareDraws();
    Report();
    return g_failed;
}

}

int main() {
#ifdef LANTERN_PRESOLVE_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= P::kMutants; ++m) {
        P::g_mutant = m;
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("presolve mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m && !found) {
            std::printf("presolve mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) return 1;
    std::printf("presolve mutants: all %d caught\n", P::kMutants);
    return 0;
#else
    if (RunSuite()) {
        std::printf("presolve: %d checks failed\n", g_failed);
        return 1;
    }
    std::printf("presolve: all tests passed\n");
    return 0;
#endif
}
