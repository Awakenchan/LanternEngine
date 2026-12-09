// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <unordered_set>
#include <vector>
#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/program.h"

namespace Shader::Optimization {
namespace {

#ifdef LANTERN_DISCARD_KIND_MUTANTS
enum class DiscardMutant : int {
    None = 0,
    NoFetchCheck,
    ParamIsTexture,
    NoCap,
    PlainDiscardScreen,
    FirstArgOnly,
    NoControlConditions,
    OpaqueIgnored,
    AnyFetchIsTexture,
    kCount
};
inline int g_discard_mutant = 0;
#define LANTERN_DK_MUTANT(name) (g_discard_mutant == int(DiscardMutant::name))
#else
#define LANTERN_DK_MUTANT(name) false
#endif

constexpr size_t DiscardSliceCap = 4096;

class DiscardSlicer {
public:
    DiscardKind Classify(const IR::Program& program) {
        std::vector<IR::Value> roots;
        bool any = false;
        bool nested = false;
        std::vector<const IR::Block*> conditional;
        int depth = 0;
        for (const auto& node : program.syntax_list) {
            switch (node.type) {
            case IR::AbstractSyntaxNode::Type::If:
                conditions.push_back(node.data.if_node.cond);
                ++depth;
                break;
            case IR::AbstractSyntaxNode::Type::Loop:
                ++depth;
                break;
            case IR::AbstractSyntaxNode::Type::EndIf:
            case IR::AbstractSyntaxNode::Type::Repeat:
                if (node.type == IR::AbstractSyntaxNode::Type::Repeat) {
                    conditions.push_back(node.data.repeat.cond);
                }
                depth = std::max(depth - 1, 0);
                break;
            case IR::AbstractSyntaxNode::Type::Break:
                conditions.push_back(node.data.break_node.cond);
                break;
            case IR::AbstractSyntaxNode::Type::Block:
                if (depth > 0) {
                    conditional.push_back(node.data.block);
                }
                break;
            default:
                break;
            }
        }
        for (const IR::Block* block : program.post_order_blocks) {
            for (const IR::Inst& inst : block->Instructions()) {
                if (inst.GetOpcode() == IR::Opcode::Discard) {
                    any = true;
                    unresolved |= !LANTERN_DK_MUTANT(PlainDiscardScreen);
                } else if (inst.GetOpcode() == IR::Opcode::DiscardCond) {
                    any = true;
                    roots.push_back(inst.Arg(0));
                } else {
                    continue;
                }
                nested |= std::ranges::find(conditional, block) != conditional.end();
            }
        }
        if (!any) {
            return DiscardKind::None;
        }
        if (nested) {
            AddConditions();
        }
        for (const IR::Value& root : roots) {
            Walk(root, false);
        }
        if (texture) {
            return DiscardKind::Texture;
        }
        return unresolved ? DiscardKind::Unknown : DiscardKind::Screen;
    }

private:
    static bool IsFetch(IR::Opcode op) {
        switch (op) {
        case IR::Opcode::ImageSampleRaw:
        case IR::Opcode::ImageSampleImplicitLod:
        case IR::Opcode::ImageSampleExplicitLod:
        case IR::Opcode::ImageSampleDrefImplicitLod:
        case IR::Opcode::ImageSampleDrefExplicitLod:
        case IR::Opcode::ImageGather:
        case IR::Opcode::ImageGatherDref:
        case IR::Opcode::ImageQueryLod:
        case IR::Opcode::ImageGradient:
        case IR::Opcode::ImageRead:
        case IR::Opcode::LoadBufferU8:
        case IR::Opcode::LoadBufferU16:
        case IR::Opcode::LoadBufferU32:
        case IR::Opcode::LoadBufferU32x2:
        case IR::Opcode::LoadBufferU32x3:
        case IR::Opcode::LoadBufferU32x4:
        case IR::Opcode::LoadBufferU64:
        case IR::Opcode::LoadBufferF32:
        case IR::Opcode::LoadBufferF32x2:
        case IR::Opcode::LoadBufferF32x3:
        case IR::Opcode::LoadBufferF32x4:
        case IR::Opcode::LoadBufferFormatF32:
        case IR::Opcode::LoadSharedU16:
        case IR::Opcode::LoadSharedU32:
        case IR::Opcode::LoadSharedU64:
        case IR::Opcode::ReadConst:
        case IR::Opcode::ReadConstBuffer:
            return true;
        default:
            return false;
        }
    }

    static bool IsOpaqueSource(IR::Opcode op) {
        switch (op) {
        case IR::Opcode::GetScalarRegister:
        case IR::Opcode::GetVectorRegister:
        case IR::Opcode::GetVirtualRegister:
        case IR::Opcode::GetGotoVariable:
        case IR::Opcode::GetScc:
        case IR::Opcode::GetExec:
        case IR::Opcode::GetVcc:
        case IR::Opcode::GetVccLo:
        case IR::Opcode::GetVccHi:
        case IR::Opcode::GetM0:
            return true;
        default:
            return false;
        }
    }

    static bool IsParamRead(const IR::Inst& inst) {
        switch (inst.GetOpcode()) {
        case IR::Opcode::GetAttribute:
        case IR::Opcode::GetAttributeU1:
        case IR::Opcode::GetAttributeU32:
            return IR::IsParam(inst.Arg(0).Attribute());
        default:
            return false;
        }
    }

    void AddConditions() {
        if (conditions_added || LANTERN_DK_MUTANT(NoControlConditions)) {
            return;
        }
        conditions_added = true;
        pending.insert(pending.end(), conditions.begin(), conditions.end());
    }

    bool Spend() {
        if (LANTERN_DK_MUTANT(NoCap)) {
            return true;
        }
        if (++spent > DiscardSliceCap) {
            unresolved = true;
            return false;
        }
        return true;
    }

    void Walk(const IR::Value& root, bool in_coords) {
        std::vector<std::pair<const IR::Inst*, bool>> stack;
        const auto push = [&](const IR::Value& value, bool coords) {
            const IR::Inst* inst = value.TryInst();
            if (inst && (coords ? seen_coords : seen).insert(inst).second) {
                stack.emplace_back(inst, coords);
            }
        };
        push(root, in_coords);
        while (!stack.empty() || !pending.empty()) {
            if (stack.empty()) {
                push(pending.back(), false);
                pending.pop_back();
                continue;
            }
            const auto [inst, coords] = stack.back();
            stack.pop_back();
            if (texture || !Spend()) {
                return;
            }
            const IR::Opcode op = inst->GetOpcode();
            if (IsOpaqueSource(op)) {
                unresolved |= !LANTERN_DK_MUTANT(OpaqueIgnored);
                continue;
            }
            if (IsParamRead(*inst)) {
                if (coords || LANTERN_DK_MUTANT(ParamIsTexture)) {
                    texture = true;
                    return;
                }
                continue;
            }
            if (op == IR::Opcode::Phi) {
                AddConditions();
            }
            const bool fetch = IsFetch(op) && !LANTERN_DK_MUTANT(NoFetchCheck);
            if (fetch && LANTERN_DK_MUTANT(AnyFetchIsTexture)) {
                texture = true;
                return;
            }
            const size_t args = LANTERN_DK_MUTANT(FirstArgOnly) ? std::min<size_t>(inst->NumArgs(), 1)
                                                                : inst->NumArgs();
            for (size_t i = 0; i < args; ++i) {
                push(inst->Arg(i), coords || fetch);
            }
        }
    }

    std::vector<IR::U1> conditions;
    std::vector<IR::Value> pending;
    std::unordered_set<const IR::Inst*> seen;
    std::unordered_set<const IR::Inst*> seen_coords;
    size_t spent = 0;
    bool conditions_added = false;
    bool texture = false;
    bool unresolved = false;
};

[[maybe_unused]] DiscardKind ClassifyDiscards(const IR::Program& program) {
    return DiscardSlicer{}.Classify(program);
}

} // namespace
} // namespace Shader::Optimization
