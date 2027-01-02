// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <vector>

#ifdef LANTERN_FREE_TRACE_MUTANTS
namespace BbEngine::FreeTrace {
enum class Mutant : std::uint8_t { None, OnByDefault, AnyValueOn, NoWrap, OneRing, CoverOpenEnd, NoSlack, NearAsTouch,
                                   OldestLast, DisabledRecords, ZeroSizeCovers, NoMerge, NoUid, ReclaimAsFree, SmallImageRing,
                                   ImageLinesUnfiltered, kCount };
inline Mutant selected_mutant = Mutant::None;
}
#define LANTERN_FREE_TRACE_MUTATED(name) (::BbEngine::FreeTrace::selected_mutant == ::BbEngine::FreeTrace::Mutant::name)
#else
#define LANTERN_FREE_TRACE_MUTATED(name) false
#endif

namespace BbEngine::FreeTrace {
using u64 = std::uint64_t;
using u32 = std::uint32_t;

enum class Path : std::uint8_t { VramCleanup, TextureRegions, Promotions, ImportWindow, StagingRing, StagingLarge, ImageFree,
                                  kCount };
enum class Kind : std::uint8_t { Free, Trim, Unmap, Rebind, Import, Unregister, Reclaim };
enum class Mark : std::uint8_t { None, Near, Touches, Covers };

inline constexpr std::size_t kPaths = static_cast<std::size_t>(Path::kCount);
inline constexpr std::size_t kPerPath = 64;
inline constexpr std::size_t kImagePath = 2048;
inline constexpr u64 kSlack = 0x1000;
inline constexpr u64 kNear = u64(1) << 20;

inline std::size_t Capacity(Path path) {
    if (path == Path::ImageFree && !LANTERN_FREE_TRACE_MUTATED(SmallImageRing)) {
        return kImagePath;
    }
    return kPerPath;
}

struct Entry {
    u64 seq = 0;
    u32 frame = 0;
    Path path = Path::VramCleanup;
    Kind kind = Kind::Free;
    u64 gpu = 0;
    u64 size = 0;
    u64 guest = 0;
    u64 handle = 0;
    u64 tick = 0;
    u64 uid = 0;
    u64 memory = 0;
    u64 offset = 0;
};

inline bool Enabled(const char* env) {
    if (LANTERN_FREE_TRACE_MUTATED(OnByDefault) && !env) {
        return true;
    }
    if (!env) {
        return false;
    }
    if (LANTERN_FREE_TRACE_MUTATED(AnyValueOn)) {
        return env[0] != 0;
    }
    return env[0] == '1' && env[1] == 0;
}

inline const char* PathName(Path path) {
    switch (path) {
    case Path::VramCleanup:
        return "vram-cleanup";
    case Path::TextureRegions:
        return "texture-regions";
    case Path::Promotions:
        return "promotions";
    case Path::ImportWindow:
        return "import-window";
    case Path::StagingRing:
        return "staging-ring";
    case Path::StagingLarge:
        return "staging-large";
    case Path::ImageFree:
        return "image-free";
    default:
        return "?";
    }
}

inline const char* KindName(Kind kind) {
    switch (kind) {
    case Kind::Free:
        return "free";
    case Kind::Trim:
        return "trim";
    case Kind::Unmap:
        return "unmap";
    case Kind::Rebind:
        return "rebind";
    case Kind::Import:
        return "import";
    case Kind::Unregister:
        return "unregister";
    case Kind::Reclaim:
        return LANTERN_FREE_TRACE_MUTATED(ReclaimAsFree) ? "free" : "reclaim";
    default:
        return "?";
    }
}

inline const char* MarkName(Mark mark) {
    switch (mark) {
    case Mark::Covers:
        return "COVERS";
    case Mark::Touches:
        return "TOUCHES";
    case Mark::Near:
        return "near";
    default:
        return "";
    }
}

inline Mark MarkFor(u64 begin, u64 size, u64 address) {
    if (size == 0 && !LANTERN_FREE_TRACE_MUTATED(ZeroSizeCovers)) {
        return Mark::None;
    }
    const u64 end = begin + size;
    const bool covers = LANTERN_FREE_TRACE_MUTATED(CoverOpenEnd) ? address >= begin && address <= end
                                                                 : address >= begin && address < end;
    if (covers) {
        return Mark::Covers;
    }
    const u64 slack = LANTERN_FREE_TRACE_MUTATED(NoSlack) ? 0 : kSlack;
    const u64 touch = LANTERN_FREE_TRACE_MUTATED(NearAsTouch) ? kNear : slack;
    const u64 low = begin > touch ? begin - touch : 0;
    if (address >= low && address < end + touch) {
        return Mark::Touches;
    }
    const u64 near_low = begin > kNear ? begin - kNear : 0;
    if (address >= near_low && address < end + kNear) {
        return Mark::Near;
    }
    return Mark::None;
}

class Trace {
public:
    explicit Trace(bool on) : enabled{on} {
        for (std::size_t p = 0; p < kPaths; ++p) {
            rings[p].entries.resize(Capacity(static_cast<Path>(p)));
        }
    }

    bool On() const noexcept {
        return enabled;
    }

    void Note(Path path, Kind kind, u32 frame, u64 gpu, u64 size, u64 guest, u64 handle, u64 tick, u64 uid = 0,
              u64 memory = 0, u64 offset = 0) {
        if (!enabled && !LANTERN_FREE_TRACE_MUTATED(DisabledRecords)) {
            return;
        }
        const std::size_t index = LANTERN_FREE_TRACE_MUTATED(OneRing) ? 0 : static_cast<std::size_t>(path);
        if (index >= kPaths) {
            return;
        }
        std::scoped_lock lock{mutex};
        Ring& ring = rings[index];
        ++ring.events;
        const u64 capacity = ring.entries.size();
        if (ring.next != 0 && gpu != 0 && !LANTERN_FREE_TRACE_MUTATED(NoMerge)) {
            Entry& last = ring.entries[(ring.next - 1) % capacity];
            const bool guest_follows = (last.guest == 0 && guest == 0) || last.guest + last.size == guest;
            if (last.kind == kind && last.frame == frame && last.handle == handle && last.gpu + last.size == gpu &&
                guest_follows && last.uid == uid) {
                last.size += size;
                last.tick = std::max(last.tick, tick);
                return;
            }
        }
        const u64 slot = LANTERN_FREE_TRACE_MUTATED(NoWrap) ? std::min<u64>(ring.next, capacity - 1)
                                                            : ring.next % capacity;
        const u64 kept_uid = LANTERN_FREE_TRACE_MUTATED(NoUid) ? 0 : uid;
        ring.entries[slot] = Entry{++seq, frame, path, kind, gpu, size, guest, handle, tick, kept_uid, memory, offset};
        ++ring.next;
    }

    std::vector<Entry> Snapshot(Path path) const {
        std::vector<Entry> out;
        const std::size_t index = static_cast<std::size_t>(path);
        if (index >= kPaths) {
            return out;
        }
        std::scoped_lock lock{mutex};
        const Ring& ring = rings[index];
        const u64 capacity = ring.entries.size();
        const u64 count = std::min<u64>(ring.next, capacity);
        out.reserve(count);
        for (u64 i = 0; i < count; ++i) {
            const u64 at = LANTERN_FREE_TRACE_MUTATED(OldestLast) ? (ring.next - 1 - i) % capacity
                                                                  : (ring.next - count + i) % capacity;
            out.push_back(ring.entries[at]);
        }
        return out;
    }

    u64 Total(Path path) const {
        const std::size_t index = static_cast<std::size_t>(path);
        if (index >= kPaths) {
            return 0;
        }
        std::scoped_lock lock{mutex};
        return rings[index].events;
    }

private:
    struct Ring {
        std::vector<Entry> entries;
        u64 next = 0;
        u64 events = 0;
    };
    bool enabled;
    mutable std::mutex mutex;
    std::array<Ring, kPaths> rings{};
    u64 seq = 0;
};

inline Trace& Global() {
    static Trace& trace = *new Trace{Enabled(std::getenv("BB_FREE_TRACE"))};
    return trace;
}

inline bool On() {
    static const bool on = Global().On();
    return on;
}

inline void Note(Path path, Kind kind, u32 frame, u64 gpu, u64 size, u64 guest, u64 handle, u64 tick, u64 uid = 0,
                 u64 memory = 0, u64 offset = 0) {
    if (On()) {
        Global().Note(path, kind, frame, gpu, size, guest, handle, tick, uid, memory, offset);
    }
}

struct Resolved {
    u64 gpu = 0;
    u64 size = 0;
    bool known = false;
};

template <class Resolve, class Print>
u64 Report(const Trace& trace, u64 address, u32 frame_now, Resolve&& resolve, Print&& print) {
    if (!trace.On()) {
        return 0;
    }
    u64 marked = 0;
    for (std::size_t p = 0; p < kPaths; ++p) {
        const Path path = static_cast<Path>(p);
        const auto entries = trace.Snapshot(path);
        char line[416];
        const std::size_t shown = std::min(entries.size(), kPerPath);
        const bool filtered = entries.size() > shown && !LANTERN_FREE_TRACE_MUTATED(ImageLinesUnfiltered);
        if (filtered) {
            std::snprintf(line, sizeof(line),
                          "  free trace %s: %llu recorded, %zu kept: the last %zu and any older one marked below (frame now %u)",
                          PathName(path), static_cast<unsigned long long>(trace.Total(path)), entries.size(), shown,
                          frame_now);
        } else {
            std::snprintf(line, sizeof(line), "  free trace %s: %llu recorded, the last %zu below (frame now %u)",
                          PathName(path), static_cast<unsigned long long>(trace.Total(path)), entries.size(), frame_now);
        }
        print(line);
        for (std::size_t i = 0; i < entries.size(); ++i) {
            const Entry& e = entries[i];
            Resolved where{e.gpu, e.size, e.gpu != 0};
            if (!where.known && e.handle != 0) {
                where = resolve(e);
            }
            const Mark mark = where.known ? MarkFor(where.gpu, where.size, address) : Mark::None;
            const bool hit = mark == Mark::Covers || mark == Mark::Touches;
            if (hit) {
                ++marked;
            }
            if (filtered && !hit && i + shown < entries.size()) {
                continue;
            }
            char image[96] = "";
            if (e.uid != 0) {
                std::snprintf(image, sizeof(image), " uid %llu memory %#llx+%#llx", static_cast<unsigned long long>(e.uid),
                              static_cast<unsigned long long>(e.memory), static_cast<unsigned long long>(e.offset));
            }
            std::snprintf(line, sizeof(line),
                          "    %s%sframe %u %s %s gpu [%#llx, +%#llx)%s guest %#llx handle %#llx tick %llu%s",
                          MarkName(mark), mark == Mark::None ? "" : " ", e.frame, PathName(e.path), KindName(e.kind),
                          static_cast<unsigned long long>(where.gpu), static_cast<unsigned long long>(where.size),
                          where.known ? "" : " (unknown)", static_cast<unsigned long long>(e.guest),
                          static_cast<unsigned long long>(e.handle), static_cast<unsigned long long>(e.tick), image);
            print(line);
        }
    }
    return marked;
}

}
