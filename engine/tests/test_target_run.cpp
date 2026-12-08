// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "gpu/shim/engine/target_run.h"

namespace {
namespace R = BbEngine::TargetRun;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
int g_failed = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_TARGET_RUN_MUTANTS
        std::printf("FAILED: %s\n", what);
#else
        (void)what;
#endif
    }
}

constexpr u32 kColorWords = 15;
constexpr u32 kDepthWords = 6;
constexpr u32 kSteps = 4000;
constexpr u32 kSeeds = 6;

struct Regs {
    u32 mrt_mask = 0x3;
    u32 color_control = 1;
    u32 target_mask = 0xffffffffu;
    u32 depth_control = 1;
    u32 extents[R::kSlots] = {};
    u32 cb[R::kColorSlots][kColorWords] = {};
    u32 db[kDepthWords] = {};

    u32 Colors() const {
        return std::min<u32>(std::bit_width(mrt_mask & 0xffu), R::kColorSlots);
    }
    bool DepthUsed() const {
        return (depth_control & 1) != 0 && db[0] != 0;
    }
    bool ColorUsed(u32 cb_slot) const {
        return color_control != 0 && cb[cb_slot][0] != 0 && ((target_mask >> (4 * cb_slot)) & 0xf) && ((mrt_mask >> cb_slot) & 1);
    }
};

struct Image {
    u64 uid = 0;
    R::Slot slot;
};

struct Registry {
    u64 generation = 1;
    u64 next_uid = 100;
    std::map<std::vector<u32>, Image> images;

    static std::vector<u32> KeyOf(const u32* words, u32 count, u32 extent, u32 tag) {
        std::vector<u32> key(words, words + count);
        key.push_back(extent);
        key.push_back(tag);
        return key;
    }
    R::Slot Make(const std::vector<u32>& key) {
        R::Slot s;
        s.present = true;
        s.uid = next_uid++;
        s.format = key[1] & 0xff;
        s.width = (key[key.size() - 2] & 0xffff) + 1;
        s.height = (key[key.size() - 2] >> 16) + 1;
        s.depth = 1;
        s.base_level = key[2] & 3;
        s.levels = 1;
        s.base_layer = key[3] & 3;
        s.layers = 1;
        return s;
    }
    R::Slot Find(const std::vector<u32>& key) {
        auto it = images.find(key);
        if (it == images.end()) {
            ++generation;
            it = images.emplace(key, Image{0, Make(key)}).first;
            it->second.uid = it->second.slot.uid;
        }
        return it->second.slot;
    }
    const R::Slot* Peek(const std::vector<u32>& key) const {
        const auto it = images.find(key);
        return it == images.end() ? nullptr : &it->second.slot;
    }
};

R::Answer FullLookup(const Regs& regs, Registry& registry, const R::Answer& before) {
    R::Answer out = before;
    for (u32 cb = 0; cb < regs.Colors(); ++cb) {
        out.slots[cb] = regs.ColorUsed(cb) ? registry.Find(Registry::KeyOf(regs.cb[cb], kColorWords, regs.extents[cb], 1)) : R::Slot{};
    }
    out.slots[R::kDepthSlot] =
        regs.DepthUsed() ? registry.Find(Registry::KeyOf(regs.db, kDepthWords, regs.extents[R::kDepthSlot], 2)) : R::Slot{};
    return out;
}

bool SameAnswer(const R::Answer& a, const R::Answer& b, u32 colors) {
    return R::Differences(a, b, colors).slots == 0;
}

struct Inputs {
    R::Header header;
    std::array<R::Part, 3> parts{};
    u32 count = 0;
    std::span<const R::Part> Span() const {
        return std::span<const R::Part>(parts.data(), count);
    }
};

void BuildInputs(const Regs& regs, Inputs& in) {
    in.header = {};
    in.header.mrt_mask = regs.mrt_mask;
    in.header.color_control = regs.color_control;
    in.header.target_mask = regs.target_mask;
    in.header.depth_control = regs.depth_control;
    const u32 colors = regs.Colors();
    for (u32 cb = 0; cb < colors; ++cb) in.header.extents[cb] = regs.extents[cb];
    const bool depth = (regs.depth_control & 1) != 0;
    in.header.depth_used = depth;
    if (depth) in.header.extents[R::kDepthSlot] = regs.extents[R::kDepthSlot];
    in.count = 0;
    in.parts[in.count++] = {&in.header, sizeof in.header};
    in.parts[in.count++] = {regs.cb, u32(colors * kColorWords * sizeof(u32))};
    if (depth) in.parts[in.count++] = {regs.db, u32(sizeof regs.db)};
}

struct System {
    Regs regs;
    Registry registry;
    R::Saved saved;
    R::Tally tally;
    R::Answer current;
    bool memo_on = true;
};

void Draw(System& sys, R::Mode mode, int& shared, int& checked, const char* what) {
    Inputs in;
    BuildInputs(sys.regs, in);
    const R::Miss miss = R::Classify(sys.saved, in.Span(), sys.registry.generation, sys.memo_on);
    const R::Use use = R::Judge(mode, miss);
    sys.tally.Note(miss, use);
    const u32 colors = sys.regs.Colors();
    if (use == R::Use::Share) {
        ++shared;
    } else {
        const R::Answer before = sys.current;
        const u64 generation = sys.registry.generation;
        sys.current = FullLookup(sys.regs, sys.registry, sys.current);
        if (use == R::Use::LookupAndCheck) {
            ++checked;
            const R::Contrast contrast = R::Differences(before, sys.current, colors);
            sys.tally.NoteCheck(contrast);
            Expect(contrast.slots == 0, "a checked share agrees with the full lookup");
        }
        R::Settle(sys.saved, in.Span(), sys.memo_on, generation, sys.registry.generation);
    }
    Registry probe = sys.registry;
    const R::Answer truth = FullLookup(sys.regs, probe, sys.current);
    Expect(probe.generation == sys.registry.generation, "the reference made no image the draw did not");
    Expect(SameAnswer(sys.current, truth, colors), what);
}

void Mutate(System& sys, std::mt19937& rng) {
    Regs& r = sys.regs;
    sys.memo_on = true;
    const u32 kind = rng() % 14;
    const u32 slot = rng() % R::kColorSlots;
    switch (kind) {
    case 0:
    case 1:
    case 2:
        break;
    case 3:
        r.cb[slot][rng() % kColorWords] ^= 1u << (rng() % 8);
        break;
    case 4:
        r.cb[slot][kColorWords - 1] ^= 0x10;
        break;
    case 5:
        r.extents[rng() % R::kSlots] ^= 1u << (rng() % 12);
        break;
    case 6:
        r.mrt_mask = 1u + (rng() % 0xffu);
        break;
    case 7:
        r.depth_control ^= 1;
        break;
    case 8:
        r.db[rng() % kDepthWords] ^= 1u << (rng() % 8);
        break;
    case 9:
        ++sys.registry.generation;
        break;
    case 10: {
        const std::vector<u32> key = Registry::KeyOf(r.cb[slot], kColorWords, r.extents[slot], 1);
        if (sys.registry.images.erase(key)) ++sys.registry.generation;
        break;
    }
    case 11: {
        const std::vector<u32> key = Registry::KeyOf(r.cb[slot], kColorWords, r.extents[slot], 1);
        const auto it = sys.registry.images.find(key);
        if (it != sys.registry.images.end() && slot < r.Colors() && r.ColorUsed(slot)) {
            it->second.slot.uid = sys.registry.next_uid++;
            sys.current.slots[slot] = it->second.slot;
            R::Drop(sys.saved, R::Rebound);
        }
        break;
    }
    case 12:
        r.target_mask ^= 0xfu << (4 * slot);
        break;
    case 13:
        sys.memo_on = (rng() % 2) != 0;
        break;
    }
}

void Seed(System& sys, std::mt19937& rng) {
    for (u32 cb = 0; cb < R::kColorSlots; ++cb) {
        for (u32 w = 0; w < kColorWords; ++w) sys.regs.cb[cb][w] = 1 + (rng() % 4);
        sys.regs.extents[cb] = 0x00ff00ff;
    }
    for (u32 w = 0; w < kDepthWords; ++w) sys.regs.db[w] = 1 + (rng() % 4);
    sys.regs.extents[R::kDepthSlot] = 0x00ff00ff;
}

void ModelRuns() {
    for (const R::Mode mode : {R::On, R::Compare}) {
        int shared_all = 0, checked_all = 0;
        for (u32 seed = 1; seed <= kSeeds; ++seed) {
            std::mt19937 rng(seed * 7919u + u32(mode));
            System sys;
            Seed(sys, rng);
            int shared = 0, checked = 0;
            for (u32 step = 0; step < kSteps; ++step) {
                Mutate(sys, rng);
                Draw(sys, mode, shared, checked, mode == R::On ? "a shared answer is the full lookup's" : "compare mode keeps the full lookup's answer");
            }
            shared_all += shared;
            checked_all += checked;
        }
        if (mode == R::On) {
            Expect(shared_all > int(kSteps / 2), "the model shares draws in mode 1");
            Expect(checked_all == 0, "mode 1 checks nothing");
        } else {
            Expect(shared_all == 0, "mode 2 never shares");
            Expect(checked_all > int(kSteps / 2), "mode 2 checks the draws it would share");
        }
    }
}

void RebindWithoutGeneration() {
    System sys;
    std::mt19937 rng(3);
    Seed(sys, rng);
    int shared = 0, checked = 0;
    Draw(sys, R::On, shared, checked, "first draw");
    Draw(sys, R::On, shared, checked, "second draw settles after the first made its images");
    Draw(sys, R::On, shared, checked, "third draw shares");
    Expect(shared == 1, "a draw that made images is not shared, the next one is");
    const std::vector<u32> key = Registry::KeyOf(sys.regs.cb[0], kColorWords, sys.regs.extents[0], 1);
    auto& image = sys.registry.images.at(key);
    image.slot.uid = sys.registry.next_uid++;
    sys.current.slots[0] = image.slot;
    R::Drop(sys.saved, R::Rebound);
    Inputs in;
    BuildInputs(sys.regs, in);
    Expect(R::Classify(sys.saved, in.Span(), sys.registry.generation, true) == R::Rebound, "a rebind ends the run");
    Draw(sys, R::On, shared, checked, "after a rebind the draw looks up");
}

void ClassifyEdges() {
    R::Saved saved;
    u32 words[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    u32 more[4] = {9, 10, 11, 12};
    R::Part parts[2] = {{words, sizeof words}, {more, sizeof more}};
    const std::span<const R::Part> span(parts, 2);
    Expect(R::Classify(saved, span, 5, true) == R::First, "nothing saved is a first use");
    Expect(R::Classify(saved, span, 5, false) == R::MemoOff, "memo off is reported before anything");
    Expect(R::Remember(saved, span, 5), "the inputs fit");
    Expect(R::Classify(saved, span, 5, true) == R::Hit, "the same inputs and generation share");
    Expect(R::Classify(saved, span, 5, false) == R::MemoOff, "memo off never shares");
    Expect(R::Classify(saved, span, 6, true) == R::Generation, "another registry generation does not share");
    words[7] ^= 1;
    Expect(R::Classify(saved, span, 5, true) == R::Inputs, "a change in the second half of a part is seen");
    words[7] ^= 1;
    more[3] ^= 1;
    Expect(R::Classify(saved, span, 5, true) == R::Inputs, "a change in the last part is seen");
    more[3] ^= 1;
    Expect(R::Classify(saved, span.first(1), 5, true) == R::Inputs, "fewer parts do not share");
    R::Part shorter[2] = {{words, sizeof words - 4}, {more, sizeof more + 4}};
    Expect(R::Classify(saved, std::span<const R::Part>(shorter, 2), 5, true) == R::Inputs, "other part sizes do not share");
    R::Drop(saved, R::Rebound);
    Expect(R::Classify(saved, span, 5, true) == R::Rebound, "a dropped run says why");
    R::Settle(saved, span, true, 5, 5);
    Expect(R::Classify(saved, span, 5, true) == R::Hit, "a settled lookup shares");
    R::Settle(saved, span, true, 5, 6);
    Expect(R::Classify(saved, span, 6, true) == R::Generation, "a lookup that moved the registry is not remembered");
    R::Settle(saved, span, false, 6, 6);
    Expect(R::Classify(saved, span, 6, true) == R::MemoOff, "a lookup with the memo off is not remembered");
    static u32 big[R::kMaxBytes / 4 + 1] = {};
    R::Part too_large[1] = {{big, sizeof big}};
    Expect(!R::Remember(saved, std::span<const R::Part>(too_large, 1), 6), "inputs over the saved size are refused");
    Expect(R::Classify(saved, std::span<const R::Part>(too_large, 1), 6, true) == R::TooLarge, "and say so");
}

void JudgeTable() {
    Expect(R::Judge(R::Off, R::Hit) == R::Use::Lookup, "off looks up");
    Expect(R::Judge(R::On, R::Hit) == R::Use::Share, "on shares a hit");
    Expect(R::Judge(R::Compare, R::Hit) == R::Use::LookupAndCheck, "compare checks a hit");
    Expect(R::Judge(R::On, R::Inputs) == R::Use::Lookup, "a miss looks up");
    Expect(R::Judge(R::Compare, R::Generation) == R::Use::Lookup, "a compare miss looks up without a check");
}

R::Slot SampleSlot() {
    R::Slot s;
    s.present = true;
    s.uid = 42;
    s.format = 97;
    s.width = 1920;
    s.height = 1080;
    s.depth = 1;
    s.base_level = 0;
    s.levels = 1;
    s.base_layer = 0;
    s.layers = 1;
    return s;
}

void CompareFields() {
    R::Answer a, b;
    for (u32 s = 0; s < R::kSlots; ++s) a.slots[s] = b.slots[s] = SampleSlot();
    Expect(R::Differences(a, b, 8).slots == 0, "equal answers do not differ");
    const auto one = [&](auto change, R::u8 field, const char* what) {
        R::Answer c = b;
        change(c.slots[2]);
        const R::Contrast k = R::Differences(a, c, 8);
        Expect(k.slots == (1u << 2) && k.fields[2] == field, what);
    };
    one([](R::Slot& s) { s.uid = 43; }, R::FieldIdentity, "another image is seen");
    one([](R::Slot& s) { s.format = 98; }, R::FieldFormat, "another format is seen");
    one([](R::Slot& s) { s.height = 540; }, R::FieldExtent, "another height is seen");
    one([](R::Slot& s) { s.depth = 6; }, R::FieldExtent, "another depth is seen");
    one([](R::Slot& s) { s.base_layer = 3; }, R::FieldView, "another layer is seen");
    one([](R::Slot& s) { s.levels = 2; }, R::FieldView, "another level count is seen");
    one([](R::Slot& s) { s.present = false; }, R::FieldPresence, "a missing target is seen");
    R::Answer last = b;
    last.slots[4].uid = 7;
    Expect(R::Differences(a, last, 5).slots == (1u << 4), "the last used colour slot is compared");
    Expect(R::Differences(a, last, 4).slots == 0, "slots past the pass's colours are not compared");
    R::Answer depth = b;
    depth.slots[R::kDepthSlot].format = 1;
    Expect(R::Differences(a, depth, 0).slots == (1u << R::kDepthSlot), "depth is compared with no colours");
    R::Answer none_a, none_b;
    Expect(R::Differences(none_a, none_b, 8).slots == 0, "two empty slots agree");
    none_b.slots[1].uid = 9;
    Expect(R::Differences(none_a, none_b, 8).slots == 0, "an empty slot's leftovers are not compared");
}

void TallyAndReport() {
    R::Tally tally;
    tally.Note(R::Hit, R::Use::Share);
    tally.Note(R::Inputs, R::Use::Lookup);
    tally.Note(R::Hit, R::Use::LookupAndCheck);
    R::Contrast clean;
    tally.NoteCheck(clean);
    R::Contrast dirty;
    dirty.slots = 1u << R::kDepthSlot;
    dirty.fields[R::kDepthSlot] = R::FieldIdentity;
    tally.NoteCheck(dirty);
    Expect(tally.counts.c[R::Asked] == 3 && tally.counts.c[R::Shared] == 1 && tally.counts.c[R::Looked] == 2, "draws are counted by use");
    Expect(tally.counts.c[R::Why(R::Hit)] == 2 && tally.counts.c[R::Why(R::Inputs)] == 1, "reasons are counted");
    Expect(tally.counts.c[R::Checked] == 2 && tally.counts.c[R::Differ] == 1, "checks and differences are counted");
    Expect(tally.counts.c[R::SlotDifferFirst + R::kDepthSlot] == 1, "the differing slot is counted");
    R::Totals totals;
    R::Publish(tally, totals);
    R::Counts last;
    const R::Counts w = R::Take(totals, last);
    Expect(w.c[R::Asked] == 3, "published counts are taken");
    const R::Counts again = R::Take(totals, last);
    Expect(again.c[R::Asked] == 0, "a second take is the change since");
    Expect(R::Suspect(R::Compare, w) == nullptr, "a compare window with one clean check is not suspect");
    R::Counts none_shared{};
    none_shared.c[R::Asked] = 10;
    none_shared.c[R::Why(R::Inputs)] = 10;
    Expect(R::Suspect(R::On, none_shared) != nullptr, "no shared draw at all is suspect");
    R::Counts all_differ = w;
    all_differ.c[R::Differ] = all_differ.c[R::Checked];
    Expect(R::Suspect(R::Compare, all_differ) != nullptr, "every check differing is suspect");
    Expect(R::Suspect(R::Off, none_shared) == nullptr, "off is never suspect");
    char line[1024];
    Expect(R::Format(line, sizeof line, R::On, w, 1.0) > 0 && std::string(line).find("other inputs 1") != std::string::npos,
           "the report line names the reasons");
    R::Answer a, b;
    a.slots[R::kDepthSlot] = SampleSlot();
    b.slots[R::kDepthSlot] = SampleSlot();
    b.slots[R::kDepthSlot].uid = 77;
    const R::Contrast k = R::Differences(a, b, 0);
    R::FormatDifference(line, sizeof line, a, b, k);
    const std::string text(line);
    Expect(text.find("depth") != std::string::npos && text.find("uid 42") != std::string::npos && text.find("uid 77") != std::string::npos &&
               text.find("LANTERN_TARGET_RUN=0") != std::string::npos,
           "the first difference names the slot, both images and the switch");
    int due = 0;
    R::Tally t2;
    for (u32 i = 0; i < R::kPublishEvery; ++i) due += t2.Due();
    Expect(due == 1, "publishing is due once per batch");
}

int RunSuite() {
    g_failed = 0;
    ClassifyEdges();
    JudgeTable();
    CompareFields();
    TallyAndReport();
    RebindWithoutGeneration();
    ModelRuns();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_TARGET_RUN_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= R::kMutants; ++m) {
        R::g_mutant = m;
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("target-run mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m && !found) {
            std::printf("target-run mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) return 1;
    std::printf("target-run mutants: all %d caught\n", R::kMutants);
    return 0;
#else
    if (RunSuite()) {
        std::printf("target-run: %d checks failed\n", g_failed);
        return 1;
    }
    std::printf("target-run: all tests passed\n");
    return 0;
#endif
}
