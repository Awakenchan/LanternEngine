// SPDX-License-Identifier: GPL-3.0-or-later
#include <bitset>
#include <map>
#include <vector>
#include "lifter/container_scan.h"

namespace Lifter {

namespace {

using Regs = std::bitset<SgprReads::Count>;

struct Access {
    std::vector<std::pair<u32, ReadKind>> reads;
    std::vector<u32> writes;
};

void Read(Access& a, u32 reg, u32 width, ReadKind kind) {
    for (u32 i = 0; i < width; ++i) {
        if (reg + i < SgprReads::Count) {
            a.reads.push_back({reg + i, kind});
        }
    }
}

void Write(Access& a, u32 reg, u32 width) {
    for (u32 i = 0; i < width; ++i) {
        if (reg + i < SgprReads::Count) {
            a.writes.push_back(reg + i);
        }
    }
}

bool Sop1Wide(u16 op) {
    return op == Op::SOP1_S_MOV_B64 || op == Op::SOP1_S_CMOV_B64 || op == Op::SOP1_S_NOT_B64 ||
           op == Op::SOP1_S_WQM_B64 || op == Op::SOP1_S_BCNT1_I32_B64 || op == Op::SOP1_S_SWAPPC_B64 ||
           (op >= Op::SOP1_S_AND_SAVEEXEC_B64 && op <= Op::SOP1_S_XNOR_SAVEEXEC_B64) || op == 13 ||
           op == 17 || op == 19 || op == 21 || op == 23 || op == 25 || op == 27 || op == 30 || op == 31 || op == 32;
}

bool Sop2Wide(u16 op) {
    return op == Op::SOP2_S_CSELECT_B64 || op == Op::SOP2_S_AND_B64 || op == Op::SOP2_S_OR_B64 ||
           op == Op::SOP2_S_XOR_B64 || op == Op::SOP2_S_ANDN2_B64 || op == Op::SOP2_S_ORN2_B64 ||
           op == Op::SOP2_S_NAND_B64 || op == Op::SOP2_S_NOR_B64 || op == Op::SOP2_S_XNOR_B64 ||
           op == Op::SOP2_S_LSHL_B64 || op == Op::SOP2_S_LSHR_B64 || op == Op::SOP2_S_ASHR_I64 ||
           op == 37 || op == 41 || op == 42;
}

bool Sop2WideSrc1Narrow(u16 op) {
    return op == Op::SOP2_S_LSHL_B64 || op == Op::SOP2_S_LSHR_B64 || op == Op::SOP2_S_ASHR_I64 ||
           op == 41 || op == 42;
}

Access AccessOf(const Inst& inst) {
    Access a;
    switch (inst.enc) {
    case Enc::Sop1: {
        const bool wide = Sop1Wide(inst.op);
        const bool copy = inst.op == Op::SOP1_S_MOV_B32 || inst.op == Op::SOP1_S_MOV_B64;
        Read(a, inst.src[0], wide ? 2 : 1, copy ? ReadKind::Copy : ReadKind::Scalar);
        if (inst.op == Op::SOP1_S_CMOV_B32 || inst.op == Op::SOP1_S_CMOV_B64) {
            Read(a, inst.dst, wide ? 2 : 1, ReadKind::Scalar);
        }
        const bool narrow_dst = inst.op == Op::SOP1_S_BCNT1_I32_B64 || inst.op == 13 || inst.op == 17 ||
                                inst.op == 19 || inst.op == 21 || inst.op == 23;
        Write(a, inst.dst, wide && !narrow_dst ? 2 : 1);
        break;
    }
    case Enc::Sop2: {
        const bool wide = Sop2Wide(inst.op);
        Read(a, inst.src[0], wide ? 2 : 1, ReadKind::Scalar);
        Read(a, inst.src[1], wide && !Sop2WideSrc1Narrow(inst.op) ? 2 : 1, ReadKind::Scalar);
        Write(a, inst.dst, wide && inst.op != 37 ? 2 : 1);
        break;
    }
    case Enc::Sopk:
        if (inst.op != Op::SOPK_S_MOVK_I32) {
            Read(a, inst.dst, 1, ReadKind::Scalar);
        }
        if (inst.op != Op::SOPK_S_CMPK_EQ_I32 && !(inst.op >= 3 && inst.op <= 14)) {
            Write(a, inst.dst, 1);
        }
        break;
    case Enc::Sopc:
        Read(a, inst.src[0], 1, ReadKind::Scalar);
        Read(a, inst.src[1], 1, ReadKind::Scalar);
        break;
    case Enc::Smrd: {
        const bool buffer = inst.op >= Op::SMRD_S_BUFFER_LOAD_DWORD;
        Read(a, inst.src[0], buffer ? 4 : 2, ReadKind::Smrd);
        if (!inst.imm) {
            Read(a, inst.offset, 1, ReadKind::SmrdOffset);
        }
        static constexpr u32 counts[8] = {1, 2, 4, 8, 16, 1, 1, 1};
        Write(a, inst.dst, counts[inst.op & 7]);
        break;
    }
    case Enc::Vop: {
        const u16 op = inst.op;
        const bool wide_src = op == Op::V_LSHL_B64 || op == Op::V_LSHR_B64 || op == Op::V_ASHR_I64;
        for (u32 i = 0; i < 3; ++i) {
            const u32 src = inst.src[i];
            if (src == 0 && i > 0) {
                continue;
            }
            if (i == 2 && !inst.e64 && src != SrcVcc) {
                continue;
            }
            const bool mask = i == 2 && (op == Op::V_CNDMASK_B32 || op == Op::V_ADDC_U32 ||
                                         op == Op::V_SUBB_U32 || op == Op::V_SUBBREV_U32);
            Read(a, src, mask || (wide_src && i == 0) ? 2 : 1, ReadKind::Vector);
        }
        if (op == Op::V_READLANE_B32 || op == Op::V_READFIRSTLANE_B32) {
            Write(a, inst.dst >= SrcVgpr ? inst.dst - SrcVgpr : inst.dst, 1);
        }
        if (op == Op::V_WRITELANE_B32 && !inst.e64) {
            Read(a, inst.src[1], 1, ReadKind::Vector);
        }
        if (inst.sdst) {
            Write(a, inst.sdst, 2);
        }
        break;
    }
    case Enc::Mubuf:
    case Enc::Mtbuf:
        Read(a, inst.src[2] * 4u, 4, ReadKind::BufferRsrc);
        Read(a, inst.src[3], 1, ReadKind::BufferOffset);
        break;
    case Enc::Mimg: {
        Read(a, inst.src[2] * 4u, inst.r128 ? 4 : 8, ReadKind::ImageRsrc);
        const u16 op = inst.op;
        if ((op >= 32 && op < 97)) {
            Read(a, inst.src[3] * 4u, 4, ReadKind::ImageSampler);
        }
        break;
    }
    default:
        break;
    }
    return a;
}

bool IsBranch(const Inst& inst) {
    return inst.enc == Enc::Sopp && (inst.op == Op::SOPP_S_BRANCH ||
                                     (inst.op >= Op::SOPP_S_CBRANCH_SCC0 && inst.op <= Op::SOPP_S_CBRANCH_EXECNZ));
}

} // namespace

CodeFacts ScanCode(const DecodeResult& decoded) {
    CodeFacts facts;
    const auto& insts = decoded.insts;
    if (insts.empty()) {
        return facts;
    }
    std::map<u32, u32> index_of;
    for (u32 i = 0; i < insts.size(); ++i) {
        index_of[insts[i].pc] = i;
    }
    std::vector<u8> leader(insts.size() + 1, 0);
    leader[0] = 1;
    for (u32 i = 0; i < insts.size(); ++i) {
        const Inst& inst = insts[i];
        if (IsBranch(inst)) {
            const u32 target = u32(s32(inst.next) + inst.simm * 4);
            const auto it = index_of.find(target);
            if (it == index_of.end()) {
                return facts;
            }
            leader[it->second] = 1;
            leader[i + 1] = 1;
        } else if (inst.enc == Enc::Sopp && inst.op == Op::SOPP_S_ENDPGM) {
            leader[i + 1] = 1;
        }
    }
    std::vector<u32> starts;
    for (u32 i = 0; i < insts.size(); ++i) {
        if (leader[i]) {
            starts.push_back(i);
        }
    }
    const u32 count = u32(starts.size());
    std::map<u32, u32> block_of;
    for (u32 b = 0; b < count; ++b) {
        block_of[starts[b]] = b;
    }
    std::vector<std::vector<u32>> succ(count);
    std::vector<u32> end(count);
    for (u32 b = 0; b < count; ++b) {
        end[b] = b + 1 < count ? starts[b + 1] : u32(insts.size());
        const Inst& last = insts[end[b] - 1];
        const bool stop = last.enc == Enc::Sopp && last.op == Op::SOPP_S_ENDPGM;
        if (IsBranch(last)) {
            succ[b].push_back(block_of[index_of[u32(s32(last.next) + last.simm * 4)]]);
            if (last.op != Op::SOPP_S_BRANCH && b + 1 < count) {
                succ[b].push_back(b + 1);
            }
        } else if (!stop && b + 1 < count) {
            succ[b].push_back(b + 1);
        }
    }
    std::vector<Regs> in(count), out(count);
    std::vector<u8> reached(count, 0);
    for (u32 b = 0; b < count; ++b) {
        in[b].set();
        out[b].set();
    }
    in[0].reset();
    reached[0] = 1;
    std::vector<Access> access(insts.size());
    for (u32 i = 0; i < insts.size(); ++i) {
        access[i] = AccessOf(insts[i]);
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (u32 b = 0; b < count; ++b) {
            if (!reached[b]) {
                continue;
            }
            Regs defined = in[b];
            for (u32 i = starts[b]; i < end[b]; ++i) {
                for (const u32 reg : access[i].writes) {
                    defined.set(reg);
                }
            }
            if (defined != out[b]) {
                out[b] = defined;
                changed = true;
            }
            for (const u32 next : succ[b]) {
                const Regs meet = reached[next] ? (in[next] & defined) : defined;
                if (!reached[next] || meet != in[next]) {
                    reached[next] = 1;
                    in[next] = meet;
                    changed = true;
                }
            }
        }
    }
    for (u32 b = 0; b < count; ++b) {
        if (!reached[b]) {
            facts.reads.unreachable_tail = true;
            continue;
        }
        Regs defined = in[b];
        for (u32 i = starts[b]; i < end[b]; ++i) {
            const Inst& inst = insts[i];
            for (const auto& [reg, kind] : access[i].reads) {
                if (defined.test(reg)) {
                    continue;
                }
                if (facts.reads.first[reg] == ReadKind::None) {
                    facts.reads.first[reg] = kind;
                }
                if (reg < 16) {
                    facts.reads.user_mask |= 1u << reg;
                    if (kind == ReadKind::Scalar || kind == ReadKind::Vector || kind == ReadKind::SmrdOffset ||
                        kind == ReadKind::BufferOffset) {
                        facts.reads.value_mask |= 1u << reg;
                    }
                }
            }
            for (const u32 reg : access[i].writes) {
                defined.set(reg);
            }
            if (inst.enc == Enc::Exp && inst.target < 8) {
                facts.mrt_mask |= u8(1u << inst.target);
            }
            if ((inst.enc == Enc::Sop2 && (inst.op == Op::SOP2_S_XOR_B32 || inst.op == Op::SOP2_S_XOR_B64)) ||
                (inst.enc == Enc::Vop && inst.op == Op::V_XOR_B32)) {
                facts.has_xor = true;
            }
        }
    }
    facts.ok = true;
    return facts;
}

} // namespace Lifter
