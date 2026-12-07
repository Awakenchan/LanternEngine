// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "gx_draw_state.h"

namespace BbEngine::GxDrawState {
Mode StartMode();
void Note(Reader reader, const State& state, const AmdGpu::Regs& regs);
}
