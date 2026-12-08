// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>

namespace BbEngine::DcxInflate {
enum class Installed : std::uint8_t { NotAsked, NoDecoder, Refused, Yes };
Installed Install(std::uint8_t* image, std::size_t size) noexcept;
void Report() noexcept;
}
