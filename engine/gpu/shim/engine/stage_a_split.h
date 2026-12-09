// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace BbEngine::StageASplit {
using u32 = std::uint32_t;
using u64 = std::uint64_t;

enum Part : u32 { Commands, Checks, Apply, Drain, DrawHandler, OtherHandler, Tail, kParts };
inline constexpr std::array<const char*, kParts> kPartNames = {
    "queued commands check", "record, census and timing checks", "register apply", "draw pipe drain and deferred signals",
    "draw handlers", "other handlers", "after the handler"};

struct Stamps {
    u64 start = 0, commands = 0, checks = 0, apply = 0, drain = 0, handler = 0, end = 0;
};

struct Tally {
    std::array<u64, kParts> ticks{};
    u64 timed = 0, packets = 0, draws = 0;
};

inline u64 Span(u64 from, u64 to) {
    return to > from ? to - from : 0;
}

inline void Add(Tally& t, const Stamps& s, bool is_draw) {
    t.ticks[Commands] += Span(s.start, s.commands);
    t.ticks[Checks] += Span(s.commands, s.checks);
    t.ticks[Apply] += Span(s.checks, s.apply);
    t.ticks[Drain] += Span(s.apply, s.drain);
    t.ticks[is_draw ? DrawHandler : OtherHandler] += Span(s.drain, s.handler);
    t.ticks[Tail] += Span(s.handler, s.end);
    ++t.timed;
}

inline void Count(Tally& t, bool is_draw) {
    ++t.packets;
    t.draws += is_draw ? 1 : 0;
}

inline double UsPerDraw(const Tally& t, Part p, u64 sampling, double ticks_per_us) {
    if (!t.draws || ticks_per_us <= 0.0) return 0.0;
    return double(t.ticks[p]) * double(sampling) / ticks_per_us / double(t.draws);
}

inline std::size_t Format(char* out, std::size_t size, const Tally& t, u64 sampling, double ticks_per_us) {
    if (!size) return 0;
    out[0] = 0;
    if (!t.draws || ticks_per_us <= 0.0) return 0;
    double walk = 0.0;
    for (u32 p = 0; p < kParts; ++p) {
        if (p != DrawHandler) walk += UsPerDraw(t, Part(p), sampling, ticks_per_us);
    }
    int n = std::snprintf(out, size, "Stage A split (BB_FRAME_STATS, 1 packet in %llu timed, %.2f packets a draw), us/draw:",
                          static_cast<unsigned long long>(sampling), double(t.packets) / double(t.draws));
    for (u32 p = 0; p < kParts && n > 0 && std::size_t(n) < size; ++p) {
        n += std::snprintf(out + n, size - n, "%s %s %.3f", p ? "," : "", kPartNames[p], UsPerDraw(t, Part(p), sampling, ticks_per_us));
    }
    if (n > 0 && std::size_t(n) < size) n += std::snprintf(out + n, size - n, "; walk without the draw handlers %.3f", walk);
    return n < 0 ? 0 : std::size_t(n) < size ? std::size_t(n) : size - 1;
}

inline Tally g_tally;
}
