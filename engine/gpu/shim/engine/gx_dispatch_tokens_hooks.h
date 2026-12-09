// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "gx_dispatch_tokens.h"
#include <cstdint>

namespace BbEngine::GxDispatchTokens {
enum class Site : std::uint8_t { None, SetCs, SetBase, UserData, UserData4, UserData8, UserValue1, UserPointer, CsUserN, CsUser4, CsUser8,
                                 CsValue1, CsPointer, Dispatch, DispatchIndirect, kCount };

Site SiteAt(std::uint64_t offset);
bool Wanted();
bool Start();
bool Comparing();
void OnCall(Site site, const std::uint64_t* args, std::uint64_t caller);
void AtPacket(const std::uint32_t* packet);
void AtDispatch(const std::uint32_t* cs_registers, std::uint64_t indirect_va, std::uint32_t reads);
}
