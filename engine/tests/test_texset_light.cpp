// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdint>
#include <cstdio>
#include <random>
#include <span>
#include <vector>

#include "gpu/shim/engine/texset_light.h"

namespace {
namespace L = BbEngine::TexsetLight;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
int g_failed = 0;

void Expect(bool ok, const char* what) {
    if (!ok) {
        ++g_failed;
#ifndef LANTERN_TEXSET_LIGHT_MUTANTS
        std::printf("FAILED: %s\n", what);
#else
        (void)what;
#endif
    }
}

constexpr u32 kUndefined = 0, kGeneral = 1, kShaderRead = 5, kDepthRead = 8, kTransferDst = 7;
constexpr u64 kNone = 0, kShaderReadAccess = 1ull << 5, kShaderWrite = 1ull << 6, kTransferWrite = 1ull << 12,
              kMemoryWrite = 1ull << 16, kColorWrite = 1ull << 8;
constexpr u64 kWrites = kTransferWrite | kShaderWrite | kMemoryWrite;
constexpr u64 kAllCommands = 1ull << 16, kFragment = 1ull << 7, kCopy = 1ull << 32;

struct State {
    u64 pl_stage = kAllCommands;
    u64 access_mask = kNone;
    u32 layout = kUndefined;
    bool operator==(const State&) const = default;
};

struct Backing {
    State state;
    std::vector<State> subresources;
    bool operator==(const Backing&) const = default;
};

struct Outcome {
    u32 barriers = 0;
    u32 left_out = 0;
};

Outcome TransitionLikeTheCache(Backing& backing, L::Extent image, L::Range range, const State& target) {
    Outcome out;
    const bool partial = range.base_level != 0 || range.base_layer != 0 || range.levels != image.levels ||
                         range.layers != image.layers;
    if (partial || !backing.subresources.empty()) {
        if (backing.subresources.empty()) {
            backing.subresources.assign(std::size_t(image.levels) * image.layers, backing.state);
        }
        const u32 first_level = partial ? range.base_level : 0, levels = partial ? range.levels : image.levels;
        const u32 first_layer = partial ? range.base_layer : 0, layers = partial ? range.layers : image.layers;
        for (u32 level = first_level; level < first_level + levels; ++level) {
            for (u32 layer = first_layer; layer < first_layer + layers; ++layer) {
                const std::size_t index = std::size_t(level) * image.layers + layer;
                if (level >= image.levels || layer >= image.layers || index >= backing.subresources.size()) {
                    ++out.left_out;
                    continue;
                }
                State& state = backing.subresources[index];
                if (state.layout != target.layout || state.access_mask != target.access_mask ||
                    (state.access_mask & kWrites)) {
                    ++out.barriers;
                    state = target;
                }
            }
        }
        if (!partial) backing.subresources.clear();
    } else {
        if (backing.state.layout == target.layout && backing.state.access_mask == target.access_mask &&
            !(backing.state.access_mask & kWrites)) {
            return out;
        }
        ++out.barriers;
    }
    backing.state = target;
    return out;
}

bool Judged(const Backing& backing, L::Extent image, L::Range range, const State& target, bool proxy = false) {
    return L::NothingToDo<State>(backing.state, std::span<const State>(backing.subresources), image, range, target,
                                 kWrites, proxy);
}

const State kRead{kAllCommands, kShaderReadAccess, kShaderRead};

void TestWhole() {
    const L::Extent image{4, 1};
    const L::Range whole{0, 4, 0, 1};
    Backing settled{{kFragment, kShaderReadAccess, kShaderRead}, {}};
    Expect(Judged(settled, image, whole, kRead), "a whole image already read-only for shaders needs nothing");
    Backing copy = settled;
    const Outcome out = TransitionLikeTheCache(copy, image, whole, kRead);
    Expect(out.barriers == 0 && copy == settled, "the cache agrees: no barrier, the stage stays");
    Expect(!Judged(settled, image, whole, kRead, true), "an image with a scene proxy goes through Transit");
    Backing written{{kCopy, kTransferWrite, kTransferDst}, {}};
    Expect(!Judged(written, image, whole, kRead), "after an upload it transitions");
    Backing other_access{{kAllCommands, kNone, kShaderRead}, {}};
    Expect(!Judged(other_access, image, whole, kRead), "the right layout with another access transitions");
    Backing general{{kAllCommands, kShaderReadAccess, kGeneral}, {}};
    Expect(!Judged(general, image, whole, kRead), "another layout transitions");
    const State depth{kAllCommands, kShaderReadAccess, kDepthRead};
    Backing depth_settled{{kAllCommands, kShaderReadAccess, kDepthRead}, {}};
    Expect(Judged(depth_settled, image, whole, depth) && !Judged(depth_settled, image, whole, kRead),
           "depth images settle in their own layout");
    const State write_target{kAllCommands, kShaderWrite, kGeneral};
    Backing write_settled{{kAllCommands, kShaderWrite, kGeneral}, {}};
    Expect(!Judged(write_settled, image, whole, write_target), "a target with a write access always goes through");
}

void TestPartialRanges() {
    const L::Extent image{3, 2};
    Backing fresh{{kFragment, kShaderReadAccess, kShaderRead}, {}};
    Expect(!Judged(fresh, image, {1, 1, 0, 2}, kRead), "a mip range of an image without per-mip states splits it");
    Expect(!Judged(fresh, image, {0, 3, 1, 1}, kRead), "a layer range of an image without per-mip states splits it");
    Expect(!Judged(fresh, image, {0, 3, 0, 1}, kRead), "fewer layers from layer 0 split it too");
    Expect(!Judged(fresh, image, {0, 2, 0, 2}, kRead), "fewer mips from mip 0 split it too");
    Backing split{kRead, std::vector<State>(6, kRead)};
    Expect(Judged(split, image, {1, 2, 0, 2}, kRead), "split, settled in range, last state the target: nothing");
    Backing copy = split;
    Expect(TransitionLikeTheCache(copy, image, {1, 2, 0, 2}, kRead).barriers == 0 && copy == split,
           "the cache agrees for the split image");
    Expect(!Judged(split, image, {0, 3, 0, 2}, kRead), "a whole range over a split image merges it again");
    Backing stage_moved = split;
    stage_moved.state.pl_stage = kFragment;
    Expect(!Judged(stage_moved, image, {1, 1, 0, 1}, kRead), "a split image stores the target's stage");
    Backing one_off = split;
    one_off.subresources[5] = State{kCopy, kTransferWrite, kTransferDst};
    Expect(!Judged(one_off, image, {2, 1, 1, 1}, kRead), "an unsettled subresource in range transitions");
    Expect(Judged(one_off, image, {0, 2, 0, 2}, kRead), "an unsettled subresource out of range does not matter");
    Expect(!Judged(split, image, {2, 2, 0, 1}, kRead), "mips past the image go through Transit, which reports them");
    Expect(!Judged(split, image, {0, 1, 1, 2}, kRead), "layers past the image go through Transit, which reports them");
    std::vector<State> roomy(6, kRead);
    const Backing short_states{kRead, {}};
    Expect(!L::NothingToDo<State>(short_states.state, std::span<const State>(roomy.data(), 3), image, {1, 1, 0, 2},
                                  kRead, kWrites, false),
           "fewer per-mip states than the image has: Transit");
}

void TestAgainstTheCache() {
    std::mt19937 rng(0x7e5e7);
    const State targets[] = {kRead, {kAllCommands, kShaderReadAccess, kDepthRead}, {kCopy, kTransferWrite, kTransferDst},
                             {kAllCommands, kShaderWrite, kGeneral}};
    const State seen[] = {kRead,
                          {kFragment, kShaderReadAccess, kShaderRead},
                          {kAllCommands, kShaderReadAccess, kDepthRead},
                          {kCopy, kTransferWrite, kTransferDst},
                          {kAllCommands, kShaderWrite, kGeneral},
                          {kAllCommands, kNone, kShaderRead},
                          {kAllCommands, kColorWrite, kGeneral},
                          {kAllCommands, kNone, kUndefined}};
    const auto pick = [&](u32 n) { return u32(rng() % n); };
    u32 skipped = 0, unsafe = 0, missed_whole = 0;
    for (int round = 0; round < 200000; ++round) {
        const L::Extent image{1 + pick(4), 1 + pick(3)};
        Backing backing;
        backing.state = pick(3) ? seen[pick(2)] : seen[pick(8)];
        if (pick(2)) {
            backing.subresources.resize(std::size_t(image.levels) * image.layers);
            for (State& s : backing.subresources) s = pick(4) ? backing.state : seen[pick(8)];
        }
        L::Range range{0, image.levels, 0, image.layers};
        if (pick(2)) {
            range.base_level = pick(image.levels + 1);
            range.levels = pick(image.levels + 1);
            range.base_layer = pick(image.layers + 1);
            range.layers = pick(image.layers + 1);
        }
        const State target = pick(4) ? targets[pick(2)] : targets[pick(4)];
        const bool proxy = pick(16) == 0;
        const bool judged = Judged(backing, image, range, target, proxy);
        Backing after = backing;
        const Outcome out = TransitionLikeTheCache(after, image, range, target);
        const bool unchanged = out.barriers == 0 && out.left_out == 0 && after == backing;
        if (judged) {
            ++skipped;
            unsafe += !unchanged || proxy;
            const u64 before = L::Fingerprint<State>(backing.state, std::span<const State>(backing.subresources));
            const u64 later = L::Fingerprint<State>(after.state, std::span<const State>(after.subresources));
            unsafe += L::Differs(out.barriers != 0, before, later);
        }
        const bool whole_settled = backing.subresources.empty() && range.base_level == 0 && range.base_layer == 0 &&
                                   range.levels == image.levels && range.layers == image.layers && !proxy &&
                                   !(target.access_mask & kWrites) && backing.state.layout == target.layout &&
                                   backing.state.access_mask == target.access_mask;
        missed_whole += whole_settled && !judged;
    }
    Expect(unsafe == 0, "every skip agrees with the cache: no barrier, no state change, nothing reported");
    Expect(missed_whole == 0, "every settled whole image is skipped");
    Expect(skipped > 1000, "the random images include many skips");
}

void TestFingerprint() {
    Backing a{kRead, {}};
    Backing b = a;
    b.state.pl_stage = kFragment;
    Expect(L::Fingerprint<State>(a.state, {}) != L::Fingerprint<State>(b.state, {}), "the stage counts");
    b = a;
    b.state.access_mask = kNone;
    Expect(L::Fingerprint<State>(a.state, {}) != L::Fingerprint<State>(b.state, {}), "the access counts");
    b = a;
    b.state.layout = kGeneral;
    Expect(L::Fingerprint<State>(a.state, {}) != L::Fingerprint<State>(b.state, {}), "the layout counts");
    std::vector<State> subs(4, kRead);
    std::vector<State> other = subs;
    other[3].pl_stage = kFragment;
    Expect(L::Fingerprint<State>(kRead, std::span<const State>(subs)) !=
               L::Fingerprint<State>(kRead, std::span<const State>(other)),
           "a per-mip stage counts");
    Expect(L::Fingerprint<State>(kRead, std::span<const State>(subs)) != L::Fingerprint<State>(kRead, {}),
           "dropping the per-mip states counts");
    Expect(L::Fingerprint<State>(kRead, std::span<const State>(subs)) ==
               L::Fingerprint<State>(kRead, std::span<const State>(std::vector<State>(4, kRead))),
           "equal states give equal prints");
}

void TestModes() {
    Expect(L::Judge(L::Off, true) == L::Use::Transit, "off always transits");
    Expect(L::Judge(L::On, true) == L::Use::Skip, "on skips settled images");
    Expect(L::Judge(L::On, false) == L::Use::Transit, "on transits the rest");
    Expect(L::Judge(L::Compare, true) == L::Use::TransitAndCheck, "compare transits and checks what 1 would skip");
    Expect(L::Judge(L::Compare, false) == L::Use::Transit, "compare transits the rest unchecked");
    Expect(!L::Differs(false, 5, 5), "no barrier and the same print agree");
    Expect(L::Differs(true, 5, 5), "a barrier differs");
    Expect(L::Differs(false, 5, 6), "a state change differs");
}

int RunSuite() {
    g_failed = 0;
    TestWhole();
    TestPartialRanges();
    TestAgainstTheCache();
    TestFingerprint();
    TestModes();
    return g_failed;
}
}

int main() {
#ifdef LANTERN_TEXSET_LIGHT_MUTANTS
    int survivors = 0;
    for (int m = 0; m <= L::kMutants; ++m) {
        L::g_mutant = m;
        const int found = RunSuite();
        if (m == 0 && found) {
            std::printf("texset-light mutants: the unmutated run failed %d checks\n", found);
            return 1;
        }
        if (m && !found) {
            std::printf("texset-light mutants: mutant %d survived\n", m);
            ++survivors;
        }
    }
    if (survivors) return 1;
    std::printf("texset-light mutants: all %d caught\n", L::kMutants);
    return 0;
#else
    if (RunSuite()) {
        std::printf("texset-light: %d checks failed\n", g_failed);
        return 1;
    }
    std::printf("texset-light: all tests passed\n");
    return 0;
#endif
}
