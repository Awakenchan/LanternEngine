// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

#ifdef GAME_HEAPS_TRIALS
inline int heap_watch_trial = 0;
#define HEAP_WATCH_PICK(trial, shipped, wrong) (heap_watch_trial == (trial) ? (wrong) : (shipped))
#define HEAP_WATCH_CONSTEXPR inline
#else
#define HEAP_WATCH_PICK(trial, shipped, wrong) (shipped)
#define HEAP_WATCH_CONSTEXPR constexpr
#endif

namespace BbEngine::GraphicsHeapsRules {
using u64 = std::uint64_t;

constexpr u64 kMiB = u64(1) << 20;
constexpr u64 kHeapSlots[2] = {0x5699c18, 0x5699c20};
constexpr u64 kHeapTableWords[2] = {0x4736dd8, 0x4736de0};
constexpr const char* kHeapNames[2] = {"GFX_GraphicsPrivate", "GFX_GraphicsPrivateB"};
constexpr u64 kSegregatedHeapVtable = 0x53aedc0;
constexpr u64 kWrapperInner = 8;
constexpr u64 kInnerCore = 0x28;
constexpr u64 kCoreFree = 0, kCoreTotal = 1, kCoreCount = 3, kCoreLastNode = 5, kCoreStart = 10, kCoreEnd = 11;
constexpr u64 kCoreWords = 12;
constexpr u64 kNodeAddress = 2, kNodeBin = 4, kNodeWords = 5;
constexpr u64 kReportStep = 32 * kMiB;
constexpr unsigned kSampleFrames = 60;

struct Core {
    u64 free = 0, total = 0, count = 0, start = 0, end = 0;
};

struct LastNode {
    u64 address = 0;
    bool free = false;
};

struct Sample {
    bool ok = false;
    u64 total = 0, used = 0, top = 0, count = 0;
};

HEAP_WATCH_CONSTEXPR Sample Measure(const Core& core, const LastNode& last, u64 table_size) {
    Sample s;
    if (core.total != HEAP_WATCH_PICK(1, table_size, core.total) || core.end <= core.start ||
        core.end - core.start != core.total || core.free > core.total ||
        last.address < core.start || last.address > core.end) {
        return s;
    }
    s.total = core.total;
    s.used = core.total - core.free;
    s.top = (HEAP_WATCH_PICK(2, last.free, !last.free) ? last.address : core.end) - core.start;
    s.count = core.count;
    s.ok = HEAP_WATCH_PICK(3, s.top >= s.used, true);
    return s;
}

struct Peak {
    u64 used = 0, top = 0, total = 0;
};

HEAP_WATCH_CONSTEXPR bool Raise(Peak& peak, const Sample& s) {
    if (!s.ok) return false;
    bool grew = false;
    if (s.used > peak.used) {
        peak.used = s.used;
        grew = true;
    }
    if (s.top > HEAP_WATCH_PICK(4, peak.top, ~u64(0))) {
        peak.top = s.top;
        grew = true;
    }
    peak.total = s.total;
    return grew;
}

HEAP_WATCH_CONSTEXPR bool Due(const Peak& peak, const Peak& printed) {
    if (printed.total == 0) return peak.total != 0;
    return peak.used >= printed.used + HEAP_WATCH_PICK(5, kReportStep, ~u64(0) / 2) ||
           peak.top >= printed.top + kReportStep || peak.total != printed.total;
}

HEAP_WATCH_CONSTEXPR u64 Room(const Peak& peak) {
    return peak.total > peak.top ? peak.total - HEAP_WATCH_PICK(6, peak.top, peak.used) : 0;
}

constexpr int kTrials = 6;

}
