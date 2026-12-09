// SPDX-License-Identifier: GPL-3.0-or-later
#include "gx_whole_census_stage.h"
#include "../lantern_switches.h"
#include "engine_state.h"
#include "gx_bindings.h"
#include "gx_body_hooks.h"
#include "gx_tokens_hooks.h"
#include "gx_decode_skip.h"
#include "gx_draws.h"
#include "gx_records.h"
#include "gx_whole_census.h"
#include "bbport_native_calls.h"
#include "bbport_sections.h"
#include "video_core/amdgpu/regs.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <memory>
#include <span>

namespace BbEngine::GxWholeCensus {
namespace {
static_assert(kBindingsCovered == GxBindings::Covered);
static_assert(kBindingsLost == GxBindings::NoState);
static_assert(GxBindings::kReasons < kBindingsNotApplied);
static_assert(GxDecodeSkip::kWords == AmdGpu::Regs::NumRegs && GxDecodeSkip::kConfig == AmdGpu::Regs::ConfigRegWordOffset);
static_assert(GxDecodeSkip::kSh == AmdGpu::Regs::ShRegWordOffset && GxDecodeSkip::kContext == AmdGpu::Regs::ContextRegWordOffset);
static_assert(GxDecodeSkip::kUconfig == AmdGpu::Regs::UconfigRegWordOffset && GxDecodeSkip::kBindTag == GxDraws::kBindTag);

constexpr auto kReportEvery = std::chrono::seconds(5);
constexpr u64 kDrawsPerClockCheck = 256;
constexpr std::size_t kLineBytes = 2048;

namespace Skip = GxDecodeSkip;

struct SkipOwner {
    bool started = false;
    Skip::Mode mode = Skip::Mode::Off;
    Skip::Run run;
    std::unique_ptr<Skip::Cover> cover;
    Skip::Counts counts;
    u64 token_index = 0;
    u64 eligible_seen = 0;
    bool difference_logged = false;
};

struct Owner {
    Window window;
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
    u64 since_ticks = BbNativeCalls::Ticks();
    u64 stamped_before = GxRecords::Stamped();
    SkipOwner skip;
};
Owner g_owner;

SkipOwner& StartedSkip() {
    SkipOwner& s = g_owner.skip;
    if (s.started) return s;
    s.started = true;
    s.mode = Skip::ModeOf(static_cast<int>(Lantern::Switches::Get().decode_skip));
    s.cover = std::make_unique<Skip::Cover>();
    if (s.mode == Skip::Mode::Off) {
        host_log("Decode skip: census only, one token draw in %u judged (LANTERN_DECODE_SKIP=0, BB_FRAME_STATS=1 or BB_DRAW_DIAG=1)", Skip::kSampleEvery);
    } else {
        host_log("Decode skip: every eligible token draw judged and its skippable register words compared with the decoded ones "
                 "(LANTERN_DECODE_SKIP=%d); stage A still decodes every packet in this engine",
                 Skip::ModeNumber(s.mode));
    }
    return s;
}

void NoteSkipToken(const AmdGpu::Regs& regs, const DrawFacts& facts, std::uint64_t record) {
    SkipOwner& s = StartedSkip();
    const GxBindings::State* state = facts.record ? GxRecords::Taken(record) : nullptr;
    Skip::Facts f;
    f.record = facts.record;
    f.payload = state != nullptr;
    f.captured = state && state->whole.captured != 0;
    f.vertex_shader = state && state->whole.vs_bound != 0;
    f.rect_list = facts.rect_list;
    f.hull_or_geometry = facts.hull_or_geometry;
    f.predicated = facts.predicated;
    const Skip::Left left = Skip::LeftOf(f, s.run.overflow);
    Skip::CountToken(s.counts, left);
    const bool eligible = left == Skip::Left::Eligible;
    if (Skip::ShouldJudge(s.mode, s.token_index++)) {
        std::array<GxWhole::Value, GxWhole::kMaxValues> values;
        const u32 count = eligible ? GxWhole::RegistersFromRecord(*state, false, std::span<GxWhole::Value, GxWhole::kMaxValues>(values)) : 0;
        s.cover->Build(std::span<const GxWhole::Value>(values.data(), count));
        const Skip::Judged judged = Skip::Judge(s.run, *s.cover);
        Skip::CountJudged(s.counts, left, judged);
        if (eligible && s.mode != Skip::Mode::Off) {
            const Skip::Compared compared = Skip::CompareSkipped(s.run, judged, *s.cover, std::span<const u32>(regs.reg_array));
            Skip::CountCompare(s.counts, compared);
            if (compared.differ && !s.difference_logged) {
                s.difference_logged = true;
                char line[256];
                Skip::FormatDifference(line, sizeof line, compared.first, s.eligible_seen);
                std::printf("%s\n", line);
            }
        }
    }
    s.eligible_seen += eligible;
    Skip::Clear(s.run);
}

void ReportSkip() {
    SkipOwner& s = g_owner.skip;
    if (!s.started) return;
    char line[kLineBytes];
    Skip::FormatLine(line, sizeof line, s.mode, s.counts);
    std::printf("%s\n", line);
    s.counts = {};
}

void MaybeReport() {
    Owner& owner = g_owner;
    if (Total(owner.window) % kDrawsPerClockCheck != 0) return;
    const auto now = std::chrono::steady_clock::now();
    if (now - owner.since < kReportEvery) return;
    const u64 ticks = BbNativeCalls::Ticks();
    const double secs = std::chrono::duration<double>(now - owner.since).count();
    const double ticks_per_us =
        BbSections::Enabled() && ticks > owner.since_ticks ? double(ticks - owner.since_ticks) / (secs * 1e6) : 0.0;
    const u64 stamped = GxRecords::Stamped();
    owner.window.stamped = stamped - owner.stamped_before;
    char line[kLineBytes];
    Format(owner.window, ticks_per_us, line, sizeof(line));
    std::printf("%s\n", line);
    ReportSkip();
    Restart(owner.window);
    owner.since = now;
    owner.since_ticks = ticks;
    owner.stamped_before = stamped;
}
}

static bool CensusOn() {
    static const bool on = Lantern::DrawDiag();
    return on;
}

static bool BodyOn() {
    static const bool on = GxBody::StageAWanted();
    return on;
}

static bool TokensOn() {
    static const bool on = GxTokens::StageAWanted();
    return on;
}

bool Wanted() {
    return CensusOn() || BodyOn() || TokensOn();
}

void OnPacket(const std::uint32_t* packet, bool token_draw) {
    if (BodyOn()) GxBody::StageAPacket(packet, token_draw);
    if (TokensOn() && !token_draw) GxTokens::StageAPacket(packet);
    if (!CensusOn()) return;
    const u32 header = packet[0];
    const u32 opcode = (header >> 8) & 0xff;
    const u32 count = ((header >> 16) & 0x3fff) + 1;
    const bool bind_tag = count > 1 && packet[1] == GxDraws::kBindTag;
    NotePm4(g_owner.window, opcode, count + 1, bind_tag, token_draw);
    SkipOwner& skip = StartedSkip();
    if (Skip::NotePacket(skip.run, std::span<const u32>(packet, count + 1), token_draw) == Skip::Kind::Stop) ++skip.counts.stops;
    if (IsDrawOpcode(opcode) && !token_draw) MaybeReport();
}

void OnTokenDraw(const AmdGpu::Regs& regs, std::uint32_t predicate, std::uint64_t record, Vulkan::Rasterizer& rasterizer) {
    if (!CensusOn()) return;
    DrawFacts facts;
    facts.token = true;
    facts.records_on = GxRecords::On();
    facts.records_used = GxRecords::Compared() || GxRecords::Used();
    facts.rect_list = regs.primitive_type == AmdGpu::PrimitiveType::RectList;
    facts.hull_or_geometry = regs.stage_enable.hs_en || regs.stage_enable.gs_en;
    facts.predicated = predicate != 0;
    facts.record = record != 0;
    facts.verdict = rasterizer.TakeGxWholeVerdict();
    NoteToken(g_owner.window, facts);
    NoteSkipToken(regs, facts, record);
    MaybeReport();
}

void OnPacketTicks(std::uint64_t ticks, bool draw_packet) {
    if (!CensusOn()) return;
    if (!BbSections::Enabled()) return;
    NoteTicks(g_owner.window, ticks, draw_packet);
}

void OnFlip() {
    if (!CensusOn()) return;
    ++g_owner.window.frames;
    ++g_owner.skip.counts.frames;
    NoteOutside(g_owner.window);
}

void OnSubmissionEnd() {
    if (BodyOn()) GxBody::StageAEnd();
    if (TokensOn()) GxTokens::StageAEnd();
    if (!CensusOn()) return;
    ++g_owner.window.submissions;
    NoteOutside(g_owner.window);
}

void OnConstantEngine(std::size_t dwords) {
    if (!CensusOn()) return;
    if (!dwords) return;
    ++g_owner.window.ce_buffers;
    g_owner.window.ce_dwords += dwords;
}
}
