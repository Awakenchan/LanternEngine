// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#ifdef LANTERN_GX_TEXTURE_VIEWS_MUTANTS
namespace BbEngine::GxTextureViews {
inline int g_mutant = 0;
}
#define LANTERN_GX_TEXTURE_VIEWS_PICK(n, wrong, right) (::BbEngine::GxTextureViews::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_GX_TEXTURE_VIEWS_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::GxTextureViews {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr int kMutants = 12;
inline constexpr const char* kSwitch = "LANTERN_GX_TEXTURE_VIEWS";
inline constexpr u32 kSharpWords = 4;
inline constexpr u64 kHashHalf = 32ull << 10;
inline constexpr u32 kHashEvery = 8;

enum Mode : u8 { Off, On, Compare };

inline Mode ModeOf(int value) {
    return value == 1 ? On : value == 2 ? Compare : Off;
}

using Sharp = std::array<u64, kSharpWords>;

struct alignas(64) Entry {
    Sharp sharp{};
    u64 view = 0;
    u32 image_index = 0;
    u32 layout = 0;
    u32 layout_version = 0;
    u32 epoch = 0;
    u32 tick = 0;
    u8 view_flags = 0;
    u8 filled = 0;
    u8 pad[2]{};
};
static_assert(sizeof(Entry) == 64, "an entry is one line");

struct Proof {
    u64 address = 0, bytes = 0, hash = 0;
};

inline std::atomic<u32> g_epoch{1};
inline std::atomic<u64> g_moves{0};

inline u32 Epoch() {
    return g_epoch.load(std::memory_order_seq_cst);
}

inline void Moved(u8& held) {
    if (__atomic_load_n(&held, __ATOMIC_SEQ_CST) == 0) return;
    if (LANTERN_GX_TEXTURE_VIEWS_PICK(1, false, __atomic_exchange_n(&held, u8(0), __ATOMIC_SEQ_CST) != 0)) {
        g_epoch.fetch_add(1, std::memory_order_seq_cst);
        g_moves.fetch_add(1, std::memory_order_relaxed);
    }
}

inline void Hold(u8& held) {
    __atomic_store_n(&held, u8(1), __ATOMIC_SEQ_CST);
}

enum Answer : u8 { Hit, Empty, OtherKey, OtherFlags, EpochMoved, TickMoved, kAnswers };
inline constexpr const char* kAnswerNames[kAnswers] = {"hit", "empty", "another view", "other view flags", "a change moved the epoch",
                                                       "a new GC period"};

constexpr Answer Look(const Entry& e, const Sharp& sharp, u8 view_flags, u32 epoch, u32 tick) {
    if (!e.filled) return Empty;
    for (u32 i = 0; i < kSharpWords; ++i) {
        if (e.sharp[i] != sharp[i] && LANTERN_GX_TEXTURE_VIEWS_PICK(2, i != 0, true)) return OtherKey;
    }
    if (LANTERN_GX_TEXTURE_VIEWS_PICK(3, false, e.view_flags != view_flags)) return OtherFlags;
    if (LANTERN_GX_TEXTURE_VIEWS_PICK(4, false, e.epoch != epoch)) return EpochMoved;
    if (LANTERN_GX_TEXTURE_VIEWS_PICK(5, false, e.tick != tick)) return TickMoved;
    return Hit;
}

struct Served {
    u64 view = 0;
    u32 layout = 0, image_index = 0, layout_version = 0;
};

inline void Fill(Entry& e, const Sharp& sharp, u8 view_flags, const Served& s, u32 epoch, u32 tick) {
    e.sharp = sharp;
    e.view = s.view;
    e.layout = s.layout;
    e.image_index = s.image_index;
    e.layout_version = s.layout_version;
    e.epoch = epoch;
    e.tick = tick;
    e.view_flags = view_flags;
    e.filled = 1;
}

inline u64 Mix(u64 h, u64 v) {
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    return h * 0xff51afd7ed558ccdull;
}

inline u64 HashSpan(const u8* bytes, u64 size, u64 h) {
    u64 i = 0;
    for (; i + 8 <= size; i += 8) {
        u64 v;
        std::memcpy(&v, bytes + i, 8);
        h = Mix(h, v);
    }
    u64 tail = 0;
    if (i < size) std::memcpy(&tail, bytes + i, size - i);
    return Mix(h, tail);
}

inline u64 GuestHash(const u8* bytes, u64 size) {
    u64 h = Mix(0x7e47, size);
    if (size <= 2 * kHashHalf) return HashSpan(bytes, size, h) | 1;
    h = HashSpan(bytes, LANTERN_GX_TEXTURE_VIEWS_PICK(6, 8, kHashHalf), h);
    return HashSpan(bytes + size - kHashHalf, kHashHalf, h) | 1;
}

inline u64 DescriptorHash(u64 sampler, u64 view, u32 layout) {
    struct Packed {
        u64 sampler, view;
        u32 layout, zero;
    };
    const Packed p{sampler, view, LANTERN_GX_TEXTURE_VIEWS_PICK(11, 0u, layout), 0};
    u8 bytes[sizeof(Packed)];
    std::memcpy(bytes, &p, sizeof bytes);
    return HashSpan(bytes, sizeof bytes, Mix(0xde5c, sizeof bytes)) | 1;
}

inline bool SameBytes(u64 entry, u64 bound) {
    return LANTERN_GX_TEXTURE_VIEWS_PICK(12, true, entry == bound);
}

enum Difference : u8 { Same, OtherObject, OldRefused, View, Layout, Image, Guest, kDifferences };
inline constexpr const char* kDifferenceNames[kDifferences] = {"same", "its object slot holds another view", "the old path did not serve it",
                                                               "another view", "another layout", "another image",
                                                               "its guest bytes changed with the epoch standing"};

struct Old {
    bool other_key = false;
    bool served = false;
    Served s;
};

inline Difference Contrast(const Entry& e, const Old& old, bool guest_checked, bool guest_changed) {
    if (LANTERN_GX_TEXTURE_VIEWS_PICK(10, false, old.other_key)) return OtherObject;
    if (guest_checked && LANTERN_GX_TEXTURE_VIEWS_PICK(7, false, guest_changed) && !old.served) return Guest;
    if (!old.served) return OldRefused;
    if (e.view != old.s.view) return View;
    if (LANTERN_GX_TEXTURE_VIEWS_PICK(8, false, e.layout != old.s.layout)) return Layout;
    if (e.image_index != old.s.image_index) return Image;
    return Same;
}

inline bool Differs(Difference d) {
    return d != Same && LANTERN_GX_TEXTURE_VIEWS_PICK(9, true, d != OtherObject);
}

struct Tally {
    u64 looked = 0;
    std::array<u64, kAnswers> answers{};
    u64 fills = 0, fill_refused = 0;
    u64 checked = 0, differ = 0;
    std::array<u64, kDifferences> differences{};
    u64 guest_checked = 0, guest_unseen = 0;
    u64 bytes_checked = 0, bytes_differ = 0;
};

inline void Count(Tally& t, Difference d) {
    ++t.checked;
    ++t.differences[d];
    t.differ += Differs(d);
}

inline void CountBytes(Tally& t, bool same) {
    ++t.bytes_checked;
    t.bytes_differ += !same;
}

inline Tally Since(const Tally& now, const Tally& then) {
    Tally d;
    d.looked = now.looked - then.looked;
    for (u32 i = 0; i < kAnswers; ++i) d.answers[i] = now.answers[i] - then.answers[i];
    d.fills = now.fills - then.fills;
    d.fill_refused = now.fill_refused - then.fill_refused;
    d.checked = now.checked - then.checked;
    d.differ = now.differ - then.differ;
    for (u32 i = 0; i < kDifferences; ++i) d.differences[i] = now.differences[i] - then.differences[i];
    d.guest_checked = now.guest_checked - then.guest_checked;
    d.guest_unseen = now.guest_unseen - then.guest_unseen;
    d.bytes_checked = now.bytes_checked - then.bytes_checked;
    d.bytes_differ = now.bytes_differ - then.bytes_differ;
    return d;
}

inline std::size_t Format(char* out, std::size_t size, Mode mode, const Tally& t, u64 moves) {
    int n = std::snprintf(out, size, "  Texture view entries (%s=%d): %llu looked up, %llu hits", kSwitch, int(mode),
                          static_cast<unsigned long long>(t.looked), static_cast<unsigned long long>(t.answers[Hit]));
    for (u32 a = 1; a < kAnswers && n > 0 && std::size_t(n) < size; ++a) {
        if (!t.answers[a]) continue;
        n += std::snprintf(out + n, size - n, ", %llu %s", static_cast<unsigned long long>(t.answers[a]), kAnswerNames[a]);
    }
    if (n > 0 && std::size_t(n) < size) {
        n += std::snprintf(out + n, size - n, "; %llu filled, %llu not filled (changed while filling); epoch moved %llu times",
                           static_cast<unsigned long long>(t.fills), static_cast<unsigned long long>(t.fill_refused),
                           static_cast<unsigned long long>(moves));
    }
    if (mode == Compare && n > 0 && std::size_t(n) < size) {
        n += std::snprintf(out + n, size - n, "; checked %llu, differ %llu", static_cast<unsigned long long>(t.checked),
                           static_cast<unsigned long long>(t.differ));
        for (u32 d = 1; d < kDifferences && n > 0 && std::size_t(n) < size; ++d) {
            if (!t.differences[d]) continue;
            n += std::snprintf(out + n, size - n, " (%llu %s)", static_cast<unsigned long long>(t.differences[d]), kDifferenceNames[d]);
        }
        if (n > 0 && std::size_t(n) < size) {
            n += std::snprintf(out + n, size - n, "; descriptor bytes compared %llu, differ %llu",
                               static_cast<unsigned long long>(t.bytes_checked), static_cast<unsigned long long>(t.bytes_differ));
        }
        if (n > 0 && std::size_t(n) < size) {
            n += std::snprintf(out + n, size - n, "; guest bytes hashed %llu, changed while the old path also served %llu",
                               static_cast<unsigned long long>(t.guest_checked), static_cast<unsigned long long>(t.guest_unseen));
        }
    }
    return n < 0 ? 0 : std::size_t(n) < size ? std::size_t(n) : size - 1;
}
}
