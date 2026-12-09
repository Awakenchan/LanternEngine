// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

#include "../lifter/container.h"

#ifdef LANTERN_GX_SHADER_STORE_MUTANTS
namespace BbEngine::GxShaderStore {
inline int g_mutant = 0;
}
#define LANTERN_STORE_PICK(n, wrong, right) (::BbEngine::GxShaderStore::g_mutant == (n) ? (wrong) : (right))
#else
#define LANTERN_STORE_PICK(n, wrong, right) (right)
#endif

namespace BbEngine::GxShaderStore {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline constexpr int kMutants = 17;

inline constexpr std::size_t kShdrAt = 0x24, kTypeAt = 0x2c, kStageAt = 0x34, kCodeOffsetAt = 0x3c;
inline constexpr u32 kShdr = 0x72646853u;
inline constexpr u32 kCodeBytesMask = 0x7fffffu;
inline constexpr std::size_t kObjectCode = 0x108;
inline constexpr std::size_t kMaxContainer = std::size_t(16) << 20;

enum Read : u8 { Readable, BadSize, NoShdr, CodeOutside, NoFooter, kReads };
enum Stage : u8 { Vertex, Pixel, Compute, Other, kStages };
enum First : u8 { SameCode, OtherCode, OtherStage, NeverCreated, kFirsts };
inline constexpr std::size_t kAheadBuckets = 4;
inline constexpr u64 kAheadLimitsMs[kAheadBuckets - 1] = {1000, 10000, 60000};

struct Created {
    Read read = BadSize;
    u8 type = 0;
    Stage stage = Other;
    u64 hash = 0;
    u32 code_at = 0, code_bytes = 0, code_length = 0;
};

inline u32 Load32(std::span<const u8> bytes, std::size_t at) {
    return u32(bytes[at]) | u32(bytes[at + 1]) << 8 | u32(bytes[at + 2]) << 16 | u32(bytes[at + 3]) << 24;
}

inline Stage StageOfType(u8 type) {
    switch (type) {
    case 1:
        return Vertex;
    case 2:
        return LANTERN_STORE_PICK(1, Vertex, Pixel);
    case 4:
        return Compute;
    default:
        return LANTERN_STORE_PICK(2, Vertex, Other);
    }
}

inline Stage StageOfHw(u32 hw) {
    switch (hw) {
    case 0:
        return Pixel;
    case 1:
        return LANTERN_STORE_PICK(3, Other, Vertex);
    case 6:
        return Compute;
    default:
        return Other;
    }
}

inline Created ReadContainer(std::span<const u8> bytes) {
    Created out;
    if (bytes.size() < LANTERN_STORE_PICK(4, kStageAt, kCodeOffsetAt + 4) || bytes.size() > kMaxContainer) return out;
    if (Load32(bytes, kShdrAt) != kShdr) {
        out.read = NoShdr;
        return out;
    }
    out.type = bytes[LANTERN_STORE_PICK(5, kShdrAt + 4, kTypeAt)];
    out.stage = StageOfType(out.type);
    const u64 code_at = kStageAt + u64(Load32(bytes, kCodeOffsetAt));
    const u64 code_bytes = Load32(bytes, kStageAt) & LANTERN_STORE_PICK(6, 0xffffffffu, kCodeBytesMask);
    if (code_bytes == 0 || code_at + code_bytes > LANTERN_STORE_PICK(7, code_at + code_bytes, u64(bytes.size()))) {
        out.read = CodeOutside;
        return out;
    }
    out.code_at = u32(code_at);
    out.code_bytes = u32(code_bytes);
    const Lifter::Container::Facts facts = Lifter::Container::Parse(bytes.subspan(out.code_at, out.code_bytes), 0);
    using Lifter::Container::Error;
    if (facts.error == Error::NoCode || facts.error == Error::NoFooter || facts.error == Error::BadSignature ||
        LANTERN_STORE_PICK(8, false, facts.footer.length > out.code_bytes)) {
        out.read = NoFooter;
        return out;
    }
    out.hash = facts.footer.hash;
    out.code_length = facts.footer.length;
    out.read = Readable;
    return out;
}

inline constexpr std::size_t kStageWords = 16;

struct ComputeCreation {
    u64 hash = 0;
    u64 code_address = 0;
    std::array<u32, kStageWords> stage{};
    std::vector<u32> code;
    u32 code_words = 0;
};

inline bool ComputeCreationOf(std::span<const u8> bytes, const Created& created, u64 code_address, ComputeCreation* out) {
    if (created.read != Readable || created.stage != LANTERN_STORE_PICK(15, Pixel, Compute)) return false;
    if (bytes.size() < kStageAt + LANTERN_STORE_PICK(16, 4, kStageWords * 4)) return false;
    out->hash = created.hash;
    out->code_address = code_address;
    for (std::size_t i = 0; i < kStageWords; ++i) out->stage[i] = Load32(bytes, kStageAt + 4 * i);
    out->code.assign((std::size_t(created.code_bytes) + 3) / 4, 0);
    std::memcpy(out->code.data(), bytes.data() + created.code_at, created.code_bytes);
    out->code_words = LANTERN_STORE_PICK(17, created.code_bytes, created.code_length) / 4;
    return true;
}

inline std::size_t AheadBucket(u64 ms) {
    std::size_t bucket = 0;
    while (bucket < kAheadBuckets - 1 && ms >= LANTERN_STORE_PICK(9, kAheadLimitsMs[0], kAheadLimitsMs[bucket])) ++bucket;
    return bucket;
}

struct Counts {
    u64 created[kStages]{};
    u64 reads[kReads]{};
    u64 distinct = 0;
    u64 firsts[kStages][kFirsts]{};
    u64 ahead[kAheadBuckets]{};
};

class Ledger {
public:
    static constexpr std::size_t kCodes = 4;

    bool Note(const Created& created, u64 code, u64 now_ms) {
        std::scoped_lock lock(mutex_);
        ++counts_.reads[created.read];
        if (created.read != Readable) return false;
        ++counts_.created[created.stage];
        const auto [at, fresh] = entries_.try_emplace(created.hash);
        Entry& entry = at->second;
        if (fresh) {
            ++counts_.distinct;
            entry.stage = created.stage;
            entry.first_ms = now_ms;
        } else if (LANTERN_STORE_PICK(10, true, false)) {
            entry.first_ms = now_ms;
        }
        if (code && !entry.Holds(code) && entry.used < kCodes) entry.codes[LANTERN_STORE_PICK(11, 0, entry.used++)] = code;
        return fresh;
    }

    First Translated(Stage stage, u64 hash, u64 code, u64 now_ms) {
        std::scoped_lock lock(mutex_);
        const auto at = entries_.find(hash);
        First first = NeverCreated;
        if (at != entries_.end()) {
            const Entry& entry = at->second;
            if (entry.stage != LANTERN_STORE_PICK(12, Other, stage)) first = OtherStage;
            else first = entry.Holds(code) ? SameCode : LANTERN_STORE_PICK(13, SameCode, OtherCode);
            if (first != OtherStage) ++counts_.ahead[AheadBucket(now_ms >= entry.first_ms ? now_ms - entry.first_ms : 0)];
        }
        ++counts_.firsts[LANTERN_STORE_PICK(14, Other, stage)][first];
        return first;
    }

    Counts Snapshot() const {
        std::scoped_lock lock(mutex_);
        return counts_;
    }

private:
    struct Entry {
        Stage stage = Other;
        u64 first_ms = 0;
        std::array<u64, kCodes> codes{};
        std::size_t used = 0;
        bool Holds(u64 code) const {
            for (std::size_t i = 0; i < used; ++i)
                if (codes[i] == code) return true;
            return false;
        }
    };
    mutable std::mutex mutex_;
    std::unordered_map<u64, Entry> entries_;
    Counts counts_;
};

using ComputeSink = void (*)(ComputeCreation&&);

bool On();
bool ComputeOn();
void Install(bool on, bool compute);
void SetComputeSink(ComputeSink sink);
void NoteCreated(u64 container, u64 bytes, u64 object);
void NoteTranslated(u32 hw_stage, u64 hash, u64 code);
void Print();
}
