// SPDX-License-Identifier: GPL-3.0-or-later
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "gpu/shim/engine/pipeline_ids.h"

namespace {
namespace P = BbEngine::PipelineIds;
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
int g_failed = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_PIPELINE_IDS_MUTANTS
        std::printf("FAILED: %s\n", what);
#else
        (void)what;
#endif
    }
}

struct Key {
    u64 stages[3];
    u32 formats[8];
    u32 control_points;
    u32 blend[10];
    u32 motion;
    u32 tail[2];
};
static_assert(std::has_unique_object_representations_v<Key>);

constexpr u32 kStagesEnd = u32(offsetof(Key, formats));
constexpr u32 kVertexEnd = u32(offsetof(Key, control_points));
constexpr u32 kBlendBegin = u32(offsetof(Key, blend));
constexpr u32 kBlendEnd = u32(offsetof(Key, motion) + sizeof(u32));
constexpr std::array<P::Part, 5> kParts{{
    {P::Stages, 0, kStagesEnd},
    {P::VertexInput, kStagesEnd, kVertexEnd - kStagesEnd},
    {P::Raster, kVertexEnd, kBlendBegin - kVertexEnd},
    {P::Blend, kBlendBegin, kBlendEnd - kBlendBegin},
    {P::Raster, kBlendEnd, u32(sizeof(Key)) - kBlendEnd},
}};
static_assert(P::Tiles(kParts, sizeof(Key)));
static_assert(P::KindsFit(kParts));
static_assert(!P::Tiles(std::array<P::Part, 2>{{{P::Stages, 0, 8}, {P::Blend, 12, 4}}}, 16));
static_assert(!P::Tiles(std::array<P::Part, 2>{{{P::Stages, 0, 8}, {P::Blend, 4, 12}}}, 16));
static_assert(!P::Tiles(std::array<P::Part, 2>{{{P::Stages, 0, 8}, {P::Blend, 8, 4}}}, 16));
static_assert(!P::KindsFit(std::array<P::Part, 3>{{{P::Stages, 0, 8}, {P::Blend, 8, 4}, {P::Raster, 12, 4}}}));
static_assert(P::KindOf(P::MakeId(P::Raster, 77)) == P::Raster && P::IndexOf(P::MakeId(P::Raster, 77)) == 77);

struct Pipeline {
    std::string bytes;
};

std::string BytesOf(const Key& key) {
    return std::string(reinterpret_cast<const char*>(&key), sizeof key);
}

std::span<const u8> SpanOf(const Key& key) {
    return {reinterpret_cast<const u8*>(&key), sizeof key};
}

struct Lab {
    P::Ids<5> ids{kParts};
    P::Table<Pipeline> table;
    P::Counts counts;
    std::map<std::string, std::unique_ptr<Pipeline>> by_key;
    std::map<u32, std::string> id_bytes[P::kKinds];
    u64 hits = 0, wrong = 0, inconsistent = 0;

    const Pipeline* KeyPath(const Key& key) {
        auto& slot = by_key[BytesOf(key)];
        if (!slot) slot = std::make_unique<Pipeline>(Pipeline{BytesOf(key)});
        return slot.get();
    }

    std::string KindBytes(const Key& key, P::Kind kind) {
        std::string out;
        const auto* raw = reinterpret_cast<const char*>(&key);
        for (const P::Part& part : kParts) {
            if (part.kind == kind) out.append(raw + part.offset, part.bytes);
        }
        return out;
    }

    const Pipeline* Draw(const Key& key) {
        P::Tuple tuple;
        const bool known = ids.Of(SpanOf(key), tuple, counts);
        for (u32 k = 0; k < P::kKinds; ++k) {
            if (!tuple.ids[k]) continue;
            if (P::KindOf(tuple.ids[k]) != P::Kind(k)) ++inconsistent;
            const std::string bytes = KindBytes(key, P::Kind(k));
            const auto [at, fresh] = id_bytes[k].try_emplace(tuple.ids[k], bytes);
            if (!fresh && at->second != bytes) ++inconsistent;
        }
        const Pipeline* by_tuple = table.Find(tuple, known);
        const Pipeline* by_key_path = KeyPath(key);
        if (by_tuple) {
            ++hits;
            if (!P::Same(by_tuple, by_key_path) || by_tuple != by_key_path) ++wrong;
        } else {
            table.Remember(tuple, known, by_key_path);
        }
        return by_tuple ? by_tuple : by_key_path;
    }
};

Key RandomKey(std::mt19937_64& rng, const Key& last) {
    Key k = last;
    const u32 change = u32(rng() % 8);
    switch (change) {
    case 0:
        break;
    case 1:
        k.stages[rng() % 3] = rng() % 5;
        break;
    case 2:
        k.formats[rng() % 8] = u32(rng() % 3);
        break;
    case 3:
        k.control_points = u32(rng() % 3);
        break;
    case 4:
        k.blend[rng() % 10] = u32(rng() % 3);
        break;
    case 5:
        k.motion = u32(rng() % 2);
        break;
    case 6:
        k.tail[rng() % 2] = u32(rng() % 3);
        break;
    default:
        k.blend[9] = u32(rng() % 2);
        k.tail[1] = u32(rng() % 2);
        break;
    }
    return k;
}

void RandomRuns() {
    for (u64 seed = 1; seed <= 4; ++seed) {
        std::mt19937_64 rng(seed);
        Lab lab;
        Key key{};
        for (u32 i = 0; i < 60000; ++i) {
            key = RandomKey(rng, key);
            lab.Draw(key);
        }
        Expect(lab.hits > 10000, "random runs: the tuple finds most pipelines");
        Expect(lab.wrong == 0, "random runs: the tuple's pipeline is the key's");
        Expect(lab.inconsistent == 0, "random runs: one id stands for one content, of its own kind");
        Expect(lab.counts.n[P::MemoHits] > 0, "random runs: the memo answers repeated states");
    }
}

void SecondHalfOnly() {
    Lab lab;
    Key a{};
    Key b{};
    b.blend[9] = 1;
    lab.Draw(a);
    lab.Draw(a);
    Expect(lab.Draw(b) == lab.KeyPath(b), "a blend change in the last word picks its own pipeline");
    Expect(lab.wrong == 0, "a blend change in the last word is no hit on the other pipeline");
}

void SplitKindTail() {
    Lab lab;
    Key a{};
    Key b{};
    b.tail[1] = 3;
    lab.Draw(a);
    lab.Draw(b);
    lab.Draw(a);
    lab.Draw(b);
    Expect(lab.wrong == 0, "the raster kind's second range keeps two keys apart");
    Expect(lab.by_key.size() == 2 && lab.table.Size() == 2, "two raster states, two tuples");
}

void MemoSameSizeOtherBytes() {
    P::Interner interner;
    P::Counts counts;
    const u32 x = 1, y = 2;
    const u32 first = interner.Intern(P::Blend, std::string_view(reinterpret_cast<const char*>(&x), 4), counts);
    const u32 second = interner.Intern(P::Blend, std::string_view(reinterpret_cast<const char*>(&y), 4), counts);
    const u32 third = interner.Intern(P::Blend, std::string_view(reinterpret_cast<const char*>(&y), 4), counts);
    const u32 again = interner.Intern(P::Blend, std::string_view(reinterpret_cast<const char*>(&x), 4), counts);
    Expect(first && second && first != second, "two contents, two ids");
    Expect(second == third && counts.memo_hits[P::Blend] == 1, "the repeat comes from the memo");
    Expect(again == first, "the first content keeps its id");
    Expect(P::KindOf(first) == P::Blend && P::IndexOf(first) == 1 && P::IndexOf(second) == 2, "ids count from 1 in their kind");
}

void CapRefuses() {
    P::Interner interner;
    P::Counts counts;
    u32 refused = 0, last_index = 0;
    for (u32 i = 0; i < P::kMaxIdsPerKind + 8; ++i) {
        const u32 id = interner.Intern(P::Stages, std::string_view(reinterpret_cast<const char*>(&i), 4), counts);
        if (!id) {
            ++refused;
        } else {
            last_index = P::IndexOf(id);
        }
    }
    Expect(interner.Size() == P::kMaxIdsPerKind - 1, "a kind holds at most its cap");
    Expect(refused == 9 && last_index == P::kMaxIdsPerKind - 1, "past the cap new contents are refused");

    P::Table<Pipeline> table;
    Pipeline one{"one"};
    P::Tuple refused_a{{0, 1, 1, 1}};
    P::Tuple refused_b{{0, 1, 1, 1}};
    Expect(!table.Remember(refused_a, false, &one), "a tuple with a refused id is not kept");
    Expect(table.Find(refused_b, false) == nullptr, "a tuple with a refused id finds nothing");
}

void ForgetDrops() {
    P::Table<Pipeline> table;
    Pipeline one{"one"}, two{"two"};
    const P::Tuple a{{1, 2, 3, 4}}, b{{1, 2, 3, 5}}, c{{9, 2, 3, 5}};
    table.Remember(a, true, &one);
    table.Remember(b, true, &one);
    table.Remember(c, true, &two);
    Expect(table.Forget(&one) == 2, "forgetting a pipeline drops every tuple that led to it");
    Expect(!table.Find(a, true) && !table.Find(b, true) && table.Find(c, true) == &two, "only the forgotten pipeline's tuples go");
    table.ForgetAll();
    Expect(table.Size() == 0 && !table.Find(c, true), "forget all empties the table");
}

void JudgeAndSame() {
    Expect(P::Judge(P::Off, false) == P::Use::Key, "off: the key");
    Expect(P::Judge(P::On, false) == P::Use::Tuple, "on: the tuple");
    Expect(P::Judge(P::Compare, false) == P::Use::TupleAndCheck, "compare: the key, checked against the tuple");
    Expect(P::Judge(P::On, true) == P::Use::Key && P::Judge(P::Compare, true) == P::Use::Key, "turned off: the key");
    int a = 0, b = 0;
    Expect(P::Same(nullptr, &a), "an unknown tuple is no difference");
    Expect(P::Same(&a, &a), "the same pipeline is the same");
    Expect(!P::Same(&a, &b), "another pipeline is a difference");
}

void Formats() {
    char line[768];
    const P::Tuple tuple{{1, 2, 3, 4}};
    Expect(P::FormatDifference(line, sizeof line, tuple, 0x11, 0x22) > 0 && std::strstr(line, "LANTERN_PIPELINE_IDS=0"),
           "the difference line names the switch");
    P::Counts counts;
    counts.n[P::Lookups] = 5;
    Expect(P::FormatCounts(line, sizeof line, P::On, counts, 3, {1, 2, 3, 4}) > 0 && std::strstr(line, "lookups 5"),
           "the counts line carries the lookups");
}

int RunSuite() {
    g_failed = 0;
    RandomRuns();
    SecondHalfOnly();
    SplitKindTail();
    MemoSameSizeOtherBytes();
    CapRefuses();
    ForgetDrops();
    JudgeAndSame();
    Formats();
    return g_failed;
}

}

int main() {
#ifdef LANTERN_PIPELINE_IDS_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= P::kMutants; ++m) {
        P::g_mutant = m;
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("pipeline-ids mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m && !found) {
            std::printf("pipeline-ids mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) return 1;
    std::printf("pipeline-ids mutants: all %d caught\n", P::kMutants);
    return 0;
#else
    if (RunSuite()) {
        std::printf("pipeline-ids: %d checks failed\n", g_failed);
        return 1;
    }
    std::printf("pipeline-ids: all tests passed\n");
    return 0;
#endif
}
