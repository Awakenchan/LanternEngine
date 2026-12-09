// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include "video_core/renderer_vulkan/pipeline_manifest_rules.h"
#include "video_core/renderer_vulkan/vk_pipeline_common.h"

namespace Vulkan::PipelineManifest {

bool On();
void Begin(const std::filesystem::path& folder, const std::vector<std::string>& names);
bool Drop(const std::string& name);
std::uint32_t Background(WarmupJobs& batch, const std::vector<const std::string*>& names, bool clean,
                         std::fstream& guard, const std::filesystem::path& guard_path, std::size_t guard_size);
bool First(const Pipeline& pipeline);
void Taken(char kind, std::uint64_t hash, bool created);
void Save();
void Print();

}
