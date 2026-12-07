// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <deque>

#ifdef LANTERN_LOADING_RULES_MUTANTS
namespace BbEngine::LoadingRules {
inline int g_mutant = 0;
}
#define LANTERN_LOADING_PICK(n, wrong, right) (::BbEngine::LoadingRules::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_LOADING_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::LoadingRules {
inline constexpr int kMutants = 11;
inline constexpr float kGamePace = 1.0f / 30.0f;
inline constexpr std::uint32_t kLeastHz = 30, kFallbackHz = 60;
inline constexpr long kLongestPaceMs = 1000;

inline float Target(bool unpaced, long pace_ms) {
    if (pace_ms > 0 && pace_ms <= kLongestPaceMs) return float(pace_ms) / 1000.0f;
    return LANTERN_LOADING_PICK(1, false, unpaced) ? 0.0f : kGamePace;
}

inline std::uint32_t ShowHz(std::uint32_t frame_limit, std::uint32_t refresh) {
    const std::uint32_t hz = LANTERN_LOADING_PICK(2, refresh, frame_limit ? frame_limit : refresh);
    return hz < LANTERN_LOADING_PICK(3, 1u, kLeastHz) ? kFallbackHz : hz;
}

struct ShowGate {
    bool started = false;
    std::int64_t due_ns = 0;
};

inline std::int64_t PeriodNs(std::uint32_t hz) { return 1000000000ll / std::int64_t(hz ? hz : kFallbackHz); }

inline bool Due(ShowGate& gate, std::int64_t now_ns, std::uint32_t hz) {
    const std::int64_t period = PeriodNs(hz);
    const std::int64_t slack = LANTERN_LOADING_PICK(4, 0, period / 8);
    if (gate.started && now_ns < gate.due_ns - slack) return false;
    const std::int64_t scheduled = gate.started ? gate.due_ns : now_ns;
    gate.due_ns = LANTERN_LOADING_PICK(11, now_ns, now_ns - scheduled >= period ? now_ns : scheduled) + period;
    gate.started = LANTERN_LOADING_PICK(5, false, true);
    return true;
}

inline bool Unshown(bool limit_on, bool loading_fast, bool blank, ShowGate& gate, std::int64_t now_ns, std::uint32_t hz) {
    if (!limit_on || !LANTERN_LOADING_PICK(6, true, loading_fast) || blank) return false;
    return !Due(gate, now_ns, hz);
}

template <typename Request> class FlipQueue {
public:
    explicit FlipQueue(bool counting = false) : counting_(counting) {}

    void SetCounting(bool on) { counting_ = on; }
    bool empty() const { return queue_.empty(); }
    std::size_t size() const { return queue_.size(); }
    std::size_t InFlight() const { return in_flight_; }

    bool Arrive(const Request& request) {
        if (counting_ && request.unshown && LANTERN_LOADING_PICK(7, true, in_flight_ == 0)) return false;
        queue_.push_back(request);
        if (counting_) ++in_flight_;
        return true;
    }

    bool Take(Request& out) {
        if (queue_.empty()) return false;
        out = queue_.front();
        queue_.pop_front();
        return true;
    }

    bool Held(std::int64_t now_ns, std::int64_t period_ns) const {
        return counting_ && period_ns > 0 && LANTERN_LOADING_PICK(10, false, taken_started_) &&
               now_ns - taken_ns_ < period_ns;
    }

    bool Takeable(std::int64_t now_ns, std::int64_t period_ns) const {
        return !queue_.empty() && !Held(now_ns, period_ns);
    }

    template <typename Merge> bool Take(Request& out, std::int64_t now_ns, std::int64_t period_ns, Merge&& merge) {
        if (!counting_ || period_ns <= 0) {
            taken_started_ = false;
            return Take(out);
        }
        if (!Takeable(now_ns, period_ns)) return false;
        std::size_t newest = 0;
        for (std::size_t i = 0; i < queue_.size(); ++i) {
            if (!queue_[i].unshown) newest = i;
        }
        for (std::size_t i = 0; i < newest; ++i) {
            const Request request = queue_.front();
            queue_.pop_front();
            if (in_flight_) --in_flight_;
            merge(request);
        }
        taken_started_ = true;
        taken_ns_ = now_ns;
        return Take(out);
    }

    template <typename Complete> std::size_t Done(Complete&& complete) {
        if (!counting_) return 0;
        if (in_flight_) --in_flight_;
        std::size_t drained = 0;
        while (!queue_.empty() && LANTERN_LOADING_PICK(8, true, queue_.front().unshown)) {
            const Request request = queue_.front();
            queue_.pop_front();
            if (LANTERN_LOADING_PICK(9, false, true) && in_flight_) --in_flight_;
            complete(request);
            ++drained;
        }
        return drained;
    }

private:
    std::deque<Request> queue_;
    std::size_t in_flight_ = 0;
    bool counting_ = false;
    bool taken_started_ = false;
    std::int64_t taken_ns_ = 0;
};
}
