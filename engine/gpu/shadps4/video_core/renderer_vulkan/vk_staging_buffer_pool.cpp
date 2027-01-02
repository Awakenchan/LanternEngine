// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "bbport_toggles.h"
#include "engine/loading.h"
#include "engine/vram_staging.h"
#include "engine/free_trace.h"
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "common/alignment.h"
#include "common/assert.h"
#include "common/types.h"
#include "core/devtools/widget/gpu_memory.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_vram_owners.h"

namespace Vulkan {

using VideoCore::MemoryType;

namespace {

// bbport: staging memory is populated (allocated and cleared) by the kernel on first CPU access,
// ~2 ms per 16 MiB block. Streaming bursts a few seconds apart re-created the blocks trimmed
// in between and copies into them ran at 0.3 GB/s (stutter). Blocks now live 30 s idle, the
// upload ring keeps BB_STAGING_KEEP_MB (512) and is populated at startup.
constexpr u64 RING_IDLE_FRAMES = 3000;
constexpr u64 LARGE_IDLE_FRAMES = 3000;
constexpr u64 PREWARM_BLOCKS = 8;
constexpr u64 LARGE_MIN_GRANULARITY = 64_KB;
constexpr u64 BLOCK_SIZE = 16_MB;
constexpr u64 kVramKeepBlocks = 2;

template <class T, class... Args>
std::unique_ptr<T> MakeStaging(Args&&... args) {
    const BbEngine::VramOwners::Scope owner{BbEngine::VramOwners::Owner::Staging};
    return std::make_unique<T>(std::forward<Args>(args)...);
}

void TraceStaging(BbEngine::FreeTrace::Path path, BbEngine::FreeTrace::Kind kind, const VideoCore::Buffer& buffer,
                  u64 tick) {
    if (!BbEngine::FreeTrace::On()) {
        return;
    }
    BbEngine::FreeTrace::Note(path, kind, BbStats::frame_number.load(std::memory_order_relaxed), 0, buffer.SizeBytes(),
                              0, u64(reinterpret_cast<std::uintptr_t>(static_cast<VkBuffer>(buffer.Handle()))), tick);
}

u64 RoundAllocationSize(u64 size) {
    const u64 step = std::max(std::bit_floor(size) / 4, LARGE_MIN_GRANULARITY);
    return Common::AlignUp(size, step);
}

} // Anonymous namespace

StagingBufferPool::StagingBufferPool(const Instance& instance_, Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_} {
    const char* env = std::getenv("BB_STAGING_KEEP_MB");
    keep_blocks = (env ? std::strtoull(env, nullptr, 10) : 512) * 1_MB / BLOCK_SIZE;
    Ring& ring = rings[u32(MemoryType::HostUncached)];
    for (u64 i = 0; i < PREWARM_BLOCKS; ++i) {
        auto& block = ring.blocks.emplace_back(Block{
            .buffer = MakeStaging<VideoCore::StreamBuffer>(
                instance, scheduler, MemoryType::HostUncached, BLOCK_SIZE),
            .last_used_frame = frame,
        });
        if (!block.buffer->mapped_data.empty()) {
            std::memset(block.buffer->mapped_data.data(), 0, block.buffer->mapped_data.size());
        }
    }
}

StagingBufferPool::~StagingBufferPool() = default;

StagingBufferRef StagingBufferPool::Request(u64 size, MemoryType type, u64 alignment,
                                            bool deferred) {
    Ring& ring = rings[u32(type)];
    if (type == MemoryType::DeviceLocal) {
        vram_frame_bytes += size;
    }
    if (deferred || size > BLOCK_SIZE) {
        return RequestLarge(size, type, deferred);
    }
    return RequestFromRing(ring, size, alignment, type);
}

StagingBufferRef StagingBufferPool::RequestFromRing(Ring& ring, u64 size, u64 alignment,
                                                    MemoryType type) {
    Block* best{};
    u64 best_offset{};
    for (size_t i = 0; i < ring.blocks.size(); ++i) {
        const size_t index = (ring.current + i) % ring.blocks.size();
        Block* block = &ring.blocks[index];
        if (const auto offset = block->buffer->Reserve(size, alignment, false)) {
            ring.current = index;
            best = block;
            best_offset = *offset;
            break;
        }
    }

    if (!best) {
        best = &ring.blocks.emplace_back(Block{
            .buffer =
                MakeStaging<VideoCore::StreamBuffer>(instance, scheduler, type, BLOCK_SIZE),
            .last_used_frame = frame,
        });
        ring.current = ring.blocks.size() - 1;
        best_offset = *best->buffer->Reserve(size, alignment, false);
    }

    auto& buffer = *best->buffer;
    best->last_used_frame = frame;

    StagingBufferRef ref{
        .buffer = &buffer,
        .offset = best_offset,
        .size = size,
        .type = type,
    };
    if (!buffer.mapped_data.empty()) {
        ref.mapped = buffer.mapped_data.data() + best_offset;
    }
    return ref;
}

StagingBufferRef StagingBufferPool::RequestLarge(u64 size, MemoryType type, bool deferred) {
    auto& cache = large_caches[u32(type)];
    const u64 max_size = std::max(size + size / 4, RoundAllocationSize(size));

    LargeBuffer* best{};
    for (LargeBuffer& entry : cache) {
        const u64 entry_size = entry.buffer->SizeBytes();
        if (entry.held || entry_size < size || entry_size > max_size ||
            !scheduler.IsFree(entry.tick)) {
            continue;
        }
        if (!best || entry_size < best->buffer->SizeBytes()) {
            best = &entry;
        }
    }

    if (!best) {
        best = &cache.emplace_back(LargeBuffer{
            .buffer = MakeStaging<VideoCore::Buffer>(instance, 0, RoundAllocationSize(size),
                                                          type, "StagingBufferPool:Dedicated"),
            .tick = 0,
            .last_used_frame = frame,
            .held = false,
        });
    }

    best->tick = scheduler.CurrentTick();
    best->last_used_frame = frame;
    best->held = deferred;

    VideoCore::Buffer& buffer = *best->buffer;
    StagingBufferRef ref{
        .buffer = &buffer,
        .offset = 0,
        .size = size,
        .type = type,
    };
    if (!buffer.mapped_data.empty()) {
        ref.mapped = buffer.mapped_data.data();
    }
    return ref;
}

void StagingBufferPool::FreeDeferred(const StagingBufferRef& ref) {
    auto& cache = large_caches[u32(ref.type)];
    const auto it = std::ranges::find_if(
        cache, [&](const LargeBuffer& entry) { return entry.buffer.get() == ref.buffer; });
    ASSERT_MSG(it != cache.end() && it->held, "FreeDeferred on an allocation that is not held");
    it->held = false;
    it->tick = scheduler.CurrentTick();
    it->last_used_frame = frame;
}

void StagingBufferPool::TickFrame() {
    if (BbEngine::Loading::Unpaced()) {
        PublishStats();
        return;
    }
    ++frame;
    static const bool low_vram =
        BbEngine::VramStaging::QuickTrim(std::getenv("BB_LOW_VRAM_STAGING"), instance.IsLowVramAmd());
    static const u64 vram_idle_frames = [] {
        const char* env = std::getenv("BB_STAGING_VRAM_IDLE_FRAMES");
        return env && env[0] ? std::strtoull(env, nullptr, 10) : u64{300};
    }();
    static const bool keep_cap = BbEngine::VramStaging::Enabled(std::getenv("LANTERN_STAGING_VRAM_KEEP"));
    const u32 device_local = u32(VideoCore::MemoryType::DeviceLocal);
    for (u32 i = 0; i < NUM_TYPES; ++i) {
        const bool vram = low_vram && i == device_local;
        TrimRing(rings[i], vram ? kVramKeepBlocks : keep_blocks, vram ? vram_idle_frames : RING_IDLE_FRAMES);
        if (BbEngine::VramStaging::IdleTrim(keep_cap, i == device_local)) {
            TrimLarge(large_caches[i], vram ? vram_idle_frames : LARGE_IDLE_FRAMES);
        }
    }
    if (keep_cap) {
        TrimVramOverKeep();
    }
    ReportVram();
    PublishStats();
}

void StagingBufferPool::ReportVram() {
    vram_frame_peak = std::max(vram_frame_peak, vram_frame_bytes);
    vram_window_bytes += vram_frame_bytes;
    ++vram_window_frames;
    vram_frame_bytes = 0;
    const u32 now = BbStats::coarse_second.load(std::memory_order_relaxed);
    if (vram_report_second == 0) {
        vram_report_second = now;
        return;
    }
    if (now - vram_report_second < 60) {
        return;
    }
    vram_report_second = now;
    const u32 device_local = u32(MemoryType::DeviceLocal);
    u64 ring_bytes = 0, large_bytes = 0, held = 0, largest = 0;
    for (const Block& block : rings[device_local].blocks) {
        ring_bytes += block.buffer->SizeBytes();
    }
    for (const LargeBuffer& entry : large_caches[device_local]) {
        large_bytes += entry.buffer->SizeBytes();
        largest = std::max<u64>(largest, entry.buffer->SizeBytes());
        held += entry.held ? 1 : 0;
    }
    std::printf("Staging in VRAM, last minute: ring %llu blocks (%llu MiB), %llu large buffers (%llu MiB, largest %llu, "
                "%llu held); requested at most %llu MiB in a frame, %.1f MiB a frame on average (depth copies and "
                "detiling); given back past the keep %llu MiB so far\n",
                (unsigned long long)rings[device_local].blocks.size(), (unsigned long long)(ring_bytes >> 20),
                (unsigned long long)large_caches[device_local].size(), (unsigned long long)(large_bytes >> 20),
                (unsigned long long)(largest >> 20), (unsigned long long)held,
                (unsigned long long)(vram_frame_peak >> 20),
                double(vram_window_bytes) / double(std::max<u64>(vram_window_frames, 1)) / double(1 << 20),
                (unsigned long long)(vram_given_back >> 20));
    vram_frame_peak = 0;
    vram_window_bytes = 0;
    vram_window_frames = 0;
}

void StagingBufferPool::TrimRing(Ring& ring, u64 keep, u64 idle_frames) {
    auto& blocks = ring.blocks;
    for (size_t i = blocks.size(); i-- > 0;) {
        const Block& block = blocks[i];
        if (blocks.size() <= keep || frame - block.last_used_frame < idle_frames ||
            !scheduler.IsFree(block.buffer->LastTick())) {
            continue;
        }
        TraceStaging(BbEngine::FreeTrace::Path::StagingRing, BbEngine::FreeTrace::Kind::Trim, *block.buffer,
                     block.buffer->LastTick());
        blocks.erase(blocks.begin() + i);
        if (i < ring.current) {
            --ring.current;
        } else if (i == ring.current) {
            ring.current = 0;
        }
    }
    if (ring.current >= blocks.size()) {
        ring.current = 0;
    }
}

void StagingBufferPool::TrimVramOverKeep() {
    namespace Staging = BbEngine::VramStaging;
    if (vram_keep == 0) {
#ifdef _WIN32
        constexpr bool windows = true;
#else
        constexpr bool windows = false;
#endif
        vram_returns = Staging::Returns(instance.IsIntegrated(), windows, instance.GetDeviceMemoryBudgetNow(),
                                        instance.GetVendorID() == 0x10de);
        vram_keep = Staging::Keep(vram_returns, instance.IsIntegrated() && windows);
        std::printf("Staging: LANTERN_STAGING_VRAM_KEEP=1: %s %llu MiB\n",
                    vram_returns ? "VRAM staging unused for 60 frames goes back, one buffer every 2 s once 30 s have "
                                   "passed since a load (bbhost's upload staging return), down to"
                                 : "VRAM staging unused for 60 frames is kept (bbhost: no return here, the driver's "
                                   "free would stall a frame), the rest goes, up to",
                    (unsigned long long)(vram_keep >> 20));
    }
    const u32 now = BbStats::coarse_second.load(std::memory_order_relaxed);
    const bool loading = BbEngine::Loading::ScreenUp();
    if (loading) {
        last_loading_second = now;
    }
    if (!Staging::GiveNow(vram_returns, Staging::Settled(now, last_loading_second, loading), now,
                          last_given_second)) {
        return;
    }
    auto& cache = large_caches[u32(MemoryType::DeviceLocal)];
    std::vector<Staging::Entry> entries;
    entries.reserve(cache.size());
    for (const LargeBuffer& entry : cache) {
        entries.push_back({entry.buffer->SizeBytes(), entry.last_used_frame, entry.held, scheduler.IsFree(entry.tick)});
    }
    auto gone = Staging::OverKeep(entries, vram_keep, frame);
    if (gone.empty()) {
        return;
    }
    if (vram_returns) {
        const auto oldest = std::min_element(gone.begin(), gone.end(), [&](std::size_t x, std::size_t y) {
            return entries[x].last_used_frame < entries[y].last_used_frame;
        });
        gone = {*oldest};
        last_given_second = now;
    }
    for (std::size_t k = gone.size(); k-- > 0;) {
        vram_given_back += cache[gone[k]].buffer->SizeBytes();
        TraceStaging(BbEngine::FreeTrace::Path::StagingLarge, BbEngine::FreeTrace::Kind::Free, *cache[gone[k]].buffer,
                     cache[gone[k]].tick);
        cache.erase(cache.begin() + gone[k]);
    }
}

void StagingBufferPool::TrimLarge(std::vector<LargeBuffer>& cache, u64 idle_frames) {
    std::erase_if(cache, [this, idle_frames](const LargeBuffer& entry) {
        const bool gone = !entry.held && frame - entry.last_used_frame >= idle_frames && scheduler.IsFree(entry.tick);
        if (gone) {
            TraceStaging(BbEngine::FreeTrace::Path::StagingLarge, BbEngine::FreeTrace::Kind::Free, *entry.buffer,
                         entry.tick);
        }
        return gone;
    });
}

u64 StagingBufferPool::PoolBytes(u32 type) const {
    u64 bytes = 0;
    for (const Block& block : rings[type].blocks) {
        bytes += block.buffer->SizeBytes();
    }
    for (const LargeBuffer& entry : large_caches[type]) {
        bytes += entry.buffer->SizeBytes();
    }
    return bytes;
}

void StagingBufferPool::PublishStats() const {
    BbStats::staging_vram_bytes.store(PoolBytes(u32(VideoCore::MemoryType::DeviceLocal)),
                                      std::memory_order_relaxed);
    using namespace Core::Devtools::Widget;
    if (!GpuMemoryViewer::IsEnabled()) {
        return;
    }
    static constexpr std::array<const char*, NUM_TYPES> names = {"DeviceLocal", "HostUncached",
                                                                 "HostCached"};
    GpuMemoryGroup group{.name = "Staging"};
    for (size_t i = 0; i < NUM_TYPES; ++i) {
        const u64 bytes = PoolBytes(u32(i));
        if (bytes != 0) {
            group.rows.push_back({.name = names[i], .bytes = bytes});
        }
    }
    GpuMemoryViewer::Publish(std::move(group));
}

} // namespace Vulkan
