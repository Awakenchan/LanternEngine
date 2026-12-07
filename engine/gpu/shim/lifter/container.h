// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>

#ifdef LANTERN_SHADER_CONTAINER_MUTANTS
namespace Lifter::Container {
inline int g_mutant = 0;
}
#define LANTERN_CONTAINER_PICK(n, wrong, right) (::Lifter::Container::g_mutant == (n) ? (wrong) : (right))
#define LANTERN_CONTAINER_FN inline
#else
#define LANTERN_CONTAINER_PICK(n, wrong, right) (right)
#define LANTERN_CONTAINER_FN constexpr
#endif

namespace Lifter::Container {

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s32 = std::int32_t;

inline constexpr int kMutants = 24;

enum Usage : u8 {
    ImmResource = 0x00,
    ImmSampler = 0x01,
    ImmConstBuffer = 0x02,
    ImmVertexBuffer = 0x03,
    ImmRwResource = 0x04,
    ImmAluFloatConst = 0x05,
    ImmAluBool32Const = 0x06,
    ImmGdsCounterRange = 0x07,
    ImmGdsMemoryRange = 0x08,
    ImmGwsBase = 0x09,
    ImmShaderResourceTable = 0x0a,
    ImmLdsEsGsSize = 0x0d,
    SubPtrFetchShader = 0x12,
    PtrResourceTable = 0x13,
    PtrInternalResourceTable = 0x14,
    PtrSamplerTable = 0x15,
    PtrConstBufferTable = 0x16,
    PtrVertexBufferTable = 0x17,
    PtrSoBufferTable = 0x18,
    PtrRwResourceTable = 0x19,
    PtrInternalGlobalTable = 0x1a,
    PtrExtendedUserData = 0x1b,
    PtrIndirectResourceTable = 0x1c,
    PtrIndirectInternalResourceTable = 0x1d,
    PtrIndirectRwResourceTable = 0x1e,
};

enum class Kind : u8 { None, Buffer, Image, Sampler, Value, Pointer };

struct Slot {
    u8 usage{};
    u8 api{};
    u8 start{};
    u8 flags{};
};

inline constexpr u32 FirstGcnWord = 0xBEEB03FFu;
inline constexpr std::size_t FooterBytes = 28;
inline constexpr u32 UserRegs = 16;
inline constexpr u32 MaxSlots = 255;
inline constexpr std::array<u8, 7> Signature = {'O', 'r', 'b', 'S', 'h', 'd', 'r'};

struct Footer {
    u8 type{};
    u32 length{};
    u8 chunk_dwords{};
    u8 num_slots{};
    u8 flags{};
    u64 hash{};
};

enum class Error : u8 { None, NoCode, NoFooter, BadSignature, SlotsOutside, Srt, SlotPastEud };

struct Facts {
    Error error = Error::NoCode;
    Footer footer{};
    std::array<Slot, MaxSlots> slots{};
    u32 num_slots{};
    s32 fetch_sgpr = -1;
    s32 vertex_table_sgpr = -1;
    s32 eud_sgpr = -1;
    u32 user_mask{};
    u32 pointer_mask{};
    u32 sharp_mask{};
    u32 value_mask{};
    u32 eud_dwords{};
    bool ok() const {
        return error == Error::None;
    }
};

LANTERN_CONTAINER_FN u32 Load32(std::span<const u8> bytes, std::size_t at) {
    return u32(bytes[at]) | u32(bytes[at + 1]) << 8 | u32(bytes[at + 2]) << 16 |
           u32(bytes[at + LANTERN_CONTAINER_PICK(1, 2, 3)]) << 24;
}

LANTERN_CONTAINER_FN bool IsPointer(u8 usage) {
    return usage >= LANTERN_CONTAINER_PICK(2, PtrResourceTable, SubPtrFetchShader) &&
           usage <= PtrIndirectRwResourceTable;
}

LANTERN_CONTAINER_FN u32 TableEntryDwords(u8 usage) {
    switch (usage) {
    case PtrResourceTable:
    case PtrRwResourceTable:
    case PtrInternalResourceTable:
        return LANTERN_CONTAINER_PICK(3, 4u, 8u);
    case PtrSamplerTable:
    case PtrConstBufferTable:
    case PtrVertexBufferTable:
    case PtrSoBufferTable:
        return 4;
    default:
        return 0;
    }
}

LANTERN_CONTAINER_FN u32 Width(const Slot& slot) {
    if (IsPointer(slot.usage)) {
        return 2;
    }
    switch (slot.usage) {
    case ImmResource:
    case ImmRwResource:
        return (slot.flags & LANTERN_CONTAINER_PICK(4, 2, 1)) ? 8 : 4;
    case ImmSampler:
    case ImmConstBuffer:
    case ImmVertexBuffer:
        return LANTERN_CONTAINER_PICK(5, 2u, 4u);
    default:
        return 1;
    }
}

LANTERN_CONTAINER_FN Kind KindOf(const Slot& slot) {
    switch (slot.usage) {
    case ImmResource:
    case ImmRwResource:
        return (slot.flags & 2) ? Kind::Image : LANTERN_CONTAINER_PICK(6, Kind::Image, Kind::Buffer);
    case ImmSampler:
        return Kind::Sampler;
    case ImmConstBuffer:
    case ImmVertexBuffer:
        return Kind::Buffer;
    case ImmAluFloatConst:
    case ImmAluBool32Const:
    case ImmGdsCounterRange:
    case ImmGdsMemoryRange:
    case ImmGwsBase:
    case ImmLdsEsGsSize:
        return Kind::Value;
    default:
        return IsPointer(slot.usage) ? Kind::Pointer : Kind::None;
    }
}

LANTERN_CONTAINER_FN u32 SpanMask(u32 start, u32 width) {
    u32 mask = 0;
    for (u32 r = start; r < start + width && r < UserRegs; ++r) {
        mask |= 1u << r;
    }
    return mask;
}

LANTERN_CONTAINER_FN std::size_t FooterAt(std::span<const u8> bytes, std::size_t code_at) {
    if (code_at + 8 > bytes.size() || Load32(bytes, code_at) != FirstGcnWord) {
        return ~std::size_t{};
    }
    return code_at + (std::size_t(Load32(bytes, code_at + 4)) + LANTERN_CONTAINER_PICK(7, 0, 1)) * 8;
}

LANTERN_CONTAINER_FN Facts Parse(std::span<const u8> bytes, std::size_t code_at) {
    Facts facts{};
    const std::size_t foot = FooterAt(bytes, code_at);
    if (foot == ~std::size_t{}) {
        facts.error = Error::NoCode;
        return facts;
    }
    if (foot + FooterBytes > bytes.size()) {
        facts.error = Error::NoFooter;
        return facts;
    }
    for (std::size_t i = 0; i < Signature.size(); ++i) {
        if (bytes[foot + i] != Signature[i]) {
            facts.error = Error::BadSignature;
            return facts;
        }
    }
    Footer& f = facts.footer;
    const u32 bits = Load32(bytes, foot + 8);
    f.type = u8((bits >> 2) & 15);
    f.length = bits >> 8;
    f.chunk_dwords = bytes[foot + 12];
    f.num_slots = bytes[foot + LANTERN_CONTAINER_PICK(8, 12, 13)];
    f.flags = bytes[foot + 14];
    f.hash = u64(Load32(bytes, foot + 16)) | u64(Load32(bytes, foot + 20)) << 32;
    if (f.flags & 1) {
        facts.error = Error::Srt;
        return facts;
    }
    const std::size_t table = std::size_t(f.chunk_dwords) * 4 + std::size_t(f.num_slots) * 4;
    if (table > foot || foot - table < code_at + LANTERN_CONTAINER_PICK(9, 0, 8)) {
        facts.error = Error::SlotsOutside;
        return facts;
    }
    const std::size_t first = foot - table;
    facts.num_slots = f.num_slots;
    for (u32 i = 0; i < facts.num_slots; ++i) {
        const std::size_t at = first + std::size_t(i) * 4;
        Slot slot{bytes[at], bytes[at + 1], bytes[at + 2], bytes[at + 3]};
        facts.slots[i] = slot;
        const u32 width = Width(slot);
        if (slot.start >= UserRegs) {
            if (facts.eud_sgpr < 0 && LANTERN_CONTAINER_PICK(10, false, true)) {
                facts.error = Error::SlotPastEud;
            }
            const u32 end = slot.start - UserRegs + width;
            facts.eud_dwords = end > facts.eud_dwords ? end : facts.eud_dwords;
            continue;
        }
        const u32 mask = SpanMask(slot.start, width);
        facts.user_mask |= mask;
        switch (KindOf(slot)) {
        case Kind::Pointer:
            facts.pointer_mask |= mask;
            break;
        case Kind::Value:
            facts.value_mask |= mask;
            break;
        case Kind::None:
            break;
        default:
            facts.sharp_mask |= mask;
            break;
        }
        if (slot.usage == SubPtrFetchShader) {
            facts.fetch_sgpr = slot.start;
        } else if (slot.usage == PtrVertexBufferTable) {
            facts.vertex_table_sgpr = slot.start;
        } else if (slot.usage == LANTERN_CONTAINER_PICK(11, PtrResourceTable, PtrExtendedUserData)) {
            facts.eud_sgpr = slot.start;
        }
    }
    if (facts.error == Error::SlotPastEud && facts.eud_sgpr >= 0) {
        facts.error = Error::None;
    } else if (facts.error == Error::NoCode) {
        facts.error = Error::None;
    }
    return facts;
}

struct Place {
    Kind kind = Kind::None;
    s32 slot = -1;
    u32 api{};
    u32 dword{};
};

LANTERN_CONTAINER_FN Place InUserData(const Facts& facts, u32 reg) {
    for (u32 i = 0; i < facts.num_slots; ++i) {
        const Slot& slot = facts.slots[i];
        if (slot.start <= reg && reg < slot.start + Width(slot) + LANTERN_CONTAINER_PICK(12, 1u, 0u)) {
            return {KindOf(slot), s32(i), slot.api, reg - slot.start};
        }
    }
    return {};
}

LANTERN_CONTAINER_FN Place InTable(const Facts& facts, u32 root, u32 dword) {
    if (facts.eud_sgpr >= 0 && root == u32(facts.eud_sgpr)) {
        return InUserData(facts, dword + LANTERN_CONTAINER_PICK(13, 0u, UserRegs));
    }
    for (u32 i = 0; i < facts.num_slots; ++i) {
        const Slot& slot = facts.slots[i];
        if (!IsPointer(slot.usage) || slot.start != root) {
            continue;
        }
        const u32 entry = TableEntryDwords(slot.usage);
        if (entry == 0) {
            return {Kind::Pointer, s32(i), slot.api, dword};
        }
        const Kind kind = slot.usage == PtrSamplerTable ? Kind::Sampler
                          : slot.usage == PtrResourceTable || slot.usage == PtrRwResourceTable
                              ? LANTERN_CONTAINER_PICK(14, Kind::Buffer, Kind::Image)
                              : Kind::Buffer;
        return {kind, s32(i), dword / entry, dword % LANTERN_CONTAINER_PICK(15, 4u, entry)};
    }
    return {};
}

LANTERN_CONTAINER_FN bool Covers(const Facts& facts, u32 reg) {
    return reg < UserRegs && ((facts.user_mask >> reg) & 1) != 0;
}

LANTERN_CONTAINER_FN u32 UserDataMask(const Facts& facts, u32 value_reads, u32 table_roots, u32 num_user_sgprs) {
    const u32 user = num_user_sgprs >= UserRegs ? 0xffffu : (1u << num_user_sgprs) - 1;
    const u32 read = value_reads | LANTERN_CONTAINER_PICK(24, 0u, table_roots);
    return read & LANTERN_CONTAINER_PICK(16, 0xffffu, facts.user_mask) & LANTERN_CONTAINER_PICK(17, 0xffffu, user);
}

LANTERN_CONTAINER_FN bool SystemSgpr(u32 reg, u32 num_user_sgprs) {
    return reg >= LANTERN_CONTAINER_PICK(18, num_user_sgprs + 1, num_user_sgprs);
}

LANTERN_CONTAINER_FN u32 ResourceTableDword(u32 api) {
    return api * LANTERN_CONTAINER_PICK(19, 4u, 8u);
}

LANTERN_CONTAINER_FN u32 EudDword(const Slot& slot) {
    return slot.start >= UserRegs ? slot.start - LANTERN_CONTAINER_PICK(20, 0u, UserRegs) : ~0u;
}

enum class TagView : u8 { Unknown, D1, D2, D3, Cube, D1Array, D2Array, CubeArray, D2Msaa };

LANTERN_CONTAINER_FN bool IsTextureTag(u32 tag) {
    return ((tag >> 8) & 0xff) == LANTERN_CONTAINER_PICK(21, 0x04u, 0x05u);
}

LANTERN_CONTAINER_FN TagView ViewOfTag(u32 tag) {
    switch (tag & 0xff) {
    case 1:
        return TagView::D1;
    case 2:
        return LANTERN_CONTAINER_PICK(22, TagView::D3, TagView::D2);
    case 3:
        return TagView::D3;
    case 4:
        return TagView::Cube;
    case 5:
        return TagView::D1Array;
    case 6:
        return TagView::D2Array;
    case 7:
        return TagView::CubeArray;
    case 8:
        return LANTERN_CONTAINER_PICK(23, TagView::D2, TagView::D2Msaa);
    default:
        return TagView::Unknown;
    }
}

} // namespace Lifter::Container
