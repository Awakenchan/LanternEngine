// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include "engine/fetch_shape.h"
#include "shader_recompiler/frontend/decode.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"

namespace BbEngine::FetchGuard {

using Parsed = std::optional<Shader::Gcn::FetchShaderData>;

struct Refusal {
    bool any = false;
};

inline constexpr std::uint64_t kLoggedSkips = 8;

inline std::optional<std::uint32_t> CallSgpr(std::span<const std::uint32_t> code) {
    Shader::Gcn::GcnCodeSlice slice(code.data(), code.data() + code.size());
    Shader::Gcn::GcnDecodeContext decoder;
    while (!slice.atEnd()) {
        const auto inst = decoder.decodeInstruction(slice);
        if (inst.opcode == Shader::Gcn::Opcode::S_SWAPPC_B64) {
            return inst.src[0].code;
        }
    }
    return std::nullopt;
}

inline bool FetchStage(Shader::HwStage stage) {
    return stage == Shader::HwStage::Vertex || stage == Shader::HwStage::Export || stage == Shader::HwStage::Local;
}

inline bool SkipNew(Shader::Info& info, Shader::HwStage stage, std::span<const std::uint32_t> code, Parsed& fetch) {
    const auto sgpr = FetchStage(stage) ? CallSgpr(code) : std::optional<std::uint32_t>{};
    if (sgpr && FetchShape::CallFits(*sgpr)) {
        info.has_fetch_shader = true;
        info.fetch_shader_sgpr_base = *sgpr;
        fetch = Shader::Gcn::ParseFetchShader(info);
    }
    return FetchShape::ForCall(sgpr.has_value(), fetch.has_value()) == FetchShape::Draw::Skip;
}

inline bool SkipKnown(const Shader::Info& info, const Parsed& fetch) {
    return FetchShape::ForCall(info.has_fetch_shader, fetch.has_value()) == FetchShape::Draw::Skip;
}

template <class Regs>
bool Refused(const Shader::Info* info, bool worker, Refusal& refusal, std::uint64_t hash, Shader::HwStage stage,
             const Regs& regs) {
    if (info || worker) {
        return false;
    }
    refusal.any = true;
    const std::uint64_t skipped = FetchShape::NoteSkippedDraw();
    if (skipped <= kLoggedSkips) {
        const auto& target = regs.color_buffers[0];
        std::printf("Draw skipped (%llu so far): %s shader %016llx calls a fetch shader that was refused; "
                    "color target 0 at %#llx %ux%u, depth %s\n",
                    static_cast<unsigned long long>(skipped), stage == Shader::HwStage::Vertex ? "vertex" : "vertex-type",
                    static_cast<unsigned long long>(hash), static_cast<unsigned long long>(target ? target.Address() : 0),
                    target ? target.Pitch() : 0u, target ? target.Height() : 0u,
                    regs.depth_buffer.DepthValid() ? "on" : "off");
        std::fflush(stdout);
    }
    return true;
}

inline bool Any(const Refusal& refusal) {
    return refusal.any;
}

}
