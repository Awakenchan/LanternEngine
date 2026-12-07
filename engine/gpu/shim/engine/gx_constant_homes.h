// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "gx_buffer_handles.h"

#ifdef LANTERN_CONSTANT_HOMES_MUTANTS
namespace BbEngine::GxConstantHomes {
inline int g_mutant = 0;
}
#define LANTERN_CONSTANT_HOMES_PICK(n, wrong, right) (::BbEngine::GxConstantHomes::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_CONSTANT_HOMES_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::GxConstantHomes {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr int kMutants = 25;

enum Mode : u8 { Off, On, Compare };

inline constexpr u32 kTag = 0xb0000000u;
inline constexpr u32 kTagMask = 0xf0000000u;
inline constexpr u32 kIndexBits = 20;
inline constexpr u32 kIndexMask = (1u << kIndexBits) - 1;
inline constexpr u32 kGenerationMask = 0xff;
static_assert(kTag != GxBufferHandles::kTag && (GxBufferHandles::kTag & kTagMask) == GxBufferHandles::kTag);

inline bool IsHandle(u32 word) {
    return (word & kTagMask) == LANTERN_CONSTANT_HOMES_PICK(1, GxBufferHandles::kTag, kTag);
}
inline constexpr u32 HandleOf(u32 index, u32 generation) {
    return kTag | ((generation & kGenerationMask) << kIndexBits) | (index & kIndexMask);
}
inline constexpr u32 HandleIndex(u32 handle) {
    return handle & kIndexMask;
}
inline constexpr u32 HandleGeneration(u32 handle) {
    return (handle >> kIndexBits) & kGenerationMask;
}

inline constexpr std::uint8_t kBindConstant = 0x04;
inline constexpr std::uint8_t kUsageDefault = 0, kUsageDynamic = 2;
inline constexpr u64 kLargestHome = 64ull << 10;

enum NoHome : u8 { NotConstant, OtherBind, CpuAccess, Size, Budget, TableFull, kNoHomes };
inline constexpr const char* kNoHomeNames[kNoHomes] = {"not a default or dynamic constant buffer", "bound as something else too",
                                                       "CPU access on a default buffer", "empty or over 64 KiB",
                                                       "pool at its budget", "table full"};

inline NoHome Rule(std::uint8_t usage, std::uint8_t cpu_access, std::uint8_t bind, u64 bytes) {
    if (LANTERN_CONSTANT_HOMES_PICK(2, !(bind & kBindConstant), bind != kBindConstant) || (usage != kUsageDefault && usage != kUsageDynamic))
        return (bind & kBindConstant) && bind != kBindConstant ? OtherBind : NotConstant;
    if (LANTERN_CONSTANT_HOMES_PICK(3, false, usage == kUsageDefault && cpu_access != 0)) return CpuAccess;
    if (bytes == 0 || bytes > LANTERN_CONSTANT_HOMES_PICK(4, kLargestHome * 2, kLargestHome)) return Size;
    return kNoHomes;
}

inline constexpr int kSmallClasses = 16, kClasses = kSmallClasses + 4;
inline int ClassOf(u64 bytes) {
    if (bytes <= 4096) return int(((bytes ? bytes : 1) + 255) / 256) - 1;
    int c = kSmallClasses;
    while (c + 1 < kClasses && (u64(4096) << (c - kSmallClasses + 1)) < bytes) ++c;
    return c;
}
inline u64 ClassBytes(int c) {
    return c < kSmallClasses ? u64(c + 1) * LANTERN_CONSTANT_HOMES_PICK(5, 128u, 256u) : u64(4096) << (c - kSmallClasses + 1);
}

inline constexpr u64 kBlockBytes = 16ull << 20;
inline constexpr u64 kDefaultBudget = 128ull << 20;
inline constexpr u64 kEndFrames = 8;
inline constexpr u32 kMaxBlocks = 64;

enum End : u8 { Gone, Replaced, Unmapped, CpuWrite, Edge, kEnds };
inline constexpr const char* kEndNames[kEnds] = {"released", "memory reused", "unmapped", "CPU write", "GPU access across or into it"};

enum State : u32 { Free = 0, Live = 1, Ended = 2 };

struct Home {
    std::atomic<u32> word{0};
    std::atomic<u32> written{0};
    u64 holder = 0, memory = 0;
    u32 bytes = 0;
    u8 cls = 0;
    u8 end_why = 0;
    u32 block = 0;
    u64 offset = 0;
};

inline constexpr u32 StateOf(u32 word) {
    return word & 0xff;
}
inline constexpr u32 GenerationOf(u32 word) {
    return (word >> 8) & kGenerationMask;
}

enum class Meet : u8 { None, Inside, Straddle };

class Table {
public:
    explicit Table(u64 budget = kDefaultBudget) : budget_(budget) {}
    ~Table() {
        for (auto& chunk : chunks_) delete[] chunk.load(std::memory_order_relaxed);
    }
    Table(const Table&) = delete;
    Table& operator=(const Table&) = delete;

    struct Made {
        u32 handle = 0;
        NoHome why = kNoHomes;
    };

    Made Make(u64 holder, u64 memory, u32 bytes, u64 frame) {
        std::scoped_lock lock(mutex_);
        ReclaimLocked(frame);
        EndOverLocked(memory, bytes, Replaced, frame);
        const int cls = ClassOf(bytes);
        const u64 need = ClassBytes(cls);
        if (LANTERN_CONSTANT_HOMES_PICK(6, false, held_ + need > budget_)) return {0, Budget};
        u32 index = 0;
        if (!free_index_.empty()) {
            index = free_index_.back();
        } else if (next_ > kIndexMask) {
            return {0, TableFull};
        } else {
            index = next_;
        }
        u32 block = 0;
        u64 offset = 0;
        if (!class_free_[cls].empty()) {
            block = class_free_[cls].back().first;
            offset = class_free_[cls].back().second;
            class_free_[cls].pop_back();
        } else {
            if (carved_.empty() || carved_.back() + need > kBlockBytes) {
                if (carved_.size() >= kMaxBlocks) return {0, Budget};
                carved_.push_back(0);
                blocks_.store(u32(carved_.size()), std::memory_order_release);
            }
            block = u32(carved_.size() - 1);
            offset = carved_.back();
            carved_.back() += need;
        }
        if (!free_index_.empty()) {
            free_index_.pop_back();
        } else {
            const u32 c = next_ >> kChunkBits;
            if (!chunks_[c].load(std::memory_order_relaxed)) chunks_[c].store(new Home[1u << kChunkBits], std::memory_order_release);
            ++next_;
        }
        held_ += need;
        if (held_ > held_peak_) held_peak_ = held_;
        Home& e = *At(index);
        e.holder = holder;
        e.memory = memory;
        e.bytes = bytes;
        e.cls = u8(cls);
        e.end_why = 0;
        e.block = block;
        e.offset = offset;
        e.written.store(0, std::memory_order_relaxed);
        const u32 generation = GenerationOf(e.word.load(std::memory_order_relaxed));
        e.word.store(generation << 8 | Live, std::memory_order_release);
        by_memory_[memory] = index;
        by_count_.store(by_memory_.size(), std::memory_order_release);
        ++made_;
        return {HandleOf(index, generation), kNoHomes};
    }

    bool EndHandle(u32 handle, u64 holder, End why, u64 frame) {
        if (LANTERN_CONSTANT_HOMES_PICK(25, false, !IsHandle(handle))) return false;
        std::scoped_lock lock(mutex_);
        Home* e = At(HandleIndex(handle));
        if (!e || LANTERN_CONSTANT_HOMES_PICK(7, false, e->holder != holder)) return false;
        const u32 w = e->word.load(std::memory_order_relaxed);
        if (GenerationOf(w) != HandleGeneration(handle) || StateOf(w) != Live) return false;
        EndLocked(HandleIndex(handle), *e, why, frame);
        return true;
    }

    u32 EndOver(u64 address, u64 size, End why, u64 frame) {
        if (!size || by_count_.load(std::memory_order_acquire) == 0) return 0;
        std::scoped_lock lock(mutex_);
        return EndOverLocked(address, size, why, frame);
    }

    Meet Find(u64 address, u64 size, u32* handle) const {
        if (!size || by_count_.load(std::memory_order_acquire) == 0) return Meet::None;
        std::scoped_lock lock(mutex_);
        auto at = by_memory_.upper_bound(address);
        if (at != by_memory_.begin()) --at;
        for (; at != by_memory_.end() && at->first < address + size; ++at) {
            const Home& e = *At(at->second);
            if (e.memory + e.bytes <= address) continue;
            if (handle) *handle = HandleOf(at->second, GenerationOf(e.word.load(std::memory_order_relaxed)));
            const bool inside = address >= e.memory && LANTERN_CONSTANT_HOMES_PICK(8, address + size <= e.memory + e.bytes + 1,
                                                                                   address + size <= e.memory + e.bytes);
            return inside ? Meet::Inside : Meet::Straddle;
        }
        return Meet::None;
    }

    const Home* Bindable(u32 handle, u32* state = nullptr) const {
        if (!IsHandle(handle)) return nullptr;
        const Home* e = At(HandleIndex(handle));
        if (!e) return nullptr;
        const u32 w = e->word.load(std::memory_order_acquire);
        if (LANTERN_CONSTANT_HOMES_PICK(9, false, GenerationOf(w) != HandleGeneration(handle))) return nullptr;
        if (StateOf(w) != Live && LANTERN_CONSTANT_HOMES_PICK(10, StateOf(w) != Free, StateOf(w) != Ended)) return nullptr;
        if (state) *state = StateOf(w);
        return e;
    }

    bool IsLive(u32 handle) const {
        u32 state = Free;
        return Bindable(handle, &state) && state == Live;
    }

    void NoteWritten(u32 handle) {
        if (Home* e = At(HandleIndex(handle))) e->written.fetch_add(LANTERN_CONSTANT_HOMES_PICK(11, 0u, 1u), std::memory_order_release);
    }

    u32 Blocks() const { return blocks_.load(std::memory_order_acquire); }
    u64 Held() const {
        std::scoped_lock lock(mutex_);
        return held_;
    }
    u64 HeldPeak() const {
        std::scoped_lock lock(mutex_);
        return held_peak_;
    }
    u64 MadeCount() const {
        std::scoped_lock lock(mutex_);
        return made_;
    }
    u64 Ends(End why) const {
        std::scoped_lock lock(mutex_);
        return ends_[why];
    }
    u64 Reclaimed() const {
        std::scoped_lock lock(mutex_);
        return reclaimed_;
    }
    u32 LiveCount() const {
        std::scoped_lock lock(mutex_);
        return u32(by_memory_.size());
    }

private:
    static constexpr u32 kChunkBits = 12, kChunks = 1u << (kIndexBits - kChunkBits);

    Home* At(u32 index) const {
        if (index > kIndexMask) return nullptr;
        Home* c = chunks_[index >> kChunkBits].load(std::memory_order_acquire);
        return c ? &c[index & ((1u << kChunkBits) - 1)] : nullptr;
    }

    void EndLocked(u32 index, Home& e, End why, u64 frame) {
        const u32 w = e.word.load(std::memory_order_relaxed);
        e.word.store((w & ~0xffu) | Ended, std::memory_order_release);
        e.end_why = why;
        const auto at = by_memory_.find(e.memory);
        if (at != by_memory_.end() && at->second == index) by_memory_.erase(at);
        by_count_.store(by_memory_.size(), std::memory_order_release);
        ending_.push_back({index, frame + LANTERN_CONSTANT_HOMES_PICK(12, u64(0), kEndFrames)});
        ++ends_[why];
    }

    u32 EndOverLocked(u64 address, u64 size, End why, u64 frame) {
        u32 ended = 0;
        auto at = by_memory_.upper_bound(address);
        if (at != by_memory_.begin()) --at;
        while (at != by_memory_.end() && at->first < address + size) {
            const u32 index = at->second;
            Home& e = *At(index);
            if (e.memory + e.bytes <= address) {
                ++at;
                continue;
            }
            const u64 memory = e.memory;
            EndLocked(index, e, why, frame);
            ++ended;
            at = by_memory_.upper_bound(memory);
        }
        return ended;
    }

    void ReclaimLocked(u64 frame) {
        while (!ending_.empty() && LANTERN_CONSTANT_HOMES_PICK(13, true, ending_.front().second <= frame)) {
            const u32 index = ending_.front().first;
            ending_.pop_front();
            Home& e = *At(index);
            class_free_[e.cls].emplace_back(e.block, e.offset);
            held_ -= ClassBytes(e.cls) < held_ ? ClassBytes(e.cls) : held_;
            const u32 generation = GenerationOf(e.word.load(std::memory_order_relaxed));
            e.word.store(((generation + LANTERN_CONSTANT_HOMES_PICK(14, 0u, 1u)) & kGenerationMask) << 8 | Free, std::memory_order_release);
            free_index_.push_back(index);
            ++reclaimed_;
        }
    }

    mutable std::mutex mutex_;
    std::array<std::atomic<Home*>, kChunks> chunks_{};
    std::map<u64, u32> by_memory_;
    std::atomic<std::size_t> by_count_{0};
    std::vector<u32> free_index_;
    u32 next_ = 1;
    std::vector<std::pair<u32, u64>> class_free_[kClasses];
    std::vector<u64> carved_;
    std::atomic<u32> blocks_{0};
    std::deque<std::pair<u32, u64>> ending_;
    u64 budget_ = kDefaultBudget, held_ = 0, held_peak_ = 0, made_ = 0, reclaimed_ = 0;
    u64 ends_[kEnds]{};
};

template <class Value> class ByIndex {
public:
    static constexpr u32 kChunkBits = 12, kChunks = 1u << (kIndexBits - kChunkBits);
    Value* At(u32 index) {
        if (index > kIndexMask) return nullptr;
        auto& chunk = chunks_[index >> kChunkBits];
        if (!chunk) chunk = std::make_unique<Value[]>(std::size_t(1) << kChunkBits);
        return &chunk[index & ((1u << kChunkBits) - 1)];
    }

private:
    std::array<std::unique_ptr<Value[]>, kChunks> chunks_{};
};

enum Counter : u8 {
    CopyIn,
    CopyFillFirst,
    CopyStraddle,
    CopyOnGpu,
    CheckFilled,
    CheckSame,
    CheckDiffer,
    CheckPast,
    CheckSkipped,
    CheckNoHome,
    BindHome,
    BindUploaded,
    FallStale,
    FallRange,
    FallAlign,
    FallPending,
    FallEnded,
    FallUnmapped,
    Flushes,
    kCounters
};
inline constexpr const char* kCounterNames[kCounters] = {"copied in",
                                                         "filled before a partial copy",
                                                         "copy across a home's edge",
                                                         "copy on the GPU (home ended)",
                                                         "first use filled",
                                                         "same",
                                                         "differ",
                                                         "past the home's end",
                                                         "skipped (GPU write pending)",
                                                         "no live home",
                                                         "bound by home",
                                                         "uploaded and bound",
                                                         "stale handle",
                                                         "range outside the home",
                                                         "offset not aligned",
                                                         "upload pending in the pass",
                                                         "ended with a write unseen",
                                                         "memory not mapped",
                                                         "pass-start flushes"};

struct Counts {
    u64 c[kCounters]{};
};

inline constexpr u32 kPublishEvery = 256;

struct Difference {
    u32 handle = 0;
    u64 address = 0, size = 0, memory = 0, bytes = 0, hash_home = 0, hash_today = 0;
};

struct Totals {
    std::atomic<u64> c[kCounters]{};
    std::atomic<u64> no_home[kNoHomes]{};
    std::atomic<u64> homed{0};
    std::atomic<bool> difference_taken{false}, difference_ready{false}, difference_shown{false};
    Difference first;
};

struct Tally {
    Counts counts;
    u32 unpublished = 0;
    void Note(Counter c) { ++counts.c[LANTERN_CONSTANT_HOMES_PICK(15, Counter((c + 1) % kCounters), c)]; }
    bool Due() { return ++unpublished >= kPublishEvery; }
};

inline void Publish(Tally& tally, Totals& totals) {
    for (int c = 0; c < kCounters; ++c) {
        if (tally.counts.c[c]) totals.c[c].fetch_add(tally.counts.c[c], std::memory_order_relaxed);
        tally.counts.c[c] = 0;
    }
    tally.unpublished = 0;
}

inline void NoteMade(Totals& totals, NoHome why) {
    if (why == kNoHomes) totals.homed.fetch_add(1, std::memory_order_relaxed);
    else totals.no_home[why].fetch_add(1, std::memory_order_relaxed);
}

struct Window {
    Counts events;
    u64 homed = 0;
    u64 no_home[kNoHomes]{};
};

inline Window Take(Totals& totals, Window& last) {
    Window now, delta;
    for (int c = 0; c < kCounters; ++c) now.events.c[c] = totals.c[c].load(std::memory_order_relaxed);
    for (int k = 0; k < kNoHomes; ++k) now.no_home[k] = totals.no_home[k].load(std::memory_order_relaxed);
    now.homed = totals.homed.load(std::memory_order_relaxed);
    for (int c = 0; c < kCounters; ++c) delta.events.c[c] = now.events.c[c] - last.events.c[c];
    for (int k = 0; k < kNoHomes; ++k) delta.no_home[k] = now.no_home[k] - last.no_home[k];
    delta.homed = now.homed - last.homed;
    last = now;
    return delta;
}

inline void RecordFirst(Totals& totals, const Difference& difference) {
    if (totals.difference_taken.exchange(true, std::memory_order_relaxed)) return;
    totals.first = difference;
    totals.difference_ready.store(true, std::memory_order_release);
}

inline bool TakeFirst(Totals& totals, Difference& out) {
    if (!totals.difference_ready.load(std::memory_order_acquire)) return false;
    if (totals.difference_shown.exchange(true, std::memory_order_relaxed)) return false;
    out = totals.first;
    return true;
}

struct Mirror {
    u32 handle = 0;
    bool filled = false;
    std::vector<u8> data;
};

inline void Settle(Mirror& m, u32 handle, u32 bytes) {
    if (LANTERN_CONSTANT_HOMES_PICK(16, m.handle != 0, m.handle == handle) && m.data.size() == bytes) return;
    m.handle = handle;
    m.filled = false;
    m.data.assign(bytes, 0);
}

template <class Guest>
inline Counter CopyInto(Mirror& m, u32 handle, u64 memory, u32 bytes, u64 dst, u64 n, const void* source, Guest&& guest) {
    Settle(m, handle, bytes);
    Counter event = CopyIn;
    const bool whole = dst == memory && n >= bytes;
    if (!m.filled && LANTERN_CONSTANT_HOMES_PICK(17, false, !whole)) {
        guest(memory, u64(bytes), m.data.data());
        event = CopyFillFirst;
    }
    std::memcpy(m.data.data() + (dst - memory), source, n);
    m.filled = true;
    return event;
}

template <class Guest>
inline Counter FillInto(Mirror& m, u32 handle, u64 memory, u32 bytes, u64 dst, u64 n, u32 value, Guest&& guest) {
    std::vector<u8> pattern(n);
    for (u64 i = 0; i < n; ++i) pattern[i] = u8(value >> (8 * LANTERN_CONSTANT_HOMES_PICK(18, u64(0), i & 3)));
    return CopyInto(m, handle, memory, bytes, dst, n, pattern.data(), guest);
}

template <class Guest, class Hash>
inline Counter Check(Mirror& m, u32 handle, u64 memory, u32 bytes, u64 address, u64 n, const void* today, Guest&& guest, Hash&& hash,
                     Difference* difference) {
    if (address < memory || address - memory >= bytes) return CheckNoHome;
    Settle(m, handle, bytes);
    Counter event = CheckSame;
    const u64 offset = address - memory;
    if (n > bytes - offset) {
        n = bytes - offset;
        event = LANTERN_CONSTANT_HOMES_PICK(19, CheckSame, CheckPast);
    }
    if (!m.filled) {
        guest(memory, u64(bytes), m.data.data());
        m.filled = true;
        return CheckFilled;
    }
    const u64 home = hash(m.data.data() + offset, n);
    const u64 now = hash(today, n);
    if (LANTERN_CONSTANT_HOMES_PICK(20, true, home == now)) return event;
    *difference = {handle, address, n, memory, bytes, home, now};
    guest(memory, u64(bytes), m.data.data());
    return CheckDiffer;
}

struct Upload {
    u32 handle = 0;
    u32 written = 0;
    bool filled = false;
    bool queued = false;
};

enum class Use : u8 { Home, Upload, Fallback };

struct Decision {
    Use use = Use::Fallback;
    Counter why = FallStale;
    u32 block = 0;
    u64 offset = 0;
    u64 memory = 0;
    u32 bytes = 0;
    u64 home_offset = 0;
    u32 written = 0;
    bool queue = false;
};

inline Decision Decide(const Table& table, Upload& up, u32 handle, u64 address, u64 size, u64 alignment, bool rendering) {
    Decision d;
    u32 state = Free;
    const Home* e = table.Bindable(handle, &state);
    if (!e) return d;
    const u64 memory = e->memory, bytes = e->bytes;
    const u64 at = address - memory;
    if (address < memory || at >= bytes || LANTERN_CONSTANT_HOMES_PICK(21, false, size > bytes - at)) {
        d.why = FallRange;
        return d;
    }
    d.block = e->block;
    d.home_offset = e->offset;
    d.offset = e->offset + at;
    d.memory = memory;
    d.bytes = u32(bytes);
    if (alignment && d.offset % alignment) {
        d.why = FallAlign;
        return d;
    }
    if (up.handle != handle) up = {handle, 0, false, false};
    const u32 written = e->written.load(std::memory_order_acquire);
    if (up.filled && LANTERN_CONSTANT_HOMES_PICK(22, true, up.written == written)) {
        d.use = Use::Home;
        d.why = BindHome;
        return d;
    }
    if (state != Live) {
        d.why = FallEnded;
        return d;
    }
    if (!rendering) {
        d.use = Use::Upload;
        d.why = BindUploaded;
        d.written = written;
        return d;
    }
    d.why = FallPending;
    d.queue = !up.queued;
    up.queued = true;
    return d;
}

inline void Uploaded(Upload& up, const Decision& d) {
    up.filled = true;
    up.written = LANTERN_CONSTANT_HOMES_PICK(23, d.written + 1, d.written);
    up.queued = false;
}

inline constexpr u64 kHomeBit = 1ull << 63;
inline constexpr u64 RingOffset(u32 handle) {
    return kHomeBit | handle;
}
inline constexpr bool IsRingHome(u64 offset) {
    return (offset & kHomeBit) != 0;
}
inline constexpr u32 RingHandle(u64 offset) {
    return u32(offset);
}

inline const char* ModeName(Mode mode) {
    return mode == On ? "1, bound by home" : mode == Compare ? "2, compared, today's path bound" : "0, off";
}

inline const char* Suspect(Mode mode, const Window& w) {
    u64 refused = 0;
    for (int k = 0; k < kNoHomes; ++k) refused += w.no_home[k];
    const Counts& c = w.events;
    const u64 checks = c.c[CheckSame] + c.c[CheckPast] + c.c[CheckDiffer];
    if (LANTERN_CONSTANT_HOMES_PICK(24, false, refused && !w.homed)) return "buffers made, none homed";
    if (mode == Compare && c.c[CheckFilled] && !checks) return "homes filled, none compared again";
    if (checks && c.c[CheckDiffer] == checks) return "every comparison differs";
    if (mode == On && c.c[FallPending] && !c.c[BindHome]) return "homes waiting for uploads, none bound";
    return nullptr;
}

inline int Format(char* out, std::size_t room, Mode mode, const Window& w, double seconds) {
    const double s = seconds > 0.0 ? seconds : 1.0;
    const auto u = [](u64 v) { return static_cast<unsigned long long>(v); };
    int n = std::snprintf(out, room, "Constant homes (LANTERN_GX_CONSTANT_HOMES=%s): made %llu; no home:", ModeName(mode), u(w.homed));
    const auto add = [&](const char* format, auto... values) {
        if (n >= 0 && std::size_t(n) < room) n += std::snprintf(out + n, room - std::size_t(n), format, values...);
    };
    for (int k = 0; k < kNoHomes; ++k) add(" %s %llu%s", kNoHomeNames[k], u(w.no_home[k]), k + 1 < kNoHomes ? "," : ";");
    for (int c = 0; c < kCounters; ++c) add(" %s %.0f/s%s", kCounterNames[c], double(w.events.c[c]) / s, c + 1 < kCounters ? "," : "");
    return n;
}

inline int FormatDifference(char* out, std::size_t room, const Difference& d) {
    const auto u = [](u64 v) { return static_cast<unsigned long long>(v); };
    return std::snprintf(out, room,
                         "Constant homes: first difference, home %u generation %u [%#llx, +%llu) at %#llx +%llu: the home's bytes hash "
                         "%016llx, today's path %016llx; the home was refilled from today's bytes",
                         HandleIndex(d.handle), HandleGeneration(d.handle), u(d.memory), u(d.bytes), u(d.address), u(d.size),
                         u(d.hash_home), u(d.hash_today));
}

inline Totals g_totals;
inline std::atomic<u64> g_frames{0};
}
