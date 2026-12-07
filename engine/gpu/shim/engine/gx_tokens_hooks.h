// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "gx_tokens.h"
#include <cstdint>

namespace BbEngine::GxTokens {
void Start(bool records_on);
bool Writing();
void Enter(std::uint64_t context);
void AtStamp(std::uint64_t record_address, std::uint64_t record, std::uint64_t sequence);
bool StageAWanted();
void StageAPacket(const std::uint32_t* packet);
void AtRecord(bool asked, std::uint64_t record, std::uint64_t sequence, const BbNativeCalls::DrawRecord& drawn);
void StageAEnd();
}
