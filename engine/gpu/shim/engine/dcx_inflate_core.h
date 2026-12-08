// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include "hook_entries.h"
#if defined(LANTERN_HAVE_LIBDEFLATE)
#include <libdeflate.h>
#define LANTERN_DCX_DECODER 1
#else
#define LANTERN_DCX_DECODER 0
#endif

#ifndef LANTERN_DCX_MUTANT
#define LANTERN_DCX_MUTANT 0
#endif

namespace BbEngine::DcxInflate {
inline constexpr int kMutant = LANTERN_DCX_MUTANT;
namespace Sites {
constexpr std::size_t kInflate = 0x2067ac0;
constexpr const auto& kInflateEntry = HookEntries::kDcxInflateEntry;
constexpr std::size_t kInflateEnd = 0x20697c0;
constexpr const auto& kInflateEndEntry = HookEntries::kDcxInflateEndEntry;
constexpr std::size_t kReader = 0x26258a0;
constexpr const auto& kReaderEntry = HookEntries::kDcxReaderEntry;
constexpr std::size_t kReaderInflateCall = 0x262592f;
constexpr std::uint8_t kReaderInflateCallBytes[] = {0x4c, 0x89, 0xff, 0x44, 0x89, 0xf6, 0xe8, 0x86, 0x21, 0xa4, 0xff};
constexpr std::size_t kReaderVtable = 0x52b4ed0;
}
enum class Site : std::uint8_t { None, Inflate, InflateEnd, Reader };

inline bool Matches(const std::uint8_t* image, std::size_t size, std::size_t at, std::span<const std::uint8_t> bytes) noexcept {
    return image && at <= size && bytes.size() <= size - at && std::memcmp(image + at, bytes.data(), bytes.size()) == 0;
}

inline Site FirstDifferent(const std::uint8_t* image, std::size_t size) noexcept {
    using namespace Sites;
    if (!Matches(image, size, kInflate, kInflateEntry)) return Site::Inflate;
    if (!Matches(image, size, kInflateEnd, kInflateEndEntry)) return Site::InflateEnd;
    if (!Matches(image, size, kReader, kReaderEntry) || !Matches(image, size, kReaderInflateCall, kReaderInflateCallBytes))
        return Site::Reader;
    return Site::None;
}

namespace Stream {
constexpr std::size_t kNextIn = 0x00, kAvailIn = 0x08, kTotalIn = 0x10, kNextOut = 0x18, kAvailOut = 0x20,
                      kTotalOut = 0x28, kState = 0x38, kDataType = 0x58, kAdler = 0x60, kSize = 0x70;
}
namespace State {
constexpr std::size_t kMode = 0x00, kLast = 0x04, kWrap = 0x08, kHaveDict = 0x0c, kFlags = 0x10, kDmax = 0x14,
                      kCheck = 0x18, kTotal = 0x20, kHead = 0x28, kWbits = 0x30, kWsize = 0x34, kWhave = 0x38,
                      kWindow = 0x40, kHold = 0x48, kBits = 0x50;
constexpr std::uint32_t kHeadMode = 0x00, kDoneMode = 0x1a;
}
constexpr int kStreamEnd = 1;
constexpr int kBlockFlush = 5;
constexpr std::uint32_t kLastBlockDataType = 64;

enum class Outcome : std::uint8_t { Done, NotFresh, Flush, NoInput, Header, Window, Decoder, NoDecoder, kCount };

template <typename T> T Get(const std::uint8_t* base, std::size_t at) {
    T v;
    std::memcpy(&v, base + at, sizeof v);
    return v;
}
template <typename T> void Put(std::uint8_t* base, std::size_t at, T v) { std::memcpy(base + at, &v, sizeof v); }

struct Header {
    bool ok = false;
    bool window_fits = false;
    unsigned window_bits = 0;
};
inline Header ReadHeader(const std::uint8_t* in, std::uint32_t avail, std::uint32_t wbits) {
    Header h;
    if (avail < 2) return h;
    const unsigned cmf = in[0], flg = in[1];
    if ((cmf & 0x0f) != 8 || ((cmf << 8) | flg) % 31 != 0 || ((flg & 0x20) != 0 && kMutant != 1)) return h;
    h.ok = true;
    h.window_bits = (cmf >> 4) + 8;
    h.window_fits = h.window_bits <= wbits;
    return h;
}

#if LANTERN_DCX_DECODER
struct DecoderFree {
    void operator()(libdeflate_decompressor* d) const noexcept { libdeflate_free_decompressor(d); }
};
inline libdeflate_decompressor* ThreadDecoder() noexcept {
    thread_local std::unique_ptr<libdeflate_decompressor, DecoderFree> decoder{libdeflate_alloc_decompressor()};
    return decoder.get();
}
#endif

inline Outcome Whole(std::uint8_t* strm, int flush) noexcept {
    auto* state = reinterpret_cast<std::uint8_t*>(Get<std::uint64_t>(strm, Stream::kState));
    auto* in = reinterpret_cast<const std::uint8_t*>(Get<std::uint64_t>(strm, Stream::kNextIn));
    auto* out = reinterpret_cast<std::uint8_t*>(Get<std::uint64_t>(strm, Stream::kNextOut));
    const std::uint32_t avail_in = Get<std::uint32_t>(strm, Stream::kAvailIn);
    const std::uint32_t avail_out = Get<std::uint32_t>(strm, Stream::kAvailOut);
    if (!state || !out) return Outcome::NotFresh;
    if (flush < 0 || (flush >= kBlockFlush && kMutant != 2)) return Outcome::Flush;
    if (!in || avail_in == 0) return Outcome::NoInput;
    if (Get<std::uint32_t>(state, State::kMode) != State::kHeadMode || Get<std::int32_t>(state, State::kWrap) != 1 ||
        Get<std::uint32_t>(state, State::kBits) != 0 || Get<std::uint64_t>(state, State::kHold) != 0 ||
        Get<std::uint64_t>(state, State::kHead) != 0 || Get<std::uint64_t>(state, State::kWindow) != 0 ||
        Get<std::uint32_t>(state, State::kWsize) != 0 || Get<std::int32_t>(state, State::kHaveDict) != 0 ||
        Get<std::uint64_t>(strm, Stream::kTotalIn) != 0 || Get<std::uint64_t>(strm, Stream::kTotalOut) != 0)
        return Outcome::NotFresh;
    const Header header = ReadHeader(in, avail_in, Get<std::uint32_t>(state, State::kWbits));
    if (!header.ok) return Outcome::Header;
    if (!header.window_fits && kMutant != 3) return Outcome::Window;
#if LANTERN_DCX_DECODER
    libdeflate_decompressor* d = ThreadDecoder();
    if (!d) return Outcome::NoDecoder;
    std::size_t used_in = 0, made = 0;
    if (libdeflate_zlib_decompress_ex(d, in, avail_in, out, avail_out, &used_in, &made) != LIBDEFLATE_SUCCESS ||
        used_in < 6 || used_in > avail_in || made > avail_out)
        return Outcome::Decoder;
    const std::uint8_t* tail = in + used_in - 4;
    const std::uint64_t adler = (std::uint64_t(tail[0]) << 24) | (std::uint64_t(tail[1]) << 16) |
                                (std::uint64_t(tail[2]) << 8) | std::uint64_t(tail[3]);
    Put<std::uint64_t>(strm, Stream::kNextIn, reinterpret_cast<std::uint64_t>(in + used_in));
    Put<std::uint32_t>(strm, Stream::kAvailIn, avail_in - std::uint32_t(used_in));
    Put<std::uint64_t>(strm, Stream::kTotalIn, used_in - (kMutant == 4));
    Put<std::uint64_t>(strm, Stream::kNextOut, reinterpret_cast<std::uint64_t>(out + made));
    Put<std::uint32_t>(strm, Stream::kAvailOut, avail_out - std::uint32_t(made));
    Put<std::uint64_t>(strm, Stream::kTotalOut, made);
    Put<std::uint64_t>(strm, Stream::kAdler, adler ^ (kMutant == 7));
    Put<std::uint32_t>(strm, Stream::kDataType, kLastBlockDataType);
    Put<std::uint32_t>(state, State::kMode, State::kDoneMode + (kMutant == 5));
    Put<std::int32_t>(state, State::kLast, 1);
    Put<std::int32_t>(state, State::kFlags, 0);
    Put<std::uint32_t>(state, State::kDmax, 1u << header.window_bits);
    Put<std::uint64_t>(state, State::kCheck, adler);
    Put<std::uint64_t>(state, State::kTotal, Get<std::uint64_t>(state, State::kTotal) + made);
    Put<std::uint64_t>(state, State::kHold, 0);
    Put<std::uint32_t>(state, State::kBits, 0);
    return Outcome::Done;
#else
    return Outcome::NoDecoder;
#endif
}

namespace Reader {
constexpr std::size_t kVtable = 0x00, kStream = 0x10, kFlag = 0x81, kSource = 0x90, kChunk = 0x98, kChunkSize = 0xa0,
                      kSavedAvail = 0xa8;
constexpr std::size_t kSourceError = 0x18, kSourceRead = 0x20;
}

struct Ahead {
    std::uint8_t* data = nullptr;
    std::size_t size = 0;
    bool failed = false;
};

template <typename Ops> Ahead ReadAll(Ops& ops, std::uint64_t reader, std::size_t cap) {
    Ahead a;
    auto* r = reinterpret_cast<std::uint8_t*>(reader);
    const std::uint64_t source = Get<std::uint64_t>(r, Reader::kSource);
    auto* chunk = reinterpret_cast<const std::uint8_t*>(Get<std::uint64_t>(r, Reader::kChunk));
    const std::uint64_t chunk_size = Get<std::uint64_t>(r, Reader::kChunkSize);
    std::size_t room = 0;
    while (a.size < cap) {
        const std::int32_t got = ops.Read(source, reinterpret_cast<std::uint64_t>(chunk), chunk_size);
        if (kMutant != 6) ops.NoteError(reader, ops.Error(source));
        if (got < 0) {
            a.failed = true;
            break;
        }
        if (got == 0) break;
        if (std::uint64_t(got) > chunk_size || (kMutant == 8 && a.size > 0)) {
            a.failed = true;
            break;
        }
        if (a.size + std::size_t(got) > room) {
            std::size_t grown = room ? room * 2 : std::size_t(chunk_size) * 16;
            while (grown < a.size + std::size_t(got)) grown *= 2;
            auto* bigger = static_cast<std::uint8_t*>(ops.Grow(a.data, grown));
            if (!bigger) {
                a.failed = true;
                break;
            }
            a.data = bigger;
            room = grown;
        }
        std::memcpy(a.data + a.size, chunk, std::size_t(got));
        a.size += std::size_t(got);
    }
    return a;
}
}
