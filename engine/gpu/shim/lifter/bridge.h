// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <span>
#include <string>
#include "lifter/container.h"
#include "lifter/container_scan.h"
#include "lifter/lift.h"

namespace Shader {
struct Info;
struct RuntimeInfo;
struct Profile;
namespace Backend {
struct Bindings;
}
} // namespace Shader

namespace Lifter {

enum class Mode : u8 { Off, On, Compare };

Mode GetMode();

Input MakeInput(const Shader::Info& info, const Shader::RuntimeInfo& runtime_before,
                const Shader::Profile& profile, const Shader::Backend::Bindings& start,
                std::span<const u32> code);

bool ContainerEnabled();

std::string CheckDiscovery(const Container::Facts& facts, const CodeFacts& scan, const Output& scanned, u32 num_user);

Container::Facts GuestFacts(std::span<const u32> code);

std::string ContainerInfo(Shader::Info& info, const Shader::RuntimeInfo& rt, const Shader::Profile& profile,
                          std::span<const u32> code, const Container::Facts& facts);

Output LiftContainer(const Shader::Info& info, const Shader::RuntimeInfo& rt, const Shader::Profile& profile,
                     const Shader::Backend::Bindings& start, std::span<const u32> code);

Output LiftContainerInto(Shader::Info& info, const Shader::RuntimeInfo& rt, const Shader::Profile& profile,
                         const Shader::Backend::Bindings& start, std::span<const u32> code, const Shader::Info* layout);

} // namespace Lifter
