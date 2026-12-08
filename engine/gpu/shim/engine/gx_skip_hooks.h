// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "gx_skip.h"
#include <cstdint>
#include <span>

namespace BbEngine::GxSkip {
void Start(bool records_on);
bool Shadowing();
void Enter(std::uint64_t context, Gate gate, Call& call);
bool StageAWanted();
void StageAPacket(const std::uint32_t* packet, std::span<const std::uint32_t> file, std::uint32_t compute_words, bool draw);
void AtDraw(std::span<const std::uint32_t> file, const BbNativeCalls::DrawRecord& drawn);
void StageAEnd();
}
