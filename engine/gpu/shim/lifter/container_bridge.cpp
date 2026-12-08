// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include "lifter/bridge.h"
#include "lifter/container_scan.h"
#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/runtime_info.h"

namespace Lifter {

namespace {

constexpr u16 Unknown = Shader::UNKNOWN_LOCATION;

struct Table {
    std::vector<FlatEntry> entries;

    u16 At(u16 parent, u32 offset) {
        for (const FlatEntry& entry : entries) {
            if (entry.parent == parent && entry.offset == offset) {
                return entry.flat;
            }
        }
        const u16 flat = u16(Shader::Native::TablePlan::FirstFlat + entries.size());
        entries.push_back({parent, offset, flat});
        return flat;
    }

    const FlatEntry* Of(u16 flat) const {
        const u32 first = Shader::Native::TablePlan::FirstFlat;
        return flat >= first && flat - first < entries.size() ? &entries[flat - first] : nullptr;
    }
};

template <class T>
bool FetchOf(const Sharp& sharp, u32 dwords, Shader::SharpFetch<T>& fetch) {
    fetch.offsets.fill(Unknown);
    fetch.immediates.fill(0);
    fetch.load_mask = 0;
    for (u32 i = 0; i < dwords; ++i) {
        if ((sharp.unknown >> i) & 1) {
            return false;
        }
        if (sharp.flat[i] != NoFlat) {
            fetch.offsets[i] = sharp.flat[i];
            fetch.load_mask |= u8(1u << i);
        } else {
            fetch.offsets[i] = 0;
            fetch.immediates[i] = sharp.imm[i];
        }
    }
    return true;
}

std::string PlaceCheck(const Container::Facts& facts, const Table& table, const Sharp& sharp, Container::Kind kind) {
    using Container::Kind;
    if (sharp.flat[0] == NoFlat) {
        return {};
    }
    const u16 flat = sharp.flat[0];
    Container::Place place;
    if (flat < Container::UserRegs) {
        place = Container::InUserData(facts, flat);
    } else if (const FlatEntry* entry = table.Of(flat)) {
        if (entry->parent >= Container::UserRegs) {
            return {};
        }
        place = Container::InTable(facts, entry->parent, entry->offset);
        if (place.kind == Kind::Pointer) {
            return {};
        }
    }
    if (place.kind == kind || (kind == Kind::Buffer && place.kind == Kind::Image)) {
        return {};
    }
    return "a resource outside its usage slot (flat " + std::to_string(flat) + ")";
}

} // namespace

std::string CheckDiscovery(const Container::Facts& facts, const CodeFacts& scan, const Output& scanned, u32 num_user) {
    if (!facts.ok()) {
        return "no usage slots";
    }
    if (!scan.ok) {
        return "control flow";
    }
    if (!scanned.ok()) {
        return "discovery: " + scanned.decline;
    }
    for (u32 reg = 0; reg < Container::UserRegs && reg < num_user; ++reg) {
        if (scan.reads.Reads(reg) && !Container::Covers(facts, reg)) {
            return "reads s" + std::to_string(reg) + " outside the usage slots";
        }
    }
    const Table table{scanned.flat_table};
    for (u32 i = 0; i < table.entries.size(); ++i) {
        const FlatEntry& entry = table.entries[i];
        if (entry.flat != Shader::Native::TablePlan::FirstFlat + i) {
            return "flat table order";
        }
        if (entry.parent < Container::UserRegs && !((facts.pointer_mask >> entry.parent) & 1)) {
            return "table root s" + std::to_string(entry.parent) + " outside the pointer slots";
        }
    }
    Shader::SharpFetch<AmdGpu::Buffer> vsharp{};
    Shader::SharpFetch<AmdGpu::Image> tsharp{};
    Shader::SharpFetch<AmdGpu::Sampler> ssharp{};
    for (const BufferSlot& slot : scanned.buffers) {
        if (slot.kind == BufferKind::Other) {
            return "buffer kind";
        }
        if (slot.kind != BufferKind::Guest) {
            continue;
        }
        if (!FetchOf(slot.sharp, 4, vsharp)) {
            return "V# built by the code";
        }
        if (auto why = PlaceCheck(facts, table, slot.sharp, Container::Kind::Buffer); !why.empty()) {
            return why;
        }
    }
    for (const ImageSlot& slot : scanned.images) {
        if (slot.mip_fallback) {
            return "image mip fallback";
        }
        if (!FetchOf(slot.sharp, slot.r128 ? 4 : 8, tsharp)) {
            return "T# built by the code";
        }
        if (auto why = PlaceCheck(facts, table, slot.sharp, Container::Kind::Image); !why.empty()) {
            return why;
        }
    }
    for (const SamplerSlot& slot : scanned.samplers) {
        if (!FetchOf(slot.sharp, 4, ssharp)) {
            return "S# built by the code";
        }
        if (auto why = PlaceCheck(facts, table, slot.sharp, Container::Kind::Sampler); !why.empty()) {
            return why;
        }
    }
    return {};
}

bool ContainerEnabled() {
    static const bool on = [] {
        const char* env = std::getenv("LANTERN_LIFTER_CONTAINER");
        return env && std::strcmp(env, "1") == 0;
    }();
    return on;
}

Container::Facts GuestFacts(std::span<const u32> code) {
    if (code.size() < 2 || code[0] != Container::FirstGcnWord) {
        return {};
    }
    const std::size_t dwords = (std::size_t(code[1]) + 1) * 2 + Container::FooterBytes / 4;
    return Container::Parse({reinterpret_cast<const u8*>(code.data()), dwords * 4}, 0);
}

std::string ContainerInfo(Shader::Info& info, const Shader::RuntimeInfo& rt, const Shader::Profile& profile,
                          std::span<const u32> code, const Container::Facts& facts) {
    using Shader::HwStage;
    using Shader::SwStage;
    if (!facts.ok()) {
        return "no usage slots";
    }
    const bool vertex = info.hw_stage == HwStage::Vertex && info.sw_stage == SwStage::Vertex;
    if (!vertex && info.hw_stage != HwStage::Fragment && info.hw_stage != HwStage::Compute) {
        return "stage";
    }
    const DecodeResult decoded = Decode(code);
    if (decoded.bad_at != 0xffffffff) {
        return "decode";
    }
    const CodeFacts scan = ScanCode(decoded);
    const u32 num_user = rt.props.num_user_data;
    info.buffers.clear();
    info.images.clear();
    info.samplers.clear();
    info.fmasks.clear();
    info.ud_mask = {};
    info.table_plan = {};
    info.srt_info = {};
    info.has_readconst = false;
    info.has_fetch_shader = vertex && facts.fetch_sgpr >= 0;
    info.fetch_shader_sgpr_base = info.has_fetch_shader ? u32(facts.fetch_sgpr) : 0;

    Input probe = MakeInput(info, rt, profile, Shader::Backend::Bindings{}, code);
    probe.user_clip_plane_mask = 0;
    probe.discover = true;
    probe.ud_push.fill(-1);
    const Output scanned = Lift(probe);
    if (auto why = CheckDiscovery(facts, scan, scanned, num_user); !why.empty()) {
        return why;
    }
    const Table table{scanned.flat_table};

    const bool skip = (profile.uniform_stage_skip >> u32(info.sw_stage)) & 1;
    for (const BufferSlot& slot : scanned.buffers) {
        Shader::BufferResource res{};
        res.used_types = Shader::IR::Type::U32;
        switch (slot.kind) {
        case BufferKind::Flatbuf:
            res.buffer_type = Shader::BufferType::Flatbuf;
            res.is_uniform = profile.uniform_constant_buffers && !profile.flatbuf_storage && !skip;
            info.has_readconst = true;
            break;
        case BufferKind::Gds:
            res.buffer_type = Shader::BufferType::GdsBuffer;
            res.is_written = true;
            break;
        case BufferKind::Guest: {
            FetchOf(slot.sharp, 4, res.sharp_fetch);
            res.buffer_type = Shader::BufferType::Guest;
            res.is_written = slot.written;
            res.is_formatted = slot.formatted;
            res.only_const_reads = !slot.not_only_constants;
            res.is_uniform = profile.uniform_constant_buffers && !skip && res.only_const_reads &&
                             !res.is_written && !res.is_formatted;
            break;
        }
        default:
            return "buffer kind";
        }
        info.buffers.push_back(res);
    }
    if (vertex) {
        info.buffers.push_back(Shader::BufferResource{
            .used_types = Shader::IR::Type::F32,
            .buffer_type = Shader::BufferType::ClipPlanes,
        });
    }
    for (const ImageSlot& slot : scanned.images) {
        Shader::ImageResource res{};
        FetchOf(slot.sharp, slot.r128 ? 4 : 8, res.sharp_fetch);
        res.is_depth = slot.depth;
        res.is_atomic = slot.atomic;
        res.is_array = slot.array;
        res.is_written = slot.storage;
        res.is_r128 = slot.r128;
        res.needs_native = slot.native;
        info.images.push_back(res);
    }
    for (const SamplerSlot& slot : scanned.samplers) {
        Shader::SamplerResource res{};
        FetchOf(slot.sharp, 4, res.sharp_fetch);
        res.is_depth = slot.depth;
        info.samplers.push_back(res);
    }

    auto& plan = info.table_plan;
    plan.flat_dwords = Shader::Native::TablePlan::FirstFlat + u32(table.entries.size());
    plan.table_dwords.assign(plan.flat_dwords, 0);
    u32 roots = 0;
    for (const FlatEntry& entry : table.entries) {
        plan.entries.push_back({entry.parent, 0, entry.offset});
        u32& dwords = plan.table_dwords[entry.parent];
        if (dwords == 0) {
            ++plan.tables;
            roots += entry.parent < Shader::Native::TablePlan::FirstFlat;
        }
        dwords = std::max(dwords, entry.offset + 1);
    }
    plan.roots = roots;
    plan.valid = true;
    info.srt_info.flattened_bufsize_dw = plan.flat_dwords;

    info.ud_mask.mask = Container::UserDataMask(facts, scanned.user_values, scanned.table_roots, num_user);
    info.mrt_mask = info.hw_stage == HwStage::Fragment ? scan.mrt_mask : 0;
    info.has_discard = scanned.uses_discard;
    info.discard_kind = scanned.uses_discard ? Shader::DiscardKind::Unknown : Shader::DiscardKind::None;
    info.has_bitwise_xor = scan.has_xor;
    info.uses_tone_curve = false;
    info.from_container = true;
    return {};
}

Output LiftContainer(const Shader::Info& info, const Shader::RuntimeInfo& rt, const Shader::Profile& profile,
                     const Shader::Backend::Bindings& start, std::span<const u32> code) {
    Input in = MakeInput(info, rt, profile, start, code);
    in.opt.strict_sharps = true;
    return Lift(in);
}

static bool HasFlatbuf(const Shader::Info& info) {
    return std::ranges::any_of(info.buffers, [](const Shader::BufferResource& buffer) {
        return buffer.buffer_type == Shader::BufferType::Flatbuf;
    });
}

Output LiftContainerInto(Shader::Info& info, const Shader::RuntimeInfo& rt, const Shader::Profile& profile,
                         const Shader::Backend::Bindings& start, std::span<const u32> code, const Shader::Info* layout) {
    if (!profile.container_lean_flat || !HasFlatbuf(info) || (layout && HasFlatbuf(*layout))) {
        return LiftContainer(info, rt, profile, start, code);
    }
    Shader::Info lean = info;
    lean.buffers.erase(std::remove_if(lean.buffers.begin(), lean.buffers.end(),
                                      [](const Shader::BufferResource& buffer) {
                                          return buffer.buffer_type == Shader::BufferType::Flatbuf;
                                      }),
                       lean.buffers.end());
    lean.has_readconst = false;
    Output lifted = LiftContainer(lean, rt, profile, start, code);
    if (lifted.ok()) {
        info = std::move(lean);
        return lifted;
    }
    if (layout) {
        return lifted;
    }
    return LiftContainer(info, rt, profile, start, code);
}

} // namespace Lifter
