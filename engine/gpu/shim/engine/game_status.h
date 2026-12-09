// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>

namespace BbEngine::GameStatus {
bool Install(std::uint8_t* image, std::size_t size);
void Tick();
std::uint32_t CurrentMap();
}
