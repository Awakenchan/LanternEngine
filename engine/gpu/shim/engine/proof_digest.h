// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "proof_capture.h"

#include <cstddef>
#include <cstdint>
#include <span>

namespace BbEngine::ProofDigest {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
namespace PC = ProofCapture;

struct Image {
    u32 format = 0, width = 0, height = 0, base_level = 0, levels = 0;
    bool bound = false;
};

struct Draw {
    std::span<const u64> stage_hashes;
    u64 vs = 0, ps = 0;
    std::span<const u8> indices;
    bool indexed = false;
    bool indices_readable = false;
    u32 index_size = 0, count = 0, instances = 0;
    std::span<const u8> key;
    std::span<const Image> images;
    std::span<const u64> buffer_ranges;
};

enum Part : u32 { Pipeline = 1u << 0, Images = 1u << 1, Buffers = 1u << 2 };
inline constexpr u32 kParts = 3;
inline constexpr const char* kPartNames[kParts] = {"pipeline key", "images", "buffer ranges"};

inline u64 Bytes(std::span<const u8> bytes, u64 seed) {
    u64 h = PC::Mix(seed, bytes.size());
    std::size_t i = 0;
    for (; i + 8 <= bytes.size(); i += 8) {
        u64 v;
        std::memcpy(&v, bytes.data() + i, 8);
        h = PC::Mix(h, v);
    }
    u64 tail = 0;
    if (i < bytes.size()) std::memcpy(&tail, bytes.data() + i, bytes.size() - i);
    return PC::Mix(h, tail);
}

inline PC::DigestEvent Make(const Draw& d) {
    PC::DigestEvent e{};
    u64 identity = 0x5bd1e9955bd1e995ull;
    for (u64 h : d.stage_hashes) identity = PC::Mix(identity, h);
    identity = PC::Mix(identity, u64(d.count) << 32 | d.instances);
    if (d.indexed) {
        identity = PC::Mix(identity, u64(d.index_size) << 1 | (d.indices_readable ? 1u : 0u));
        if (d.indices_readable) identity = PC::Mix(identity, Bytes(d.indices, 0x1d));
    }
    e.identity = identity | 1;
    e.vs = d.vs;
    e.ps = d.ps;
    e.pipeline = Bytes(d.key, 0x9e37) | 1;
    u64 images = PC::Mix(0x1a, d.images.size());
    for (const Image& i : d.images) {
        if (!i.bound) {
            images = PC::Mix(images, 0);
            continue;
        }
        images = PC::Mix(images, u64(i.format) << 32 | i.width);
        images = PC::Mix(images, u64(i.height) << 32 | LANTERN_PROOF_CAPTURE_PICK(7, 0u, i.base_level) << 16 | i.levels);
    }
    e.images = images | 1;
    u64 buffers = PC::Mix(0xb0, d.buffer_ranges.size());
    for (u64 r : d.buffer_ranges) buffers = PC::Mix(buffers, r);
    e.buffers = buffers | 1;
    e.digest = PC::Mix(PC::Mix(PC::Mix(e.pipeline, e.images), e.buffers), e.identity) | 1;
    return e;
}

inline u32 PartsDiffering(const PC::DigestEvent& a, const PC::DigestEvent& b) {
    u32 parts = 0;
    if (a.pipeline != b.pipeline) parts |= Pipeline;
    if (a.images != b.images) parts |= Images;
    if (LANTERN_PROOF_CAPTURE_PICK(8, false, a.buffers != b.buffers)) parts |= Buffers;
    return parts;
}
}
