// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>

#ifdef LANTERN_PRESOLVE_MUTANTS
namespace BbEngine::Presolve {
inline int g_mutant = 0;
}
#define LANTERN_PRESOLVE_PICK(n, wrong, right) (::BbEngine::Presolve::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_PRESOLVE_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::Presolve {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr int kMutants = 13;

enum Mode : u8 { Off, On, Compare };

enum Kind : u8 { Sampler, kKinds };
inline constexpr std::array<const char*, kKinds> kKindNames = {"samplers"};

inline constexpr unsigned kMinHardwareThreads = 8;
inline constexpr u32 kMost = 48;
inline constexpr u32 kSlotBits = 12;
inline constexpr u32 kSlots = 1u << kSlotBits;
inline constexpr u64 kPacketAlign = 64;
inline constexpr u64 kWindowBytes = u64(kSlots) * kPacketAlign;
inline constexpr u32 kTakeSpins = 4096;
inline constexpr u64 kKeyMask = 0x00ffffffffffffffull;
inline constexpr int kKindShift = 56;

constexpr int ReaderThreads(unsigned hardware_threads) {
    return hardware_threads >= LANTERN_PRESOLVE_PICK(1, 1u, kMinHardwareThreads) ? 1 : 0;
}

constexpr u64 KeyOf(Kind kind, u64 key) {
    return u64(kind) << kKindShift | (key & LANTERN_PRESOLVE_PICK(2, ~0ull, kKeyMask));
}

constexpr Kind KindOf(u64 key) {
    return Kind(key >> kKindShift);
}

struct Entry {
    u64 key = 0;
    u64 answer = 0;
};

struct Sink {
    u32 n = 0;
    u32 lost = 0;
    std::array<Entry, kMost> e{};
    void Clear() {
        n = 0;
        lost = 0;
    }
    void Add(Kind kind, u64 key, u64 answer) {
        if (n < LANTERN_PRESOLVE_PICK(3, kMost - 1, kMost)) {
            e[n++] = {KeyOf(kind, key), answer};
        } else {
            ++lost;
        }
    }
    std::span<const Entry> Entries() const {
        return {e.data(), n};
    }
};

struct Record {
    u64 id = 0;
    std::array<u64, kKinds> writes{};
    Sink sink;
};

constexpr u32 SlotOf(u64 position) {
    return u32(position / LANTERN_PRESOLVE_PICK(4, 1, kPacketAlign)) & (kSlots - 1);
}

constexpr u64 IdOf(u64 position) {
    return position + 1;
}

constexpr bool InWindow(u64 position, u64 consumed) {
    return position >= consumed && position - consumed < LANTERN_PRESOLVE_PICK(5, kWindowBytes + kPacketAlign, kWindowBytes);
}

class PinGate {
public:
    bool TryPin(u64 position) {
        pin_.store(IdOf(position), std::memory_order_seq_cst);
        if (taking_.load(std::memory_order_seq_cst) >= LANTERN_PRESOLVE_PICK(6, IdOf(position) + 1, IdOf(position))) {
            Unpin();
            return false;
        }
        return true;
    }
    void Unpin() {
        pin_.store(0, std::memory_order_seq_cst);
        if (taker_waiting_.load(std::memory_order_seq_cst)) pin_.notify_one();
    }
    bool Take(u64 position) {
        const u64 id = IdOf(position);
        taking_.store(id, std::memory_order_seq_cst);
        if (LANTERN_PRESOLVE_PICK(7, true, pin_.load(std::memory_order_seq_cst) != id)) return false;
        for (u32 spins = 0; spins < kTakeSpins; ++spins) {
            if (pin_.load(std::memory_order_seq_cst) != id) return true;
#if defined(__x86_64__) || defined(_M_X64)
            __builtin_ia32_pause();
#endif
        }
        taker_waiting_.store(true, std::memory_order_seq_cst);
        while (pin_.load(std::memory_order_seq_cst) == id) pin_.wait(id, std::memory_order_seq_cst);
        taker_waiting_.store(false, std::memory_order_seq_cst);
        return true;
    }

private:
    alignas(64) std::atomic<u64> pin_{0};
    alignas(64) std::atomic<u64> taking_{0};
    std::atomic<bool> taker_waiting_{false};
};

enum Class : u8 { Equal, NotMade, Missed, Changed, Different, ReaderOnly, kClasses };
inline constexpr std::array<const char*, kClasses> kClassNames = {"equal", "not made yet", "missed", "changed since",
                                                                  "different", "the reader's only"};

constexpr bool Bad(Class c) {
    return c == Missed || LANTERN_PRESOLVE_PICK(8, false, c == Different);
}

constexpr Class Classify(bool stage_b_has_key, u64 stage_b_answer, u64 reader_answer, bool written_since) {
    if (!stage_b_has_key) return ReaderOnly;
    if (stage_b_answer == reader_answer) return Equal;
    if (LANTERN_PRESOLVE_PICK(9, false, reader_answer == 0)) return written_since ? NotMade : Missed;
    return LANTERN_PRESOLVE_PICK(10, !written_since, written_since) ? Changed : Different;
}

inline const Entry* LastFor(std::span<const Entry> entries, u64 key) {
    if (LANTERN_PRESOLVE_PICK(11, true, false)) {
        for (const Entry& e : entries) {
            if (e.key == key) return &e;
        }
        return nullptr;
    }
    for (std::size_t i = entries.size(); i-- > 0;) {
        if (entries[i].key == key) return &entries[i];
    }
    return nullptr;
}

struct DrawResult {
    bool compared = false;
    bool bad = false;
    Class what = Equal;
    Entry reader{};
    u64 stage_b_answer = 0;
};

struct Tally {
    std::array<std::array<std::atomic<u64>, kClasses>, kKinds> classes{};
    std::atomic<u64> looked{0}, late{0}, behind{0}, lost{0}, entries{0};
    std::atomic<u64> taken{0}, takes_waited{0}, compared{0}, no_record{0}, empty{0};
};

inline void Bump(std::atomic<u64>& counter, u64 n = 1) {
    counter.fetch_add(n, std::memory_order_relaxed);
}

template <typename WrittenSince>
inline DrawResult CompareDraw(std::span<const Entry> stage_b, const Record& record, u64 id, WrittenSince&& written_since,
                        Tally& tally) {
    DrawResult first;
    if (record.id != LANTERN_PRESOLVE_PICK(12, record.id, id)) {
        Bump(tally.no_record);
        return first;
    }
    if (record.sink.n == 0 || stage_b.empty()) {
        Bump(tally.empty);
        return first;
    }
    Bump(tally.compared);
    first.compared = true;
    for (const Entry& e : record.sink.Entries()) {
        const Kind kind = KindOf(e.key);
        if (kind >= kKinds) continue;
        const Entry* mine = LastFor(stage_b, e.key);
        const bool written = written_since(kind, record.writes[kind]);
        const Class c = Classify(mine != nullptr, mine ? mine->answer : 0, e.answer, written);
        Bump(tally.classes[kind][c]);
        if (Bad(c) && !first.bad) {
            first.bad = true;
            first.what = c;
            first.reader = e;
            first.stage_b_answer = mine ? mine->answer : 0;
        }
    }
    return first;
}

struct Counts {
    std::array<std::array<u64, kClasses>, kKinds> classes{};
    u64 looked = 0, late = 0, behind = 0, lost = 0, entries = 0;
    u64 taken = 0, takes_waited = 0, compared = 0, no_record = 0, empty = 0;
};

inline Counts Read(const Tally& t) {
    Counts c;
    for (u32 k = 0; k < kKinds; ++k) {
        for (u32 i = 0; i < kClasses; ++i) c.classes[k][i] = t.classes[k][i].load(std::memory_order_relaxed);
    }
    c.looked = t.looked.load(std::memory_order_relaxed);
    c.late = t.late.load(std::memory_order_relaxed);
    c.behind = t.behind.load(std::memory_order_relaxed);
    c.lost = t.lost.load(std::memory_order_relaxed);
    c.entries = t.entries.load(std::memory_order_relaxed);
    c.taken = t.taken.load(std::memory_order_relaxed);
    c.takes_waited = t.takes_waited.load(std::memory_order_relaxed);
    c.compared = t.compared.load(std::memory_order_relaxed);
    c.no_record = t.no_record.load(std::memory_order_relaxed);
    c.empty = t.empty.load(std::memory_order_relaxed);
    return c;
}

constexpr u64 Checked(const Counts& c) {
    u64 n = 0;
    for (u32 k = 0; k < kKinds; ++k) {
        for (u32 i = 0; i < kClasses; ++i) {
            if (i != ReaderOnly) n += c.classes[k][i];
        }
    }
    return n;
}

constexpr u64 Differ(const Counts& c) {
    u64 n = 0;
    for (u32 k = 0; k < kKinds; ++k) n += c.classes[k][Missed] + c.classes[k][LANTERN_PRESOLVE_PICK(13, Changed, Different)];
    return n;
}

constexpr bool Suspect(const Counts& c, Mode mode) {
    if (c.taken > 0 && c.looked == 0) return true;
    if (mode == Compare && c.looked > 0 && c.compared == 0) return true;
    return mode == Compare && Checked(c) > 0 && Differ(c) == Checked(c);
}

inline int Format(char* out, std::size_t room, const Counts& c, Mode mode) {
    std::size_t used = 0;
    const auto put = [&](const char* format, auto... args) {
        if (used >= room) return;
        const int n = std::snprintf(out + used, room - used, format, args...);
        if (n > 0) used += static_cast<std::size_t>(n);
    };
    using ull = unsigned long long;
    put("Presolve (LANTERN_PRESOLVE=%d): reader looked at %llu draws (%llu answers, %llu lost), late %llu, behind %llu; "
        "stage B took %llu (%llu waited for the reader)",
        int(mode), ull(c.looked), ull(c.entries), ull(c.lost), ull(c.late), ull(c.behind), ull(c.taken), ull(c.takes_waited));
    if (mode == Compare) {
        put("; compared %llu draws (%llu without a record, %llu empty); checked %llu, differ %llu", ull(c.compared),
            ull(c.no_record), ull(c.empty), ull(Checked(c)), ull(Differ(c)));
        for (u32 k = 0; k < kKinds; ++k) {
            put("; %s:", kKindNames[k]);
            for (u32 i = 0; i < kClasses; ++i) put(" %llu %s%s", ull(c.classes[k][i]), kClassNames[i], i + 1 < kClasses ? "," : "");
        }
    }
    if (Suspect(c, mode)) put("%s", " INSTRUMENT SUSPECT");
    return static_cast<int>(used < room ? used : room - 1);
}

inline int FormatDifference(char* out, std::size_t room, const DrawResult& bad, u64 position) {
    const Kind kind = KindOf(bad.reader.key);
    const int n = std::snprintf(out, room,
                                "Presolve: compare: packet at %llu, %s key 0x%014llx: the reader answered %llu, stage B %llu "
                                "(%s); the reader and the compare are off for this session (LANTERN_PRESOLVE=0 at the next start)",
                                static_cast<unsigned long long>(position), kind < kKinds ? kKindNames[kind] : "unknown",
                                static_cast<unsigned long long>(bad.reader.key & kKeyMask),
                                static_cast<unsigned long long>(bad.reader.answer),
                                static_cast<unsigned long long>(bad.stage_b_answer), kClassNames[bad.what]);
    return n < 0 ? 0 : (std::size_t(n) < room ? n : int(room) - 1);
}
}
