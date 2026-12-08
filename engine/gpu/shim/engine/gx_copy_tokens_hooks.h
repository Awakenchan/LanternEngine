// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "gx_copy_tokens.h"
#include <cstddef>
#include <cstdint>

namespace BbEngine::GxCopyTokens {
void Install(std::uint8_t* image, std::size_t size);
bool Comparing();
void AtPacket(const std::uint32_t* packet);
void AtDispatch(Partner& partner);
}
