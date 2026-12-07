// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <vector>
#include "engine/gx_shader_store.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/renderer_vulkan/vk_pipeline_creation_rules.h"

namespace Vulkan::CreationLift {

using Creation = BbEngine::GxShaderStore::ComputeCreation;

struct Lifted {
    std::array<std::uint32_t, kStageWords> user_data{};
    std::vector<std::uint32_t> code;
    Shader::RuntimeInfo runtime{};
    Shader::Info info;
    std::vector<std::uint32_t> spv;
};

enum class Took : std::uint8_t { Ready, Lifting, Declined, Never };

bool Predict(Shader::Info& info);
void Start(const Shader::Profile& profile);
void Queue(Creation&& creation);
Took Take(std::uint64_t hash, std::unique_ptr<Lifted>* out);
void NoteAdopted(bool adopted);
void NoteFirstDispatch(bool used);
void Print();

}
