// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>
#include "bbport_toggles.h"
#include "common/assert.h"
#include "engine/fetch_shape.h"
#include "shader_recompiler/frontend/decode.h"
#include "shader_recompiler/frontend/fetch_shader.h"

namespace Shader::Gcn {

/**
 * s_load_dwordx4 s[8:11], s[2:3], 0x00
 * s_load_dwordx4 s[12:15], s[2:3], 0x04
 * s_load_dwordx4 s[16:19], s[2:3], 0x08
 * s_waitcnt     lgkmcnt(0)
 * buffer_load_format_xyzw v[4:7], v0, s[8:11], 0 idxen
 * buffer_load_format_xyz v[8:10], v0, s[12:15], 0 idxen
 * buffer_load_format_xy v[12:13], v0, s[16:19], 0 idxen
 * s_waitcnt     0
 * s_setpc_b64   s[0:1]

 * s_load_dwordx4  s[4:7], s[2:3], 0x0
 * s_waitcnt       lgkmcnt(0)
 * buffer_load_format_xyzw v[4:7], v0, s[4:7], 0 idxen
 * s_load_dwordx4  s[4:7], s[2:3], 0x8
 * s_waitcnt       lgkmcnt(0)
 * buffer_load_format_xyzw v[8:11], v0, s[4:7], 0 idxen
 * s_waitcnt       vmcnt(0) & expcnt(0) & lgkmcnt(0)
 * s_setpc_b64     s[0:1]

 * A normal fetch shader looks like the above, the instructions are generated
 * using input semantics on cpu side. Load instructions can either be separate or interleaved
 * We take the reverse way, extract the original input semantics from these instructions.
 **/

static bool IsTypedBufferLoad(const Gcn::GcnInst& inst) {
    return inst.opcode == Opcode::TBUFFER_LOAD_FORMAT_X ||
           inst.opcode == Opcode::TBUFFER_LOAD_FORMAT_XY ||
           inst.opcode == Opcode::TBUFFER_LOAD_FORMAT_XYZ ||
           inst.opcode == Opcode::TBUFFER_LOAD_FORMAT_XYZW;
}

namespace {
constexpr u32 kRefusedReports = 8;
std::atomic<u32> refused_reports{0};

constexpr u32 kReportedWords = 4;

std::nullopt_t Refuse(const u32* code, const u32* read_end, const char* what, u32 value) {
    if (refused_reports.fetch_add(1, std::memory_order_relaxed) < kRefusedReports) {
        char words[kReportedWords * 9 + 1] = {};
        const u32 shown = std::min<u32>(kReportedWords, u32(read_end - code));
        for (u32 i = 0; i < shown; ++i) {
            std::snprintf(words + i * 9, sizeof(words) - i * 9, " %08x", code[i]);
        }
        std::printf("Fetch shader at %p refused on the %s: %s %u; first words%s\n",
                    static_cast<const void*>(code),
                    bb_fault_recovers_only ? "thread ahead of the GPU thread (draw preparation or object motion)"
                                           : "GPU command thread",
                    what, value, words);
        std::fflush(stdout);
    }
    return std::nullopt;
}
}

const u32* GetFetchShaderCode(const Info& info, u32 sgpr_base) {
    const u32* code;
    std::memcpy(&code, &info.UserData()[sgpr_base], sizeof(code));
    return code;
}

std::optional<FetchShaderData> ParseFetchShader(const Shader::Info& info) {
    if (!info.has_fetch_shader) {
        return std::nullopt;
    }
    if (fetch_override) return *fetch_override; // fetch_override

    const auto* code = GetFetchShaderCode(info, info.fetch_shader_sgpr_base);

    // bbport: the pipeline cache parses the fetch shader on every draw. Results are cached
    // per thread by code address and revalidated against a copy of the code, which is
    // much cheaper than decoding it again.
    struct CachedParse {
        std::vector<u32> code;
        FetchShaderData data;
    };
    thread_local std::unordered_map<const u32*, CachedParse> cache;
    if (const auto it = cache.find(code);
        !BbToggle::Disabled(BbToggle::FetchShaderCache) && it != cache.end() &&
        std::memcmp(code, it->second.code.data(), it->second.code.size() * sizeof(u32)) == 0) {
        return it->second.data;
    }

    FetchShaderData data{};
    GcnCodeSlice code_slice(code, code + std::numeric_limits<u32>::max());
    GcnDecodeContext decoder;

    struct VsharpLoad {
        u32 dword_offset{};
        u32 base_sgpr{};
    };
    std::array<VsharpLoad, 104> loads{};

    u32 semantic_index = 0;
    while (!code_slice.atEnd()) {
        const auto inst = decoder.decodeInstruction(code_slice);
        data.size += inst.length;

        if (inst.opcode == Opcode::S_SETPC_B64) {
            break;
        }

        if (inst.inst_class == InstClass::ScalarMemRd) {
            if (!BbEngine::FetchShape::LoadFits(inst.dst[0].code)) {
                return Refuse(code, code_slice.position(), "a record load into s", inst.dst[0].code);
            }
            loads[inst.dst[0].code] = VsharpLoad{inst.control.smrd.offset, inst.src[0].code * 2};
            continue;
        }

        if (inst.opcode == Opcode::V_ADD_I32) {
            const auto vgpr = inst.dst[0].code;
            const auto sgpr = s8(inst.src[0].code);
            switch (BbEngine::FetchShape::OffsetOf(vgpr)) {
            case BbEngine::FetchShape::Offset::Vertex:
                data.vertex_offset_sgpr = sgpr;
                break;
            case BbEngine::FetchShape::Offset::Instance:
                data.instance_offset_sgpr = sgpr;
                break;
            case BbEngine::FetchShape::Offset::Unknown:
                return Refuse(code, code_slice.position(), "v_add_i32 into v", vgpr);
            }
        }

        if (inst.inst_class == InstClass::VectorMemBufFmt) {
            if (!BbEngine::FetchShape::RecordFits(inst.src[2].code)) {
                return Refuse(code, code_slice.position(), "an element load from record s", inst.src[2].code * 4);
            }
            // SRSRC is in units of 4 SPGRs while SBASE is in pairs of SGPRs
            const u32 base_sgpr = inst.src[2].code * 4;
            auto& attrib = data.attributes.emplace_back();
            attrib.semantic = semantic_index++;
            attrib.dest_vgpr = inst.src[1].code;
            attrib.num_elements = inst.control.mubuf.count;
            attrib.sgpr_base = loads[base_sgpr].base_sgpr;
            attrib.dword_offset = loads[base_sgpr].dword_offset;
            attrib.inst_offset = inst.control.mtbuf.offset;
            attrib.instance_data = inst.src[0].code;
            if (IsTypedBufferLoad(inst)) {
                attrib.data_format = inst.control.mtbuf.dfmt;
                attrib.num_format = inst.control.mtbuf.nfmt;
            }
        }
    }

    if (cache.size() >= 4096) {
        cache.clear();
    }
    cache[code] = CachedParse{std::vector<u32>(code, code_slice.position()), data};
    return data;
}

} // namespace Shader::Gcn
