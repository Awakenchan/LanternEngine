// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include "lifter/gcn.h"

namespace Lifter {

enum class ReadKind : u8 { None, Copy, Scalar, Smrd, SmrdOffset, Vector, BufferRsrc, BufferOffset, ImageRsrc, ImageSampler };

struct SgprReads {
    static constexpr u32 Count = 104;
    std::array<ReadKind, Count> first{};
    u32 user_mask{};
    u32 value_mask{};
    bool unreachable_tail{};
    bool Reads(u32 reg) const {
        return reg < Count && first[reg] != ReadKind::None;
    }
};

struct CodeFacts {
    SgprReads reads;
    u8 mrt_mask{};
    bool has_xor{};
    bool ok{};
};

CodeFacts ScanCode(const DecodeResult& decoded);

} // namespace Lifter
