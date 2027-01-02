// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <cstdint>

#ifdef LANTERN_FETCH_SHAPE_MUTANTS
namespace BbEngine::FetchShape {
inline int g_mutant = 0;
}
#define LANTERN_FETCH_SHAPE_PICK(n, wrong, right) (::BbEngine::FetchShape::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_FETCH_SHAPE_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::FetchShape {

inline constexpr int kMutants = 8;
inline constexpr std::uint32_t kLoadSlots = 104;
inline constexpr std::uint32_t kUserSgprs = 16;
inline constexpr std::uint32_t kVertexOffsetVgpr = 0;
inline constexpr std::uint32_t kInstanceOffsetVgpr = 3;
inline constexpr std::uint32_t kSgprsPerRecord = 4;

enum class Offset : std::uint8_t { Vertex, Instance, Unknown };

inline Offset OffsetOf(std::uint32_t vgpr) {
    if (vgpr == LANTERN_FETCH_SHAPE_PICK(1, kInstanceOffsetVgpr, kVertexOffsetVgpr)) return Offset::Vertex;
    if (vgpr == kInstanceOffsetVgpr) return Offset::Instance;
    return LANTERN_FETCH_SHAPE_PICK(2, Offset::Vertex, Offset::Unknown);
}

inline bool LoadFits(std::uint32_t dst_sgpr) {
    return LANTERN_FETCH_SHAPE_PICK(3, dst_sgpr <= kLoadSlots, dst_sgpr < kLoadSlots);
}

inline bool RecordFits(std::uint32_t srsrc_code) {
    const std::uint64_t slot = std::uint64_t(srsrc_code) * LANTERN_FETCH_SHAPE_PICK(4, 1u, kSgprsPerRecord);
    return LANTERN_FETCH_SHAPE_PICK(5, slot <= kLoadSlots, slot < kLoadSlots);
}

inline bool CallFits(std::uint32_t sgpr) {
    return LANTERN_FETCH_SHAPE_PICK(6, sgpr < kUserSgprs, sgpr + 1 < kUserSgprs);
}

enum class Draw : std::uint8_t { Translate, Skip };

inline Draw ForCall(bool calls_fetch, bool parsed) {
    if (!calls_fetch) return LANTERN_FETCH_SHAPE_PICK(7, Draw::Skip, Draw::Translate);
    return parsed ? Draw::Translate : LANTERN_FETCH_SHAPE_PICK(8, Draw::Translate, Draw::Skip);
}

inline std::atomic<std::uint64_t> g_skipped_draws{0};

inline std::uint64_t NoteSkippedDraw() {
    return g_skipped_draws.fetch_add(1, std::memory_order_relaxed) + 1;
}

}
