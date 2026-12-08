// SPDX-License-Identifier: GPL-3.0-or-later
#include "graphics_heaps.h"
#include "engine_state.h"
#include "graphics_heaps_rules.h"
#include <array>
#include <cstddef>
#include <cstdio>

namespace BbEngine::GraphicsHeaps {
namespace {
namespace R = GraphicsHeapsRules;
using u64 = std::uint64_t;

constexpr unsigned kTriesBeforeOff = 30;

enum class State : std::uint8_t { Waiting, Watching, Off };

struct Heap {
    State state = State::Waiting;
    unsigned misses = 0;
    R::Peak peak, printed;
    R::Sample now;
};

u64 g_image = 0;
unsigned g_frames = 0;
std::array<Heap, 2> g_heaps;

bool Word(u64 at, u64& out) {
    return host_read_safe(reinterpret_cast<const void*>(at), &out, sizeof out);
}

unsigned long long Mib(u64 bytes) {
    return static_cast<unsigned long long>(bytes / R::kMiB);
}

void Off(std::size_t i, const char* why) {
    g_heaps[i].state = State::Off;
    host_log("Graphics heaps: %s not watched: %s", R::kHeapNames[i], why);
}

void Miss(std::size_t i) {
    Heap& h = g_heaps[i];
    if (h.state == State::Waiting && ++h.misses >= kTriesBeforeOff)
        Off(i, "its heap does not read as the 1.09 segregated heap");
}

void Sample(std::size_t i) {
    Heap& h = g_heaps[i];
    if (h.state == State::Off) return;
    u64 wrapper = 0, vtable = 0, inner = 0, table = 0;
    if (!Word(g_image + R::kHeapSlots[i], wrapper) || !wrapper) return;
    if (!Word(wrapper, vtable) || !Word(g_image + R::kHeapTableWords[i], table)) return Miss(i);
    if (vtable != g_image + R::kSegregatedHeapVtable) return Off(i, "its heap object is not the 1.09 segregated heap");
    std::array<u64, R::kCoreWords> core{};
    std::array<u64, R::kNodeWords> node{};
    if (!Word(wrapper + R::kWrapperInner, inner) || !inner ||
        !host_read_safe(reinterpret_cast<const void*>(inner + R::kInnerCore), core.data(), sizeof core) ||
        !core[R::kCoreLastNode] ||
        !host_read_safe(reinterpret_cast<const void*>(core[R::kCoreLastNode]), node.data(), sizeof node))
        return Miss(i);
    const R::Sample s = R::Measure({.free = core[R::kCoreFree],
                                    .total = core[R::kCoreTotal],
                                    .count = core[R::kCoreCount],
                                    .start = core[R::kCoreStart],
                                    .end = core[R::kCoreEnd]},
                                   {.address = node[R::kNodeAddress], .free = node[R::kNodeBin] != 0}, table);
    if (!s.ok) return Miss(i);
    if (h.state == State::Waiting) {
        h.state = State::Watching;
        host_log("Graphics heaps: watching %s (%llu MiB, the size the heap table gave it); a line each time its "
                 "peak grows by %llu MiB",
                 R::kHeapNames[i], Mib(s.total), Mib(R::kReportStep));
    }
    h.now = s;
    R::Raise(h.peak, s);
}

void Report() {
    bool due = false;
    for (const Heap& h : g_heaps) due = due || (h.state == State::Watching && R::Due(h.peak, h.printed));
    if (!due) return;
    char line[640];
    int at = 0;
    for (std::size_t i = 0; i < g_heaps.size(); ++i) {
        Heap& h = g_heaps[i];
        if (h.state != State::Watching || at < 0 || at >= int(sizeof line)) continue;
        at += std::snprintf(line + at, sizeof line - at,
                            "%s%s peak %llu MiB in use, top %llu of %llu MiB (%llu MiB above it), now %llu MiB in "
                            "%llu blocks",
                            at ? "; " : "", R::kHeapNames[i], Mib(h.peak.used), Mib(h.peak.top), Mib(h.peak.total),
                            Mib(R::Room(h.peak)), Mib(h.now.used), static_cast<unsigned long long>(h.now.count));
        h.printed = h.peak;
    }
    if (at > 0) host_log("Graphics heaps: %s", line);
}
}

void Install(std::uint8_t* image) {
    g_image = reinterpret_cast<u64>(image);
}

void Tick() {
    if (!g_image || ++g_frames < R::kSampleFrames) return;
    g_frames = 0;
    for (std::size_t i = 0; i < g_heaps.size(); ++i) Sample(i);
    Report();
}
}
