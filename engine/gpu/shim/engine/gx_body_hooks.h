// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "gx_bindings.h"
#include "gx_body.h"
#include <cstdint>

namespace BbEngine::GxBody {
void Start(bool records_on);
bool Shadowing();
bool Replacing();
bool Capturing();
void NoteGate(Gate gate);
void Enter(std::uint64_t context, Gate gate);
void Split(std::uint64_t cursor);
void AtRecord(std::uint64_t record_address, std::uint32_t key, bool stamped, const GxBindings::State* state);
bool StageAWanted();
void StageAPacket(const std::uint32_t* packet, bool record_draw);
void StageAEnd();
bool MarkSkipped(std::uint64_t context);
void NoteTakeOff();
bool StageBTakenOff();
bool SkippedRecord();
bool DropSkippedDraw(bool taken, bool carried);
}
