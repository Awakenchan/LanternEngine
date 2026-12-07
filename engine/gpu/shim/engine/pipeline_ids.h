// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>

#ifdef LANTERN_PIPELINE_IDS_MUTANTS
namespace BbEngine::PipelineIds {
inline int g_mutant = 0;
}
#define LANTERN_PIPELINE_IDS_PICK(n, wrong, right) (::BbEngine::PipelineIds::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_PIPELINE_IDS_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::PipelineIds {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr int kMutants = 9;

enum Mode : u8 { Off, On, Compare };

enum Kind : u32 { Stages, VertexInput, Blend, Raster, kKinds };
inline constexpr const char* kKindNames[kKinds] = {"stages", "vertex input", "blend", "raster"};

inline constexpr u32 kKindShift = 30;
inline constexpr u32 kIndexMask = (1u << kKindShift) - 1;
inline constexpr u32 kMaxIdsPerKind = 1u << 14;
inline constexpr u32 kMaxKindBytes = 512;
inline constexpr std::size_t kMaxPipelines = std::size_t{1} << 18;
inline constexpr u32 kPublishEvery = 1u << 20;

struct Part {
    Kind kind;
    u32 offset;
    u32 bytes;
};

template <std::size_t N> constexpr bool Tiles(const std::array<Part, N>& parts, std::size_t total) {
    std::size_t at = 0;
    for (const Part& part : parts) {
        if (part.offset != at || part.bytes == 0 || part.kind >= kKinds) return false;
        at += part.bytes;
    }
    return at == total;
}

template <std::size_t N> constexpr u32 KindBytes(const std::array<Part, N>& parts, Kind kind) {
    u32 total = 0;
    for (const Part& part : parts) {
        if (part.kind == kind) total += part.bytes;
    }
    return total;
}

template <std::size_t N> constexpr bool KindsFit(const std::array<Part, N>& parts) {
    for (u32 k = 0; k < kKinds; ++k) {
        const u32 bytes = KindBytes(parts, Kind(k));
        if (bytes == 0 || bytes > kMaxKindBytes) return false;
    }
    return true;
}

struct Tuple {
    std::array<u32, kKinds> ids{};
    bool operator==(const Tuple&) const = default;
};
static_assert(std::has_unique_object_representations_v<Tuple>);

struct TupleHash {
    std::size_t operator()(const Tuple& tuple) const noexcept {
        u64 h = 0x9e3779b97f4a7c15ull;
        for (const u32 id : tuple.ids) {
            h ^= id;
            h *= 0xff51afd7ed558ccdull;
            h ^= h >> 32;
        }
        return std::size_t(h);
    }
};

struct BytesHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view bytes) const noexcept {
        return std::hash<std::string_view>{}(bytes);
    }
};

constexpr u32 MakeId(Kind kind, u32 index) {
    return u32(kind) << kKindShift | index;
}
constexpr Kind KindOf(u32 id) {
    return Kind(id >> kKindShift);
}
constexpr u32 IndexOf(u32 id) {
    return id & kIndexMask;
}

enum Count : u8 { Lookups, TupleHits, TupleMisses, Refused, MemoHits, Interned, Checked, Differ, Forgotten, kCounts };
inline constexpr const char* kCountNames[kCounts] = {"lookups",  "tuple hits", "tuple misses", "refused", "memo hits",
                                                     "interned", "checked",    "differ",       "forgotten"};

struct Counts {
    std::array<u64, kCounts> n{};
    std::array<u64, kKinds> memo_hits{};
    std::array<u64, kKinds> interned{};
};

class Interner {
public:
    u32 Intern(Kind kind, std::string_view bytes, Counts& counts) {
        const std::size_t compared = LANTERN_PIPELINE_IDS_PICK(1, bytes.size() / 2, bytes.size());
        if (last_id_ && last_.size() == bytes.size() && std::memcmp(last_.data(), bytes.data(), compared) == 0) {
            ++counts.memo_hits[kind];
            ++counts.n[MemoHits];
            return last_id_;
        }
        u32 id = 0;
        if (const auto found = ids_.find(bytes); found != ids_.end()) {
            id = found->second;
        } else if (ids_.size() + 1 < LANTERN_PIPELINE_IDS_PICK(2, kMaxIdsPerKind + 2, kMaxIdsPerKind)) {
            const u32 index = LANTERN_PIPELINE_IDS_PICK(3, u32(ids_.empty() ? 1 : ids_.size()), u32(ids_.size() + 1));
            id = MakeId(kind, index);
            ids_.emplace(std::string(bytes), id);
            ++counts.interned[kind];
            ++counts.n[Interned];
        }
        if (id) {
            if (LANTERN_PIPELINE_IDS_PICK(4, last_.empty(), true)) last_.assign(bytes.data(), bytes.size());
            last_id_ = id;
        }
        return id;
    }

    std::size_t Size() const {
        return ids_.size();
    }

private:
    std::unordered_map<std::string, u32, BytesHash, std::equal_to<>> ids_;
    std::string last_;
    u32 last_id_ = 0;
};

template <std::size_t N> class Ids {
public:
    explicit Ids(const std::array<Part, N>& parts) : parts_(parts) {}

    bool Of(std::span<const u8> key, Tuple& tuple, Counts& counts) {
        bool known = true;
        for (u32 k = 0; k < kKinds; ++k) {
            u32 used = 0;
            for (const Part& part : parts_) {
                if (part.kind != k) continue;
                if (LANTERN_PIPELINE_IDS_PICK(5, part.kind == Raster && used != 0, false)) continue;
                std::memcpy(scratch_.data() + used, key.data() + part.offset, part.bytes);
                used += part.bytes;
            }
            const u32 id = interners_[k].Intern(Kind(k), std::string_view(scratch_.data(), used), counts);
            tuple.ids[k] = id;
            known &= id != 0;
        }
        return known;
    }

    std::size_t Distinct(Kind kind) const {
        return interners_[kind].Size();
    }

private:
    std::array<Part, N> parts_;
    std::array<Interner, kKinds> interners_{};
    std::array<char, kMaxKindBytes> scratch_{};
};

template <typename Pipeline> class Table {
public:
    const Pipeline* Find(const Tuple& tuple, bool known) const {
        if (LANTERN_PIPELINE_IDS_PICK(6, false, !known)) return nullptr;
        const auto found = map_.find(tuple);
        return found == map_.end() ? nullptr : found->second;
    }

    bool Remember(const Tuple& tuple, bool known, const Pipeline* pipeline) {
        if (LANTERN_PIPELINE_IDS_PICK(6, false, !known) || !pipeline || map_.size() >= kMaxPipelines) return false;
        map_.insert_or_assign(tuple, pipeline);
        return true;
    }

    std::size_t Forget(const Pipeline* pipeline) {
        if (LANTERN_PIPELINE_IDS_PICK(7, true, false)) return 0;
        return std::erase_if(map_, [pipeline](const auto& entry) { return entry.second == pipeline; });
    }

    void ForgetAll() {
        map_.clear();
    }

    std::size_t Size() const {
        return map_.size();
    }

private:
    std::unordered_map<Tuple, const Pipeline*, TupleHash> map_;
};

enum class Use : u8 { Key, Tuple, TupleAndCheck };

inline Use Judge(Mode mode, bool turned_off) {
    if (mode == Off || turned_off) return Use::Key;
    return LANTERN_PIPELINE_IDS_PICK(8, mode == Compare, mode == On) ? Use::Tuple : Use::TupleAndCheck;
}

inline bool Same(const void* by_tuple, const void* by_key) {
    return by_tuple == nullptr || LANTERN_PIPELINE_IDS_PICK(9, true, by_tuple == by_key);
}

inline int FormatDifference(char* out, std::size_t size, const Tuple& tuple, u64 key_hash, u64 tuple_key_hash) {
    return std::snprintf(out, size,
                         "Pipeline ids: the id tuple chose another pipeline than the key (stages %08x, vertex input %08x, "
                         "blend %08x, raster %08x; key %016llx, tuple's pipeline key %016llx). LANTERN_PIPELINE_IDS is off "
                         "for the rest of this session; to keep it off at the next start set LANTERN_PIPELINE_IDS=0",
                         tuple.ids[Stages], tuple.ids[VertexInput], tuple.ids[Blend], tuple.ids[Raster],
                         static_cast<unsigned long long>(key_hash), static_cast<unsigned long long>(tuple_key_hash));
}

inline int FormatCounts(char* out, std::size_t size, Mode mode, const Counts& c, std::size_t pipelines,
                        const std::array<std::size_t, kKinds>& distinct) {
    return std::snprintf(out, size,
                         "Pipeline ids (LANTERN_PIPELINE_IDS=%d): lookups %llu, tuple hits %llu, misses %llu, refused %llu; "
                         "memo hits stages %llu vertex input %llu blend %llu raster %llu; distinct stages %zu vertex input %zu "
                         "blend %zu raster %zu; tuples %zu; checked %llu, differ %llu, forgotten %llu",
                         int(mode), static_cast<unsigned long long>(c.n[Lookups]), static_cast<unsigned long long>(c.n[TupleHits]),
                         static_cast<unsigned long long>(c.n[TupleMisses]), static_cast<unsigned long long>(c.n[Refused]),
                         static_cast<unsigned long long>(c.memo_hits[Stages]), static_cast<unsigned long long>(c.memo_hits[VertexInput]),
                         static_cast<unsigned long long>(c.memo_hits[Blend]), static_cast<unsigned long long>(c.memo_hits[Raster]),
                         distinct[Stages], distinct[VertexInput], distinct[Blend], distinct[Raster], pipelines,
                         static_cast<unsigned long long>(c.n[Checked]), static_cast<unsigned long long>(c.n[Differ]),
                         static_cast<unsigned long long>(c.n[Forgotten]));
}

}
