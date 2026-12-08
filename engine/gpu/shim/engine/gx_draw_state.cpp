// SPDX-License-Identifier: GPL-3.0-or-later
#include "gx_draw_state_hooks.h"
#include "../lantern_switches.h"
#include "batch.h"
#include "engine_state.h"
#include "proof_box.h"

#include <atomic>
#include <chrono>
#include <cstdio>

namespace BbEngine::GxDrawState {
namespace {
constexpr u64 kReportEvery = 4096;
constexpr auto kReportSeconds = std::chrono::seconds(10);

struct Tally {
    std::atomic<u64> checked{0}, differ{0};
    std::atomic<bool> logged{false};
};
std::array<Tally, kReaders> g_tally;
std::atomic<u64> g_notes{0};
std::atomic<long long> g_last_report{0};
Batch::Step* g_step = nullptr;

long long NowSeconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void Report() {
    char line[2048];
    int used = std::snprintf(line, sizeof line, "GX draw state (LANTERN_GX_DRAW_STATE=2): readers against the registers:");
    for (u32 r = 0; r < kReaders && used > 0 && std::size_t(used) < sizeof line; ++r) {
        used += std::snprintf(line + used, sizeof line - used, "%s %s checked %llu differ %llu", r ? "," : "", kReaderNames[r],
                              static_cast<unsigned long long>(g_tally[r].checked.load(std::memory_order_relaxed)),
                              static_cast<unsigned long long>(g_tally[r].differ.load(std::memory_order_relaxed)));
    }
    std::printf("%s\n", line);
}

void MaybeReport() {
    if (g_notes.fetch_add(1, std::memory_order_relaxed) % kReportEvery) return;
    const long long now = NowSeconds();
    long long last = g_last_report.load(std::memory_order_relaxed);
    if (last && now - last < kReportSeconds.count()) return;
    if (!g_last_report.compare_exchange_strong(last, now, std::memory_order_relaxed)) return;
    Report();
}

Mode Begin() {
    const Mode mode = ModeOf(static_cast<int>(Lantern::Switches::Get().gx_draw_state));
    if (mode == Mode::Off) return mode;
    if (mode == Mode::Compare) {
        g_step = Batch::Register("gx-draw-state (draw state block vs the registers at each moved reader)", Batch::Compare);
        Batch::Box(g_step);
        host_log("GX draw state: on (LANTERN_GX_DRAW_STATE=2), each draw's state block is built from the registers and each "
                 "reader moved onto it is compared with the registers it read before");
    } else {
        host_log("GX draw state: on (LANTERN_GX_DRAW_STATE=1), the moved readers read each draw's state block, built from the registers");
    }
    return mode;
}
}

Mode StartMode() {
    static const Mode mode = Begin();
    return mode;
}

void Note(Reader reader, const State& state, const AmdGpu::Regs& regs) {
    if (ProofBox::Closed()) return;
    const u32 field = FirstDifference(state, regs);
    Tally& t = g_tally[u32(reader)];
    t.checked.fetch_add(1, std::memory_order_relaxed);
    const bool same = field == kFields;
    if (!same) {
        t.differ.fetch_add(1, std::memory_order_relaxed);
        if (!t.logged.exchange(true, std::memory_order_relaxed)) {
            std::printf("GX draw state: first difference at %s in %s (block vs registers)\n", kFieldNames[field], kReaderNames[u32(reader)]);
        }
    }
    if (g_step) Batch::Note(g_step, same);
    MaybeReport();
}
}
