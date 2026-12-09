// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace BbEngine::CameraTiming {
bool Install(std::uint8_t* image, std::size_t size);
bool Installed();
std::atomic<bool>& Live();
}
