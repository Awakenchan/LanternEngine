// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/regs_shader.h"
#include "video_core/amdgpu/resource.h"

#ifdef LANTERN_CREATION_LIFT_MUTANTS
namespace Vulkan::CreationLift {
inline int g_mutant = 0;
}
#define LANTERN_CREATION_PICK(n, wrong, right) (::Vulkan::CreationLift::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_CREATION_PICK(n, wrong, right) (right)
#endif

namespace Vulkan::CreationLift {

inline constexpr int kMutants = 10;
inline constexpr std::size_t kStageWords = 16, kRsrc1 = 4, kRsrc2 = 5, kThreadX = 6;
inline constexpr std::uint32_t kPredictedRecords = 0x10000;

inline AmdGpu::ComputeProgram ProgramOf(std::span<const std::uint32_t> stage) {
    AmdGpu::ComputeProgram cs{};
    if (stage.size() < kThreadX + 3) return cs;
    const std::uint32_t settings[2] = {stage[kRsrc1], stage[LANTERN_CREATION_PICK(1, kRsrc1, kRsrc2)]};
    static_assert(sizeof(cs.settings) == sizeof(settings));
    std::memcpy(&cs.settings, settings, sizeof settings);
    std::memcpy(&cs.num_thread_x, &stage[kThreadX], sizeof(std::uint32_t));
    std::memcpy(&cs.num_thread_y, &stage[kThreadX + 1], sizeof(std::uint32_t));
    std::memcpy(&cs.num_thread_z, &stage[LANTERN_CREATION_PICK(2, kThreadX + 1, kThreadX + 2)], sizeof(std::uint32_t));
    return cs;
}

inline void FillCompute(Shader::RuntimeInfo& info, const AmdGpu::ComputeProgram& cs) {
    info.props.num_user_data = cs.settings.num_user_regs;
    info.props.num_allocated_vgprs = cs.settings.num_vgprs * LANTERN_CREATION_PICK(3, 1u, 4u);
    info.props.fp_denorm_mode32 = cs.settings.fp_denorm_mode32;
    info.props.fp_denorm_mode16_64 = cs.settings.fp_denorm_mode64;
    info.props.fp_round_mode32 = cs.settings.fp_round_mode32;
    info.props.fp_round_mode16_64 = cs.settings.fp_round_mode64;
    info.hw.cs.workgroup_size = {cs.num_thread_x.full, cs.num_thread_y.full, cs.num_thread_z.full};
    info.hw.cs.tgid_enable = {cs.IsTgidEnabled(0), cs.IsTgidEnabled(LANTERN_CREATION_PICK(4, 0u, 1u)), cs.IsTgidEnabled(2)};
    info.hw.cs.shared_memory_size = cs.SharedMemSize();
}

inline AmdGpu::Buffer PredictedBuffer(bool formatted) {
    AmdGpu::Buffer buffer{};
    buffer.base_address = 1;
    buffer.num_records = LANTERN_CREATION_PICK(5, 0u, kPredictedRecords);
    buffer.dst_sel_x = std::uint32_t(AmdGpu::CompSwizzle::Red);
    buffer.dst_sel_y = std::uint32_t(AmdGpu::CompSwizzle::Green);
    buffer.dst_sel_z = std::uint32_t(AmdGpu::CompSwizzle::Blue);
    buffer.dst_sel_w = std::uint32_t(AmdGpu::CompSwizzle::Alpha);
    if (LANTERN_CREATION_PICK(6, !formatted, formatted)) {
        buffer.data_format = std::uint32_t(AmdGpu::DataFormat::Format32_32_32_32);
        buffer.num_format = std::uint32_t(AmdGpu::NumberFormat::Float);
    }
    return buffer;
}

inline AmdGpu::Image PredictedImage(bool depth, bool array) {
    AmdGpu::Image image = AmdGpu::Image::Null(depth);
    image.base_address = LANTERN_CREATION_PICK(7, 0u, 1u);
    if (array) image.type = std::uint64_t(AmdGpu::ImageType::Color2DArray);
    return image;
}

template <class Sharp, class Fetch>
inline bool Place(std::vector<std::uint32_t>& flat, const Fetch& fetch, const Sharp& sharp, std::uint32_t unknown) {
    constexpr std::size_t n = sizeof(Sharp) / sizeof(std::uint32_t);
    std::uint32_t words[n];
    std::memcpy(words, &sharp, sizeof words);
    for (std::size_t i = 0; i < n && i < fetch.offsets.size(); ++i) {
        if (LANTERN_CREATION_PICK(8, false, !((fetch.load_mask >> i) & 1))) continue;
        const std::uint32_t at = fetch.offsets[i];
        if (at == unknown || at >= LANTERN_CREATION_PICK(9, at + 1, std::uint32_t(flat.size())))
            return LANTERN_CREATION_PICK(10, true, false);
        flat[at] = words[i];
    }
    return true;
}

}
