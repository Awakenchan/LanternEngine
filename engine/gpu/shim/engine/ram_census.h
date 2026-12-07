// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <cstdlib>
#include <vector>

namespace BbEngine::RamCensus {
using u64 = std::uint64_t;

constexpr u64 kPage = 4096;
constexpr u64 kDefaultWindow = u64(16) << 20;

inline u64 ImportWindowBytes(const char* text) {
    if (!text || !*text) return kDefaultWindow;
    char* end = nullptr;
    const unsigned long long mib = std::strtoull(text, &end, 10);
    if (!end || *end) return kDefaultWindow;
    switch (mib) {
    case 16: case 32: case 64: case 128: case 256: return u64(mib) << 20;
    default: return kDefaultWindow;
    }
}

inline u64 WindowCount(u64 direct_bytes, u64 window) {
    return window ? (direct_bytes + window - 1) / window : 0;
}

class PoolPages {
public:
    explicit PoolPages(u64 bytes) : pages_(bytes / kPage), bits_((pages_ + 63) / 64, 0) {}

    u64 Bytes() const { return pages_ * kPage; }

    bool MarkPage(u64 offset) {
        const u64 page = offset / kPage;
        if (page >= pages_) return false;
        const u64 bit = u64(1) << (page % 64);
        if (bits_[page / 64] & bit) return false;
        bits_[page / 64] |= bit;
        ++marked_;
        return true;
    }

    u64 MarkRange(u64 offset, u64 size) {
        u64 added = 0;
        const u64 end = offset + size < Bytes() ? offset + size : Bytes();
        for (u64 at = offset & ~(kPage - 1); at < end; at += kPage) added += MarkPage(at) ? kPage : 0;
        return added;
    }

    u64 MarkedBytes() const { return marked_ * kPage; }

private:
    u64 pages_;
    std::vector<u64> bits_;
    u64 marked_ = 0;
};

struct Tally {
    u64 seen_ws = 0;
    u64 once_ws = 0;
    u64 pinned = 0;
    u64 pinned_outside_ws = 0;
    u64 once_total = 0;
};

inline u64 Twice(const Tally& t) {
    return t.seen_ws > t.once_ws ? t.seen_ws - t.once_ws : 0;
}

inline void AddWorkingSetPage(PoolPages& pool, Tally& t, u64 offset) {
    t.seen_ws += kPage;
    if (pool.MarkPage(offset)) t.once_ws += kPage;
}

inline void AddPinned(PoolPages& pool, Tally& t, u64 offset, u64 size) {
    t.pinned += size;
    t.pinned_outside_ws += pool.MarkRange(offset, size);
}

inline void Finish(const PoolPages& pool, Tally& t) {
    t.once_total = pool.MarkedBytes();
}

}
