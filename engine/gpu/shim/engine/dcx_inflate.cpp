// SPDX-License-Identifier: GPL-3.0-or-later
#include "dcx_inflate.h"
#include "dcx_inflate_core.h"
#include "engine_hooks.h"
#include "engine_state.h"
#include "../lantern_switches.h"
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <span>

namespace BbEngine::DcxInflate {
namespace {
using namespace Sites;
constexpr std::size_t kAheadCap = std::size_t(64) << 20;
constexpr std::size_t kAheadBudget = std::size_t(512) << 20;
constexpr std::size_t kSlots = 64;
constexpr std::size_t kMaxChunk = std::size_t(1) << 20;
constexpr std::int64_t kReadFailed = -1;
constexpr long kModeWhole = 1, kModeAhead = 2;

struct Slot {
    std::uint64_t strm = 0;
    std::uint8_t* data = nullptr;
    std::size_t size = 0;
    bool failed = false;
};

struct Counters {
    std::atomic<std::uint64_t> whole{0}, whole_bytes{0}, ahead{0}, ahead_bytes{0}, ahead_failed{0}, ahead_full{0};
    std::array<std::atomic<std::uint64_t>, std::size_t(Outcome::kCount)> outcome{};
};

struct Owner {
    std::atomic<bool> whole{false};
    std::atomic<bool> ahead{false};
    std::uint64_t reader_vtable = 0;
    std::mutex lock;
    std::array<Slot, kSlots> slots{};
    std::size_t live = 0;
    Counters counts;
    Counters reported;
};
Owner g_owner;

struct GuestOps {
    std::int32_t Read(std::uint64_t source, std::uint64_t buffer, std::uint64_t size) const noexcept {
        const auto vt = Get<std::uint64_t>(reinterpret_cast<const std::uint8_t*>(source), 0);
        return std::int32_t(Call(Get<std::uint64_t>(reinterpret_cast<const std::uint8_t*>(vt), Reader::kSourceRead),
                                 source, buffer, size));
    }
    std::uint32_t Error(std::uint64_t source) const noexcept {
        const auto vt = Get<std::uint64_t>(reinterpret_cast<const std::uint8_t*>(source), 0);
        return std::uint32_t(Call(Get<std::uint64_t>(reinterpret_cast<const std::uint8_t*>(vt), Reader::kSourceError), source));
    }
    void NoteError(std::uint64_t reader, std::uint32_t error) const noexcept {
        const auto vt = Get<std::uint64_t>(reinterpret_cast<const std::uint8_t*>(reader), 0);
        Call(Get<std::uint64_t>(reinterpret_cast<const std::uint8_t*>(vt), 0), reader, std::uint64_t(error));
    }
    void* Grow(void* data, std::size_t size) const noexcept { return std::realloc(data, size); }
};

Slot* Find(std::uint64_t strm) noexcept {
    for (Slot& s : g_owner.slots)
        if (s.strm == strm) return &s;
    return nullptr;
}

void Release(Slot& s) noexcept {
    std::free(s.data);
    g_owner.live -= s.size;
    s = {};
}

std::int64_t __attribute__((sysv_abi)) OnInflate(std::uint64_t, std::uint64_t* saved) noexcept {
    if (!g_owner.whole.load(std::memory_order_relaxed)) return 0;
    auto* strm = reinterpret_cast<std::uint8_t*>(saved[Saved::kRdi]);
    if (!strm) return 0;
    const Outcome o = Whole(strm, std::int32_t(saved[Saved::kRsi]));
    if (o == Outcome::NotFresh) return 0;
    g_owner.counts.outcome[std::size_t(o)].fetch_add(1, std::memory_order_relaxed);
    if (o != Outcome::Done) return 0;
    g_owner.counts.whole.fetch_add(1, std::memory_order_relaxed);
    g_owner.counts.whole_bytes.fetch_add(Get<std::uint64_t>(strm, Stream::kTotalOut), std::memory_order_relaxed);
    saved[Saved::kResult] = std::uint64_t(kStreamEnd);
    return 1;
}

std::int64_t __attribute__((sysv_abi)) OnInflateEnd(std::uint64_t, std::uint64_t* saved) noexcept {
    if (!g_owner.ahead.load(std::memory_order_relaxed)) return 0;
    const std::uint64_t strm = saved[Saved::kRdi];
    if (!strm) return 0;
    const std::scoped_lock lock(g_owner.lock);
    if (Slot* s = Find(strm)) {
        auto* z = reinterpret_cast<std::uint8_t*>(strm);
        const std::uint64_t next = Get<std::uint64_t>(z, Stream::kNextIn);
        const auto begin = reinterpret_cast<std::uint64_t>(s->data);
        if (next >= begin && next <= begin + s->size) {
            Put<std::uint64_t>(z, Stream::kNextIn, 0);
            Put<std::uint32_t>(z, Stream::kAvailIn, 0);
        }
        Release(*s);
    }
    return 0;
}

std::int64_t FailedExit(std::uint8_t* reader, std::uint64_t* saved) noexcept {
    reader[Reader::kFlag] = 1;
    Put<std::uint64_t>(reader, Reader::kStream + Stream::kNextOut, 0);
    Put<std::uint32_t>(reader, Reader::kStream + Stream::kAvailOut, 0);
    Put<std::uint64_t>(reader, Reader::kSavedAvail, Get<std::uint32_t>(reader, Reader::kStream + Stream::kAvailIn));
    saved[Saved::kResult] = std::uint64_t(kReadFailed);
    return 1;
}

std::int64_t __attribute__((sysv_abi)) OnRead(std::uint64_t, std::uint64_t* saved) noexcept {
    if (!g_owner.ahead.load(std::memory_order_relaxed)) return 0;
    const std::uint64_t reader = saved[Saved::kRdi];
    if (!reader) return 0;
    auto* r = reinterpret_cast<std::uint8_t*>(reader);
    if (Get<std::uint64_t>(r, Reader::kVtable) != g_owner.reader_vtable) return 0;
    const std::uint64_t strm = reader + Reader::kStream;
    auto* z = reinterpret_cast<std::uint8_t*>(strm);
    if (Get<std::uint32_t>(z, Stream::kAvailIn) != 0) return 0;
    auto* state = reinterpret_cast<const std::uint8_t*>(Get<std::uint64_t>(z, Stream::kState));
    const std::uint64_t chunk_size = Get<std::uint64_t>(r, Reader::kChunkSize);
    Slot* slot = nullptr;
    {
        const std::scoped_lock lock(g_owner.lock);
        if (Slot* s = Find(strm)) {
            const bool drained = Get<std::uint64_t>(z, Stream::kNextIn) == reinterpret_cast<std::uint64_t>(s->data + s->size);
            const bool failed = s->failed && drained;
            Release(*s);
            if (drained) return failed ? FailedExit(r, saved) : 0;
        }
        if (!state || Get<std::uint32_t>(state, State::kMode) != State::kHeadMode || Get<std::uint64_t>(z, Stream::kTotalIn) != 0 ||
            Get<std::uint64_t>(z, Stream::kTotalOut) != 0 || r[Reader::kFlag] != 0 || !Get<std::uint64_t>(r, Reader::kSource) ||
            !Get<std::uint64_t>(r, Reader::kChunk) || chunk_size == 0 || chunk_size > kMaxChunk)
            return 0;
        slot = Find(0);
        if (!slot || g_owner.live + kAheadCap > kAheadBudget) {
            g_owner.counts.ahead_full.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        *slot = {strm, nullptr, kAheadCap, false};
        g_owner.live += kAheadCap;
    }
    GuestOps ops;
    Ahead a = ReadAll(ops, reader, kAheadCap);
    if (a.failed) g_owner.counts.ahead_failed.fetch_add(1, std::memory_order_relaxed);
    {
        const std::scoped_lock lock(g_owner.lock);
        Release(*slot);
        if (a.size == 0) {
            std::free(a.data);
            return a.failed ? FailedExit(r, saved) : 0;
        }
        if (void* fit = std::realloc(a.data, a.size)) a.data = static_cast<decltype(a.data)>(fit);
        *slot = {strm, a.data, a.size, a.failed};
        g_owner.live += a.size;
    }
    Put<std::uint64_t>(z, Stream::kNextIn, reinterpret_cast<std::uint64_t>(a.data));
    Put<std::uint32_t>(z, Stream::kAvailIn, std::uint32_t(a.size));
    g_owner.counts.ahead.fetch_add(1, std::memory_order_relaxed);
    g_owner.counts.ahead_bytes.fetch_add(a.size, std::memory_order_relaxed);
    return 0;
}

std::uint64_t Take(std::atomic<std::uint64_t>& now, std::atomic<std::uint64_t>& seen) noexcept {
    const std::uint64_t v = now.load(std::memory_order_relaxed);
    return v - seen.exchange(v, std::memory_order_relaxed);
}

constexpr const char* kOutcomeText[] = {"decoded whole", "not fresh", "block flush", "no input", "not a zlib header",
                                        "window larger than the stream's", "the decoder declined", "no decoder"};
static_assert(std::size(kOutcomeText) == std::size_t(Outcome::kCount));
}

Installed Install(std::uint8_t* image, std::size_t size) noexcept {
    const long mode = Lantern::Switches::Get().dcx_inflate;
    if (mode <= 0) return Installed::NotAsked;
    if (!LANTERN_DCX_DECODER) {
        host_log("DCX inflate: off, this build has no native decoder (LANTERN_DCX_INFLATE=%ld)", mode);
        return Installed::NoDecoder;
    }
    if (const Site site = FirstDifferent(image, size); site != Site::None) {
        host_log("DCX inflate: not installed, the game's %s differs from 1.09",
                 site == Site::Inflate ? "inflate" : site == Site::InflateEnd ? "inflateEnd" : "decompression reader");
        return Installed::Refused;
    }
    const bool ahead = mode >= kModeAhead;
    std::array<Hook, 3> hooks;
    const std::size_t count = ahead ? 3 : 1;
    if (!Prepare(hooks[0], image, size, kInflate, SiteKind::Entry, kInflateEntry, OnInflate) ||
        (ahead && (!Prepare(hooks[1], image, size, kInflateEnd, SiteKind::Entry, kInflateEndEntry, OnInflateEnd) ||
                   !Prepare(hooks[2], image, size, kReader, SiteKind::Entry, kReaderEntry, OnRead)))) {
        for (Hook& h : hooks) Discard(h);
        host_log("DCX inflate: not installed, the hooks could not be prepared");
        return Installed::Refused;
    }
    g_owner.reader_vtable = reinterpret_cast<std::uint64_t>(image + kReaderVtable);
    g_owner.whole.store(mode >= kModeWhole, std::memory_order_relaxed);
    g_owner.ahead.store(ahead, std::memory_order_relaxed);
    if (const WriteResult result = Commit(std::span<Hook>(hooks.data(), count)); result != WriteResult::Applied) {
        g_owner.whole.store(false, std::memory_order_relaxed);
        g_owner.ahead.store(false, std::memory_order_relaxed);
        host_log("DCX inflate: not installed, the hooks %s", BbEngine::Describe(result));
        return Installed::Refused;
    }
    host_log("DCX inflate: on, whole zlib streams decode natively%s (LANTERN_DCX_INFLATE=%ld)",
             ahead ? " and the DCX reader reads its stream whole first" : "", mode);
    return Installed::Yes;
}

void Report() noexcept {
    if (!g_owner.whole.load(std::memory_order_relaxed)) return;
    Counters& c = g_owner.counts;
    Counters& r = g_owner.reported;
    const std::uint64_t whole = Take(c.whole, r.whole), bytes = Take(c.whole_bytes, r.whole_bytes);
    const std::uint64_t ahead = Take(c.ahead, r.ahead), ahead_bytes = Take(c.ahead_bytes, r.ahead_bytes);
    const std::uint64_t failed = Take(c.ahead_failed, r.ahead_failed), full = Take(c.ahead_full, r.ahead_full);
    char declined[256]{};
    std::size_t used = 0;
    for (std::size_t i = 1; i < c.outcome.size(); ++i) {
        const std::uint64_t n = Take(c.outcome[i], r.outcome[i]);
        if (!n || used >= sizeof declined) continue;
        const int w = std::snprintf(declined + used, sizeof declined - used, "%s%s %llu", used ? ", " : "", kOutcomeText[i],
                                    static_cast<unsigned long long>(n));
        if (w > 0) used += std::size_t(w);
    }
    host_log("DCX inflate: %llu streams decoded whole natively (%.1f MB); read whole first %llu (%.1f MB), read errors %llu, "
             "budget full %llu; the game's inflate kept: %s",
             static_cast<unsigned long long>(whole), double(bytes) / 1e6, static_cast<unsigned long long>(ahead),
             double(ahead_bytes) / 1e6, static_cast<unsigned long long>(failed), static_cast<unsigned long long>(full),
             used ? declined : "none");
}
}
