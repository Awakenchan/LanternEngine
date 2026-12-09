// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <mutex>

#ifdef LANTERN_LOW_LATENCY_MUTANTS
namespace BbEngine::LowLatency {
inline int g_mutant = 0;
}
#define LANTERN_LOW_LATENCY_PICK(n, wrong, right) (::BbEngine::LowLatency::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_LOW_LATENCY_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::LowLatency {
inline constexpr int kMutants = 12;
inline constexpr double kNsPerMs = 1e6;
inline constexpr std::uint64_t kOverlapWarmupFrames = 600;
inline constexpr long long kOverlapLeakAllocations = 100000;

class OverlapWatch {
public:
    void Pause() { paused_ = true; }

    bool Leaking(long long live, std::uint64_t heap_growths) {
        if (LANTERN_LOW_LATENCY_PICK(10, false, paused_)) {
            paused_ = false;
            frames_ = 0;
            growths_seen_ = heap_growths;
        }
        if (++frames_ < kOverlapWarmupFrames || live < lowest_) {
            lowest_ = live;
            return false;
        }
        return live - lowest_ > kOverlapLeakAllocations || heap_growths != growths_seen_;
    }

    long long Lowest() const { return lowest_; }

private:
    bool paused_ = false;
    std::uint64_t frames_ = 0;
    long long lowest_ = 0;
    std::uint64_t growths_seen_ = 0;
};

template <typename T> class DoneOrder {
public:
    template <typename Done> std::uint64_t Add(const T& item, bool after_present, Done&& done) {
        std::scoped_lock lock{mutex_};
        if (!after_present && LANTERN_LOW_LATENCY_PICK(1, true, queue_.empty())) {
            done(item);
            return 0;
        }
        const std::uint64_t id = ++next_id_;
        queue_.push_back({item, !after_present, id});
        Drain(done);
        return id;
    }

    template <typename Done> void Presented(std::uint64_t id, Done&& done) {
        std::scoped_lock lock{mutex_};
        for (Entry& entry : queue_) {
            if (entry.id == id) {
                entry.ready = true;
                break;
            }
        }
        Drain(done);
    }

    std::uint32_t Pending() const { return pending_.load(std::memory_order_acquire); }

private:
    struct Entry {
        T item;
        bool ready;
        std::uint64_t id;
    };

    template <typename Done> void Drain(Done& done) {
        while (!queue_.empty() && LANTERN_LOW_LATENCY_PICK(11, true, queue_.front().ready)) {
            done(queue_.front().item);
            queue_.pop_front();
        }
        pending_.store(std::uint32_t(queue_.size()), std::memory_order_release);
    }

    std::mutex mutex_;
    std::deque<Entry> queue_;
    std::uint64_t next_id_ = 0;
    std::atomic<std::uint32_t> pending_{0};
};

inline bool LoadingLimitActive(bool switch_on, bool low_latency) {
    return switch_on && LANTERN_LOW_LATENCY_PICK(2, true, !low_latency);
}

inline bool LoadingLimitNow(bool switch_on, bool low_latency, std::uint32_t pending_dones) {
    return LoadingLimitActive(switch_on, low_latency || LANTERN_LOW_LATENCY_PICK(12, false, pending_dones != 0));
}

inline bool SubmitWaitFromLowLatency(bool low_latency, bool overlap_off, bool ahead_forced, std::uint32_t submit_number,
                                     std::uint32_t normal_ahead) {
    return low_latency && LANTERN_LOW_LATENCY_PICK(3, true, !overlap_off && !ahead_forced) &&
           LANTERN_LOW_LATENCY_PICK(4, true, submit_number <= normal_ahead);
}

struct Window {
    std::uint64_t frames = 0;
    std::uint64_t frames_on = 0;
    std::uint64_t wait_ns = 0;
    std::uint64_t max_frame_ns = 0;
    std::uint64_t queue_ns = 0;
    std::uint64_t submit_ns = 0;
    std::uint64_t done_delay_ns = 0;
    std::uint64_t done_delays = 0;
};

class Cost {
public:
    void NoteQueueWait(std::uint64_t ns) {
        queue_ns_.fetch_add(ns, std::memory_order_relaxed);
        frame_ns_.fetch_add(ns, std::memory_order_relaxed);
    }

    void NoteSubmitWait(std::uint64_t ns) {
        submit_ns_.fetch_add(ns, std::memory_order_relaxed);
        frame_ns_.fetch_add(ns, std::memory_order_relaxed);
    }

    void NoteDoneDelay(std::uint64_t ns) {
        done_delay_ns_.fetch_add(ns, std::memory_order_relaxed);
        done_delays_.fetch_add(1, std::memory_order_relaxed);
    }

    void EndFrame(bool low_latency) {
        const std::uint64_t ns =
            frame_ns_.load(std::memory_order_relaxed) ? frame_ns_.exchange(0, std::memory_order_relaxed) : 0;
        Bump(frames_, 1);
        if (!low_latency && LANTERN_LOW_LATENCY_PICK(5, true, ns == 0)) return;
        Bump(frames_on_, 1);
        Bump(wait_ns_, ns);
        if (LANTERN_LOW_LATENCY_PICK(6, false, ns > max_frame_ns_.load(std::memory_order_relaxed))) {
            max_frame_ns_.store(ns, std::memory_order_relaxed);
        }
    }

    Window Take() {
        Window w;
        w.frames = Clear(frames_);
        w.frames_on = Clear(frames_on_);
        w.wait_ns = Clear(wait_ns_);
        w.max_frame_ns = LANTERN_LOW_LATENCY_PICK(7, max_frame_ns_.load(std::memory_order_relaxed), Clear(max_frame_ns_));
        w.queue_ns = queue_ns_.exchange(0, std::memory_order_relaxed);
        w.submit_ns = submit_ns_.exchange(0, std::memory_order_relaxed);
        w.done_delay_ns = done_delay_ns_.exchange(0, std::memory_order_relaxed);
        w.done_delays = done_delays_.exchange(0, std::memory_order_relaxed);
        return w;
    }

private:
    static void Bump(std::atomic<std::uint64_t>& field, std::uint64_t by) {
        field.store(field.load(std::memory_order_relaxed) + by, std::memory_order_relaxed);
    }

    static std::uint64_t Clear(std::atomic<std::uint64_t>& field) {
        const std::uint64_t value = field.load(std::memory_order_relaxed);
        field.store(0, std::memory_order_relaxed);
        return value;
    }

    std::atomic<std::uint64_t> frame_ns_{0};
    std::atomic<std::uint64_t> frames_{0};
    std::atomic<std::uint64_t> frames_on_{0};
    std::atomic<std::uint64_t> wait_ns_{0};
    std::atomic<std::uint64_t> max_frame_ns_{0};
    std::atomic<std::uint64_t> queue_ns_{0};
    std::atomic<std::uint64_t> submit_ns_{0};
    std::atomic<std::uint64_t> done_delay_ns_{0};
    std::atomic<std::uint64_t> done_delays_{0};
};

inline Cost g_cost;

class Watch {
public:
    bool Changed(bool on) {
        const bool changed = LANTERN_LOW_LATENCY_PICK(8, !seen_, !seen_ || on != last_);
        seen_ = true;
        last_ = on;
        return changed;
    }

private:
    bool seen_ = false;
    bool last_ = false;
};

inline int Describe(char* out, std::size_t size, bool on, bool at_start) {
    const char* when = at_start ? "at start" : "changed while running";
    if (LANTERN_LOW_LATENCY_PICK(9, !on, on)) {
        return std::snprintf(out, size,
                             "Low latency: on (%s): the GPU thread waits until the previous flip is taken (one flip "
                             "queued at most), every submission waits for the previous frame on the GPU (frames no "
                             "longer overlap), and a flip is reported done only after its present; costs FPS when "
                             "the GPU or the present is the limit",
                             when);
    }
    return std::snprintf(out, size,
                         "Low latency: off (%s): the first submissions of a frame go ahead of the previous frame, "
                         "flips queue without waiting and are reported done when handed to the present thread",
                         when);
}

inline int Format(char* out, std::size_t size, bool on, const Window& w) {
    if (!on && w.frames_on == 0) {
        return std::snprintf(out, size, "low latency off");
    }
    const double frames = double(std::max<std::uint64_t>(w.frames_on, 1));
    const double done_ms =
        w.done_delays ? double(w.done_delay_ns) / double(w.done_delays) / kNsPerMs : 0.0;
    return std::snprintf(out, size,
                         "low latency %s: CPU waits it caused %.2f ms/frame average, %.2f ms longest frame (GPU "
                         "thread for the flip queue %.2f, submissions for the previous frame %.2f ms/frame), flips "
                         "reported done %.2f ms later, %llu of %llu frames",
                         on ? "on" : "off (on earlier in this window)", double(w.wait_ns) / frames / kNsPerMs,
                         double(w.max_frame_ns) / kNsPerMs, double(w.queue_ns) / frames / kNsPerMs,
                         double(w.submit_ns) / frames / kNsPerMs, done_ms,
                         static_cast<unsigned long long>(w.frames_on), static_cast<unsigned long long>(w.frames));
}
}
