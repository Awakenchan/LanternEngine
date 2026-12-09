// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <span>
#include <type_traits>
#include <vector>

#ifdef LANTERN_PROOF_CAPTURE_MUTANTS
namespace BbEngine::ProofCapture {
inline int g_mutant = 0;
}
#define LANTERN_PROOF_CAPTURE_PICK(n, wrong, right) (::BbEngine::ProofCapture::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_PROOF_CAPTURE_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::ProofCapture {
using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr int kMutants = 10;
inline constexpr char kMagic[8] = {'L', 'N', 'P', 'R', 'O', 'O', 'F', '1'};
inline constexpr u32 kVersion = 2;
inline constexpr u32 kMaxKeyBytes = 1024;
inline constexpr u32 kMaxGroups = 16;
inline constexpr u32 kMaxRegisters = 512;
inline constexpr u32 kRenderBytes = 640;
inline constexpr u32 kWholeBytes = 512;
inline constexpr u64 kDefaultCapacity = 192ull << 20;
inline constexpr u32 kDefaultTableBits = 20;

enum class Kind : u8 { Index = 1, StageA, Whole, Dispatch, Digest, kEnd };
inline constexpr u32 kKinds = static_cast<u32>(Kind::kEnd);
inline constexpr std::array<const char*, kKinds> kKindNames = {"", "index by handle", "GX whole stage A", "GX whole records",
                                                               "dispatch images by GX object", "draw digest"};

struct IndexEvent {
    u64 address, size;
    u64 seal_base, seal_bytes;
    u64 bound, bound_offset, bound_room;
    u64 old_buffer, old_offset;
    u64 hashed_address, hashed_size, prior_hash, hash;
    u32 seal_id, seal_generation;
    u8 use, why, persistent, uploaded, stale, game_differ, pad[2];
};
static_assert(std::is_trivially_copyable_v<IndexEvent> && sizeof(IndexEvent) % 8 == 0);

struct StageAEvent {
    u64 record, used, other, stand_in;
    u8 record_ok, register_ok, compiling, route, keys_equal, game_outcome, pad[2];
    u32 key_bytes, pad2;
};
static_assert(std::is_trivially_copyable_v<StageAEvent> && sizeof(StageAEvent) % 8 == 0);

struct WholeEvent {
    u64 record;
    u8 indexed, game_differ, pad[2];
    u32 registers;
    u8 render[kRenderBytes];
    u8 whole[kWholeBytes];
};
static_assert(std::is_trivially_copyable_v<WholeEvent> && sizeof(WholeEvent) % 8 == 0);

struct RegisterValue {
    u32 reg, value;
};

struct DispatchEvent {
    u64 held_uid, found_uid;
    u64 served_uid, looked_uid;
    u32 served_id, looked_id;
    u8 mode, taken_off, compute, memoizable, memo_served, first, registered, looked_up;
};
static_assert(std::is_trivially_copyable_v<DispatchEvent> && sizeof(DispatchEvent) % 8 == 0);

struct DigestEvent {
    u64 identity, digest;
    u64 vs, ps;
    u64 pipeline, images, buffers;
};
static_assert(std::is_trivially_copyable_v<DigestEvent>);

struct RecordHeader {
    u32 bytes;
    u8 kind, pad[3];
    u64 repeats;
};
static_assert(sizeof(RecordHeader) == 16);

struct GroupRange {
    u32 offset, size;
    char name[40];
};

struct FileHeader {
    char magic[8];
    u32 version, key_bytes;
    u32 groups, render_bytes, whole_bytes, kinds;
    u64 records;
    u64 seen[kKinds], unique[kKinds], dropped[kKinds];
    double seconds;
    GroupRange group[kMaxGroups];
};
static_assert(std::is_trivially_copyable_v<FileHeader>);

inline u64 Mix(u64 h, u64 v) {
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    return h * 0xff51afd7ed558ccdull;
}

inline u64 HashBody(Kind kind, const u8* body, u32 bytes) {
    u64 h = Mix(0xcbf29ce484222325ull, u64(kind) << 32 | bytes);
    u32 i = 0;
    for (; i + 8 <= bytes; i += 8) {
        u64 v;
        std::memcpy(&v, body + i, 8);
        h = Mix(h, v);
    }
    for (; i < bytes; ++i) h = Mix(h, body[i]);
    return h | 1;
}

inline u32 Padded(u32 bytes) {
    return (bytes + 7u) & ~7u;
}

class Journal {
public:
    bool Start(u64 capacity, u32 table_bits) {
        arena_ = std::unique_ptr<u8[]>(new (std::nothrow) u8[capacity]);
        slots_.assign(std::size_t(1) << table_bits, Slot{});
        if (!arena_) return false;
        capacity_ = capacity;
        mask_ = (u64(1) << table_bits) - 1;
        used_ = 0;
        header_ = {};
        std::memcpy(header_.magic, kMagic, sizeof kMagic);
        header_.version = kVersion;
        header_.render_bytes = kRenderBytes;
        header_.whole_bytes = kWholeBytes;
        header_.kinds = kKinds;
        return true;
    }

    void Describe(u32 key_bytes, std::span<const GroupRange> groups) {
        header_.key_bytes = key_bytes;
        header_.groups = u32(groups.size() < kMaxGroups ? groups.size() : kMaxGroups);
        for (u32 g = 0; g < header_.groups; ++g) header_.group[g] = groups[g];
    }

    void Add(Kind kind, std::span<const u8> a, std::span<const u8> b = {}, std::span<const u8> c = {}) {
        while (lock_.test_and_set(std::memory_order_acquire)) {
        }
        AddLocked(kind, a, b, c);
        lock_.clear(std::memory_order_release);
    }

    const FileHeader& Header() const {
        return header_;
    }

    bool Write(std::FILE* file, double seconds) {
        while (lock_.test_and_set(std::memory_order_acquire)) {
        }
        header_.seconds = seconds;
        const bool ok = std::fwrite(&header_, sizeof header_, 1, file) == 1 && (used_ == 0 || std::fwrite(arena_.get(), used_, 1, file) == 1);
        lock_.clear(std::memory_order_release);
        return ok;
    }

    u64 Used() const {
        return used_;
    }

private:
    struct Slot {
        u64 hash = 0, at = 0;
    };

    void AddLocked(Kind kind, std::span<const u8> a, std::span<const u8> b, std::span<const u8> c) {
        const u32 k = static_cast<u32>(kind);
        if (k == 0 || k >= kKinds) return;
        ++header_.seen[k];
        const u32 bytes = u32(a.size() + b.size() + c.size());
        std::array<u8, 8192> joined;
        if (bytes > joined.size()) {
            ++header_.dropped[k];
            return;
        }
        std::memcpy(joined.data(), a.data(), a.size());
        if (!b.empty()) std::memcpy(joined.data() + a.size(), b.data(), b.size());
        if (!c.empty()) std::memcpy(joined.data() + a.size() + b.size(), c.data(), c.size());
        const u64 hash = HashBody(kind, joined.data(), bytes);
        for (u64 probe = 0; probe <= mask_; ++probe) {
            Slot& slot = slots_[(hash + probe) & mask_];
            if (slot.hash == 0) {
                const u64 need = sizeof(RecordHeader) + Padded(bytes);
                if (used_ + need > capacity_) {
                    header_.dropped[k] += LANTERN_PROOF_CAPTURE_PICK(1, 0u, 1u);
                    return;
                }
                RecordHeader record{bytes, u8(kind), {}, 1};
                std::memcpy(arena_.get() + used_, &record, sizeof record);
                std::memcpy(arena_.get() + used_ + sizeof record, joined.data(), bytes);
                std::memset(arena_.get() + used_ + sizeof record + bytes, 0, Padded(bytes) - bytes);
                slot = {hash, used_};
                used_ += need;
                ++header_.records;
                ++header_.unique[k];
                return;
            }
            if (slot.hash != hash) continue;
            RecordHeader record;
            std::memcpy(&record, arena_.get() + slot.at, sizeof record);
            const bool same = record.kind == u8(kind) && record.bytes == bytes &&
                              std::memcmp(arena_.get() + slot.at + sizeof record, joined.data(), bytes) == 0;
            if (!same) continue;
            record.repeats += LANTERN_PROOF_CAPTURE_PICK(2, 0u, 1u);
            std::memcpy(arena_.get() + slot.at, &record, sizeof record);
            return;
        }
        ++header_.dropped[k];
    }

    std::unique_ptr<u8[]> arena_;
    std::vector<Slot> slots_;
    u64 capacity_ = 0, mask_ = 0, used_ = 0;
    FileHeader header_{};
    std::atomic_flag lock_ = ATOMIC_FLAG_INIT;
};

template <class T>
inline std::span<const u8> Bytes(const T& value) {
    return {reinterpret_cast<const u8*>(&value), sizeof value};
}

struct Record {
    Kind kind;
    u64 repeats;
    std::span<const u8> body;
};

struct Capture {
    FileHeader header{};
    std::vector<u8> data;
    std::vector<Record> records;
    const char* error = nullptr;
};

inline bool Parse(std::span<const u8> file, Capture& out) {
    out = {};
    if (file.size() < sizeof(FileHeader)) {
        out.error = "shorter than its header";
        return false;
    }
    std::memcpy(&out.header, file.data(), sizeof out.header);
    if (std::memcmp(out.header.magic, kMagic, sizeof kMagic) != 0 || out.header.version != kVersion) {
        out.error = "not a proof capture of this version";
        return false;
    }
    if (out.header.render_bytes != kRenderBytes || out.header.whole_bytes != kWholeBytes || out.header.kinds != kKinds ||
        out.header.key_bytes > kMaxKeyBytes || out.header.groups > kMaxGroups) {
        out.error = "written by an engine with other record layouts";
        return false;
    }
    out.data.assign(file.begin() + sizeof(FileHeader), file.end());
    u64 at = 0;
    while (at + sizeof(RecordHeader) <= out.data.size()) {
        RecordHeader record;
        std::memcpy(&record, out.data.data() + at, sizeof record);
        const u64 end = at + sizeof record + Padded(record.bytes);
        if (record.kind == 0 || record.kind >= kKinds || end > out.data.size() || record.repeats == 0) {
            out.error = "a record runs past the end or names no kind";
            return false;
        }
        out.records.push_back({Kind(record.kind), record.repeats, {out.data.data() + at + sizeof record, record.bytes}});
        at = end;
    }
    if (LANTERN_PROOF_CAPTURE_PICK(3, false, at != out.data.size() || out.records.size() != out.header.records)) {
        out.error = "the record count does not match the header";
        return false;
    }
    return true;
}

inline std::atomic<bool> g_on{false};
inline Journal* g_journal = nullptr;

inline bool On() {
    return g_on.load(std::memory_order_relaxed);
}

inline void Note(Kind kind, std::span<const u8> a, std::span<const u8> b = {}, std::span<const u8> c = {}) {
    if (g_journal) g_journal->Add(kind, a, b, c);
}

bool Begin(bool compares);
void Finish(double seconds);
}
