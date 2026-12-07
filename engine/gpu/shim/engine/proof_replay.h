// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "gx_dispatch_bind.h"
#include "gx_index_handle.h"
#include "gx_whole.h"
#include "gx_whole_stage_a.h"
#include "proof_box.h"
#include "proof_capture.h"
#include "proof_digest.h"

#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace BbEngine::ProofReplay {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
namespace PC = ProofCapture;

struct Lane {
    u64 records = 0, checked = 0, differ = 0, unchecked = 0, game_differ = 0, outside = 0;
    std::string first;
    std::string detail;
};

struct Result {
    std::array<Lane, PC::kKinds> lanes;
};

template <class T>
inline bool Read(std::span<const u8> body, T& out, std::size_t at = 0) {
    if (body.size() < at + sizeof(T)) return false;
    std::memcpy(&out, body.data() + at, sizeof(T));
    return true;
}

inline void Count(Lane& lane, u64 repeats, bool checked, bool differ) {
    lane.records += repeats;
    if (!checked) {
        lane.unchecked += repeats;
        return;
    }
    lane.checked += repeats;
    if (LANTERN_PROOF_CAPTURE_PICK(4, false, differ)) lane.differ += repeats;
}

inline void Index(Lane& lane, const PC::Record& r) {
    namespace H = GxIndexHandle;
    PC::IndexEvent e;
    if (!Read(r.body, e)) return;
    H::OldPath old_path{reinterpret_cast<const void*>(e.old_buffer), e.old_offset, e.persistent != 0, e.uploaded != 0, e.stale != 0};
    H::Check check = H::Contrast(reinterpret_cast<const void*>(e.bound), e.bound_offset, e.bound_room, e.size, old_path);
    H::Entry prior;
    prior.hashed_address = e.hashed_address;
    prior.hashed_size = e.hashed_size;
    prior.guest_hash = e.prior_hash;
    check.guest = H::GuestChanged(prior, e.address, e.size, e.hash, old_path.stale, old_path.uploaded);
    const bool differ = H::Differs(check);
    Count(lane, r.repeats, true, differ);
    lane.game_differ += e.game_differ ? r.repeats : 0;
    if (differ && lane.first.empty()) {
        H::Difference d{e.address, e.size, {e.seal_id, e.seal_generation, e.seal_base, e.seal_bytes}, reinterpret_cast<const void*>(e.bound),
                        e.bound_offset, e.bound_room, old_path, check};
        char line[1024];
        H::FormatDifference(line, sizeof line, H::Compare, d);
        lane.first = line;
    }
}

inline void StageA(Lane& lane, const PC::FileHeader& header, const PC::Record& r) {
    namespace S = GxWhole::StageA;
    PC::StageAEvent e;
    if (!Read(r.body, e)) return;
    u32 groups = 0;
    if (!e.keys_equal && e.record_ok && e.register_ok) {
        if (r.body.size() < sizeof e + 2ull * e.key_bytes || e.key_bytes != header.key_bytes) {
            lane.outside += r.repeats;
            return;
        }
        std::array<S::ByteRange, S::kMaxGroups> ranges{};
        for (u32 g = 0; g < header.groups; ++g) ranges[g] = {header.group[g].offset, header.group[g].size};
        const std::span<const u8> ours = r.body.subspan(sizeof e, e.key_bytes);
        const std::span<const u8> theirs = r.body.subspan(sizeof e + e.key_bytes, e.key_bytes);
        groups = S::DifferingGroups(ours, theirs, std::span<const S::ByteRange>(ranges.data(), header.groups));
    }
    const auto* used = reinterpret_cast<const u8*>(e.used);
    const auto* other = reinterpret_cast<const u8*>(e.other);
    const auto* stand_in = reinterpret_cast<const u8*>(e.stand_in);
    const bool same = S::SameChoice(used, other, e.compiling != 0, stand_in);
    const S::Outcome outcome = S::Judge(e.record_ok != 0, e.register_ok != 0, groups, same);
    const bool differ = S::IsDifference(outcome);
    Count(lane, r.repeats, S::IsChecked(outcome), differ);
    lane.game_differ += S::IsDifference(S::Outcome(e.game_outcome)) ? r.repeats : 0;
    if (differ && lane.first.empty()) {
        char line[512];
        std::string names;
        for (u32 g = 0; g < header.groups; ++g) {
            if (!((groups >> g) & 1)) continue;
            if (!names.empty()) names += ", ";
            names += std::string(header.group[g].name, strnlen(header.group[g].name, sizeof header.group[g].name));
        }
        std::snprintf(line, sizeof line, "GX whole stage A: first difference (%s) at record %016llx, key groups %#x (%s), %llu draws",
                      S::kOutcomeNames[static_cast<std::size_t>(outcome)], static_cast<unsigned long long>(e.record), groups,
                      names.empty() ? "none" : names.c_str(), static_cast<unsigned long long>(r.repeats));
        lane.first = line;
    }
}

inline void Whole(Lane& lane, const PC::Record& r, std::vector<u32>& registers, std::vector<u8>& known) {
    namespace W = GxWhole;
    PC::WholeEvent e;
    if (!Read(r.body, e) || r.body.size() < sizeof e + std::size_t(e.registers) * sizeof(PC::RegisterValue)) return;
    auto state = std::make_unique<W::Gx::State>();
    std::memcpy(&state->render, e.render, sizeof state->render);
    std::memcpy(&state->whole, e.whole, sizeof state->whole);
    std::array<W::Value, W::kMaxValues> values;
    const u32 count = W::RegistersFromRecord(*state, e.indexed != 0, values);
    std::vector<u32> touched;
    for (u32 i = 0; i < e.registers; ++i) {
        PC::RegisterValue v;
        Read(r.body, v, sizeof e + i * sizeof v);
        if (v.reg >= registers.size()) continue;
        registers[v.reg] = v.value;
        known[v.reg] = 1;
        touched.push_back(v.reg);
    }
    std::array<W::Value, W::kMaxValues> inside;
    u32 kept = 0;
    bool outside = false;
    for (u32 i = 0; i < count; ++i) {
        if (values[i].reg < known.size() && LANTERN_PROOF_CAPTURE_PICK(5, true, known[values[i].reg] != 0)) inside[kept++] = values[i];
        else outside = true;
    }
    W::Counts counts;
    std::array<W::Difference, W::kEvidencePerDraw> evidence;
    W::UnusedFound unused;
    const u32 differing = W::CompareRecord(registers, std::span<const W::Value>(inside.data(), kept), counts, evidence, &state->render, &unused);
    Count(lane, r.repeats, true, differing != 0);
    lane.game_differ += e.game_differ ? r.repeats : 0;
    lane.outside += outside ? r.repeats : 0;
    if (differing && lane.first.empty()) {
        const W::Difference& d = evidence[0];
        char line[1024];
        std::snprintf(line, sizeof line, "GX whole: first difference in %s at register %#x: record %08x, registers %08x (record %016llx, %llu draws)\n",
                      W::kFieldInfo[d.field].name, d.reg, d.ours, d.registers, static_cast<unsigned long long>(e.record),
                      static_cast<unsigned long long>(r.repeats));
        lane.first = line;
        for (u32 i = 0; i < std::min(differing, W::kEvidencePerDraw); ++i) {
            if (!W::ColorTargetRegister(evidence[i].reg)) continue;
            W::FormatColorTarget(line, sizeof line, state->render, state->whole, registers, evidence[i].reg);
            lane.first += line;
            break;
        }
        if (!lane.first.empty() && lane.first.back() == '\n') lane.first.pop_back();
    }
    for (u32 reg : touched) {
        registers[reg] = 0;
        known[reg] = 0;
    }
}

inline void Dispatch(Lane& lane, const PC::Record& r, std::array<u64, GxDispatchBind::kPaths>& paths) {
    namespace D = GxDispatchBind;
    PC::DispatchEvent e;
    if (!Read(r.body, e)) return;
    D::Facts f;
    f.mode = D::Mode(e.mode);
    f.taken_off = e.taken_off != 0;
    f.compute = e.compute != 0;
    f.memoizable = e.memoizable != 0;
    f.memo_served = e.memo_served != 0;
    f.first = e.first != 0;
    f.registered = e.registered != 0;
    f.held_uid = e.held_uid;
    f.found_uid = e.found_uid;
    const D::Path path = D::Decide(f);
    paths[static_cast<u32>(path)] += r.repeats;
    const bool by_object = path == D::Path::ByObject;
    if (!by_object || !e.looked_up) {
        Count(lane, r.repeats, false, false);
        return;
    }
    const bool differ = !D::Same(e.served_id, e.served_uid, e.looked_id, e.looked_uid);
    Count(lane, r.repeats, true, differ);
    if (differ && lane.first.empty()) {
        char line[512];
        std::snprintf(line, sizeof line, "Dispatch binds by GX object: first difference: the GX object's image %u (uid %llu), the lookup found %u (uid %llu), %llu bindings",
                      e.served_id, static_cast<unsigned long long>(e.served_uid), e.looked_id, static_cast<unsigned long long>(e.looked_uid),
                      static_cast<unsigned long long>(r.repeats));
        lane.first = line;
    }
}

inline Result Replay(const PC::Capture& capture) {
    Result result;
    std::vector<u32> registers(GxWhole::kRegisterWords, 0);
    std::vector<u8> known(GxWhole::kRegisterWords, 0);
    std::array<u64, GxDispatchBind::kPaths> paths{};
    for (const PC::Record& r : capture.records) {
        Lane& lane = result.lanes[static_cast<u32>(r.kind)];
        switch (r.kind) {
        case PC::Kind::Index: Index(lane, r); break;
        case PC::Kind::StageA: StageA(lane, capture.header, r); break;
        case PC::Kind::Whole: Whole(lane, r, registers, known); break;
        case PC::Kind::Dispatch: Dispatch(lane, r, paths); break;
        default: break;
        }
    }
    std::string& detail = result.lanes[static_cast<u32>(PC::Kind::Dispatch)].detail;
    for (u32 p = 0; p < GxDispatchBind::kPaths; ++p) {
        if (!paths[p]) continue;
        detail += detail.empty() ? "paths: " : ", ";
        detail += GxDispatchBind::kPathNames[p];
        detail += " " + std::to_string(paths[p]);
    }
    return result;
}

inline std::string Format(const PC::Capture& capture, const Result& result) {
    std::string out;
    const PC::FileHeader& h = capture.header;
    char line[1024];
    std::snprintf(line, sizeof line, "Proof capture: %.1f s in game, %llu records\n", h.seconds, static_cast<unsigned long long>(h.records));
    out += line;
    for (u32 k = 1; k < PC::kKinds; ++k) {
        if (k == static_cast<u32>(PC::Kind::Digest)) continue;
        const Lane& lane = result.lanes[k];
        const char* name = PC::kKindNames[k];
        const char* why = h.seen[k] == 0 ? "nothing captured for this lane: was it at =2 in the window?"
                          : lane.checked == 0 ? "no captured event was a check"
                                              : nullptr;
        const std::size_t used = ProofBox::FormatStep(line, sizeof line, name, std::strlen(name), lane.checked, lane.differ, h.seconds, why);
        out.append(line, used);
        std::snprintf(line, sizeof line, " (offline replay of %llu events, %llu unique, %llu not stored; %llu not checks; game said %llu differ",
                      static_cast<unsigned long long>(h.seen[k]), static_cast<unsigned long long>(h.unique[k]),
                      static_cast<unsigned long long>(h.dropped[k]), static_cast<unsigned long long>(lane.unchecked),
                      static_cast<unsigned long long>(lane.game_differ));
        out += line;
        if (lane.outside) {
            std::snprintf(line, sizeof line, "; %llu with fields outside the capture", static_cast<unsigned long long>(lane.outside));
            out += line;
        }
        if (!lane.detail.empty()) out += "; " + lane.detail;
        out += ")\n";
        if (!lane.first.empty()) out += "  " + lane.first + "\n";
    }
    return out;
}

struct DigestDifference {
    u64 identity = 0, vs = 0, ps = 0, draws_a = 0, draws_b = 0;
    u32 parts = 0;
    PC::DigestEvent a{}, b{};
};

struct DigestDiff {
    u64 both = 0, same = 0, differ = 0, only_a = 0, only_b = 0;
    u64 draws_a = 0, draws_b = 0;
    std::array<u64, ProofDigest::kParts> part_counts{};
    std::vector<DigestDifference> first;
    u64 first_identity = 0, first_a = 0, first_b = 0;
};

inline constexpr std::size_t kDigestDifferencesShown = 20;

struct DigestRow {
    PC::DigestEvent e;
    u64 repeats;
};

inline std::vector<DigestRow> DigestRows(const PC::Capture& c) {
    std::vector<DigestRow> out;
    for (const PC::Record& r : c.records) {
        PC::DigestEvent e;
        if (r.kind == PC::Kind::Digest && Read(r.body, e)) out.push_back({e, r.repeats});
    }
    std::sort(out.begin(), out.end(), [](const DigestRow& x, const DigestRow& y) {
        return x.e.identity != y.e.identity ? x.e.identity < y.e.identity : x.e.digest < y.e.digest;
    });
    return out;
}

inline u32 SetParts(std::span<const DigestRow> a, std::span<const DigestRow> b) {
    u32 parts = 0;
    const auto has = [](std::span<const DigestRow> rows, u64 PC::DigestEvent::*field, u64 v) {
        for (const DigestRow& r : rows) {
            if (r.e.*field == v) return true;
        }
        return false;
    };
    const std::array<u64 PC::DigestEvent::*, ProofDigest::kParts> fields = {&PC::DigestEvent::pipeline, &PC::DigestEvent::images,
                                                                            &PC::DigestEvent::buffers};
    for (u32 p = 0; p < ProofDigest::kParts; ++p) {
        bool differ = false;
        for (const DigestRow& r : a) differ |= !has(b, fields[p], r.e.*fields[p]);
        for (const DigestRow& r : b) differ |= LANTERN_PROOF_CAPTURE_PICK(9, false, !has(a, fields[p], r.e.*fields[p]));
        if (differ) parts |= 1u << p;
    }
    return parts;
}

inline DigestDiff CompareDigests(const PC::Capture& a, const PC::Capture& b) {
    const std::vector<DigestRow> left = DigestRows(a), right = DigestRows(b);
    DigestDiff d;
    for (const DigestRow& r : left) d.draws_a += r.repeats;
    for (const DigestRow& r : right) d.draws_b += r.repeats;
    std::size_t i = 0, j = 0;
    while (i < left.size() || j < right.size()) {
        if (j == right.size() || (i < left.size() && left[i].e.identity < right[j].e.identity)) {
            const u64 id = left[i].e.identity;
            while (i < left.size() && left[i].e.identity == id) ++i;
            ++d.only_a;
            continue;
        }
        if (i == left.size() || right[j].e.identity < left[i].e.identity) {
            const u64 id = right[j].e.identity;
            while (j < right.size() && right[j].e.identity == id) ++j;
            ++d.only_b;
            continue;
        }
        const u64 id = left[i].e.identity;
        const std::size_t i0 = i, j0 = j;
        while (i < left.size() && left[i].e.identity == id) ++i;
        while (j < right.size() && right[j].e.identity == id) ++j;
        const std::span<const DigestRow> sa(left.data() + i0, i - i0), sb(right.data() + j0, j - j0);
        ++d.both;
        bool same = sa.size() == sb.size();
        for (std::size_t k = 0; same && k < sa.size(); ++k) same = sa[k].e.digest == sb[k].e.digest;
        if (LANTERN_PROOF_CAPTURE_PICK(6, true, same)) {
            ++d.same;
            continue;
        }
        ++d.differ;
        DigestDifference diff;
        diff.identity = id;
        diff.vs = sa.front().e.vs;
        diff.ps = sa.front().e.ps;
        for (const DigestRow& r : sa) diff.draws_a += r.repeats;
        for (const DigestRow& r : sb) diff.draws_b += r.repeats;
        diff.parts = SetParts(sa, sb);
        diff.a = sa.front().e;
        diff.b = sb.front().e;
        for (u32 p = 0; p < ProofDigest::kParts; ++p) d.part_counts[p] += (diff.parts >> p) & 1;
        if (d.differ == 1) {
            d.first_identity = id;
            d.first_a = diff.a.digest;
            d.first_b = diff.b.digest;
        }
        if (d.first.size() < kDigestDifferencesShown) d.first.push_back(diff);
    }
    std::stable_sort(d.first.begin(), d.first.end(), [](const DigestDifference& x, const DigestDifference& y) {
        return LANTERN_PROOF_CAPTURE_PICK(10, x.draws_a + x.draws_b < y.draws_a + y.draws_b, x.draws_a + x.draws_b > y.draws_a + y.draws_b);
    });
    return d;
}

inline std::string PartNames(u32 parts) {
    std::string names;
    for (u32 p = 0; p < ProofDigest::kParts; ++p) {
        if (!((parts >> p) & 1)) continue;
        if (!names.empty()) names += ", ";
        names += ProofDigest::kPartNames[p];
    }
    return names.empty() ? "a part not stored" : names;
}

inline std::string FormatDigests(const DigestDiff& d) {
    char line[512];
    std::snprintf(line, sizeof line,
                  "Draw digests: %llu draw identities in both runs, %llu the same, %llu differ; %llu only in the first, %llu only in the second "
                  "(%llu and %llu draws)\n",
                  static_cast<unsigned long long>(d.both), static_cast<unsigned long long>(d.same), static_cast<unsigned long long>(d.differ),
                  static_cast<unsigned long long>(d.only_a), static_cast<unsigned long long>(d.only_b), static_cast<unsigned long long>(d.draws_a),
                  static_cast<unsigned long long>(d.draws_b));
    std::string out = line;
    if (!d.differ) return out;
    std::snprintf(line, sizeof line, "Differing parts: pipeline key %llu, images %llu, buffer ranges %llu identities\n",
                  static_cast<unsigned long long>(d.part_counts[0]), static_cast<unsigned long long>(d.part_counts[1]),
                  static_cast<unsigned long long>(d.part_counts[2]));
    out += line;
    for (const DigestDifference& x : d.first) {
        std::snprintf(line, sizeof line, "  identity %016llx vs %016llx ps %016llx: %s differ (%llu against %llu draws; digest %016llx against %016llx)\n",
                      static_cast<unsigned long long>(x.identity), static_cast<unsigned long long>(x.vs), static_cast<unsigned long long>(x.ps),
                      PartNames(x.parts).c_str(), static_cast<unsigned long long>(x.draws_a), static_cast<unsigned long long>(x.draws_b),
                      static_cast<unsigned long long>(x.a.digest), static_cast<unsigned long long>(x.b.digest));
        out += line;
    }
    return out;
}

inline std::string ListDigests(const PC::Capture& c) {
    std::string out = "identity digest vs ps pipeline images buffers draws\n";
    char line[256];
    for (const DigestRow& r : DigestRows(c)) {
        std::snprintf(line, sizeof line, "%016llx %016llx %016llx %016llx %016llx %016llx %016llx %llu\n",
                      static_cast<unsigned long long>(r.e.identity), static_cast<unsigned long long>(r.e.digest),
                      static_cast<unsigned long long>(r.e.vs), static_cast<unsigned long long>(r.e.ps),
                      static_cast<unsigned long long>(r.e.pipeline), static_cast<unsigned long long>(r.e.images),
                      static_cast<unsigned long long>(r.e.buffers), static_cast<unsigned long long>(r.repeats));
        out += line;
    }
    return out;
}
}
