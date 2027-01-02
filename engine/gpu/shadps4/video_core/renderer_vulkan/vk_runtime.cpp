// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <boost/container/small_vector.hpp>
#include <cstdio>
#include <cstdlib>
#include "bbport_toggles.h"
#include "engine/image_bounds.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/image_copy_region.h"
#include "video_core/texture_cache/overlap_diagnostics.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "video_core/renderer_vulkan/vk_gpu_savings.h"
#include "video_core/renderer_vulkan/vk_scene_resolution.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/blit_helper.h"
#include "video_core/texture_cache/image.h"

#include <vulkan/vulkan_format_traits.hpp>

namespace Vulkan {

constexpr u64 kDepthCopyAlignment = 16;

static vk::ImageType ConvertImageType(AmdGpu::ImageType type) noexcept {
    switch (type) {
    case AmdGpu::ImageType::Color1D:
    case AmdGpu::ImageType::Color1DArray:
        return vk::ImageType::e1D;
    case AmdGpu::ImageType::Color2D:
    case AmdGpu::ImageType::Color2DMsaa:
    case AmdGpu::ImageType::Color2DArray:
        return vk::ImageType::e2D;
    case AmdGpu::ImageType::Color3D:
        return vk::ImageType::e3D;
    default:
        UNREACHABLE_MSG("Unexpected image type {}", u32(type));
    }
}

static CopyLayers SanitizeCopyLayers(const VideoCore::ImageInfo& src,
                                     const VideoCore::ImageInfo& dst, u32 src_mip, u32 dst_mip,
                                     u32 src_base = 0, u32 dst_base = 0,
                                     u32 requested = std::numeric_limits<u32>::max()) {
    if (src_mip >= src.resources.levels || dst_mip >= dst.resources.levels ||
        src_mip >= 32 || dst_mip >= 32) {
        return {};
    }
    const bool src_3d = ConvertImageType(src.type) == vk::ImageType::e3D;
    const bool dst_3d = ConvertImageType(dst.type) == vk::ImageType::e3D;
    const auto copy = PlanCopyLayers(src_3d, dst_3d, src.resources.layers, dst.resources.layers,
                                     std::max(src.size.depth >> src_mip, 1u),
                                     std::max(dst.size.depth >> dst_mip, 1u),
                                     src_base, dst_base, requested);
    if (VideoCore::ImageOverlapLogging()) {
        LOG_INFO(Render_Vulkan,
                 "Image copy: src={:#x} size={} format={} type={} {}x{}x{} mips={} layers={} "
                 "mip={} base={} dst={:#x} size={} format={} type={} {}x{}x{} mips={} layers={} "
                 "mip={} base={} requested={} copy layers={}/{} depth={} reason={}",
                 src.guest_address, src.guest_size, vk::to_string(src.pixel_format), u64(src.type),
                 src.size.width, src.size.height, src.size.depth, src.resources.levels,
                 src.resources.layers, src_mip, src_base, dst.guest_address, dst.guest_size,
                 vk::to_string(dst.pixel_format), u64(dst.type), dst.size.width, dst.size.height,
                 dst.size.depth, dst.resources.levels, dst.resources.layers, dst_mip, dst_base,
                 requested, copy.source, copy.destination, copy.depth,
                 !copy ? "empty/out-of-range subresource" :
                 (src_3d && src.resources.layers != 1) || (dst_3d && dst.resources.layers != 1)
                     ? "sanitized invalid 3D array layer count" : "subresource intersection");
    }
    return copy;
}

static vk::Extent3D CopyExtent(const VideoCore::ImageInfo& src, u32 src_mip,
                               const VideoCore::ImageInfo& dst, u32 dst_mip, u32 depth) {
    const u32 src_block = src.props.is_block ? 4 : 1;
    const u32 dst_block = dst.props.is_block ? 4 : 1;
    const auto dimension = [&](u32 source, u32 destination) {
        const u32 src_size = std::max(source >> src_mip, 1u);
        const u32 dst_size = std::max(destination >> dst_mip, 1u);
        // VkImageCopy extent is expressed in source texels, including block-texel copies.
        return std::min(src_size, ((dst_size + dst_block - 1) / dst_block) * src_block);
    };
    return {dimension(src.size.width, dst.size.width), dimension(src.size.height, dst.size.height),
            depth};
}

using BoundedCopies = boost::container::small_vector<vk::BufferImageCopy, 8>;

static BoundedCopies BoundCopies(const VideoCore::Image& image, std::span<const vk::BufferImageCopy> copies,
                                 BbEngine::ImageBounds::Site site) {
    namespace Bounds = BbEngine::ImageBounds;
    const auto& ci = image.backing->image.image_ci;
    BoundedCopies out;
    for (const auto& copy : copies) {
        const auto& sub = copy.imageSubresource;
        auto fitted = copy;
        bool keep = sub.mipLevel < ci.mipLevels;
        if (keep) {
            const Bounds::Extent extent =
                Bounds::MipExtent({ci.extent.width, ci.extent.height, ci.extent.depth}, sub.mipLevel);
            const Bounds::Box asked{copy.imageOffset.x,       copy.imageOffset.y,        copy.imageOffset.z,
                                    copy.imageExtent.width, copy.imageExtent.height, copy.imageExtent.depth};
            const Bounds::Box box = Bounds::ClampBox(asked, extent);
            const Bounds::Range layers = Bounds::ClampRange(sub.baseArrayLayer, sub.layerCount, ci.arrayLayers);
            keep = !Bounds::Empty(box) && box.x == asked.x && box.y == asked.y && box.z == asked.z &&
                   layers.base == sub.baseArrayLayer && layers.count > 0;
            if (keep) {
                fitted.imageExtent = vk::Extent3D{box.width, box.height, box.depth};
                fitted.imageSubresource.layerCount = layers.count;
                if (!fitted.bufferRowLength) {
                    fitted.bufferRowLength = copy.imageExtent.width;
                }
                if (!fitted.bufferImageHeight) {
                    fitted.bufferImageHeight = copy.imageExtent.height;
                }
                if (Bounds::Same(box, asked) && layers.count == sub.layerCount) {
                    out.push_back(copy);
                    continue;
                }
            }
        }
        if (Bounds::Get().ShouldReport(site)) {
            std::printf("Bounds: %s of image %ux%ux%u %s guest %#llx (%u levels %u layers) asked mip %u layers "
                        "%u+%u at %d,%d,%d size %ux%ux%u; %s\n",
                        Bounds::SiteName(site), ci.extent.width, ci.extent.height, ci.extent.depth,
                        vk::to_string(ci.format).c_str(), static_cast<unsigned long long>(image.info.guest_address),
                        ci.mipLevels, ci.arrayLayers, sub.mipLevel, sub.baseArrayLayer, sub.layerCount,
                        copy.imageOffset.x, copy.imageOffset.y, copy.imageOffset.z, copy.imageExtent.width,
                        copy.imageExtent.height, copy.imageExtent.depth,
                        keep ? "clamped to the image" : "dropped, nothing of it lies in the image");
            std::fflush(stdout);
        }
        if (keep) {
            out.push_back(fitted);
        }
    }
    return out;
}

template <typename Region>
static bool BoundRegion(const VideoCore::Image& src, const VideoCore::Image& dst, Region& region,
                        BbEngine::ImageBounds::Site site) {
    namespace Bounds = BbEngine::ImageBounds;
    const auto& sci = src.backing->image.image_ci;
    const auto& dci = dst.backing->image.image_ci;
    const auto real = [](const vk::ImageCreateInfo& ci, u32 mip) {
        Bounds::Extent e = Bounds::MipExtent({ci.extent.width, ci.extent.height, ci.extent.depth}, mip);
        if (ci.imageType != vk::ImageType::e3D) {
            e.depth = ~0u;
        }
        return e;
    };
    const auto& ss = region.srcSubresource;
    const auto& ds = region.dstSubresource;
    if (ss.mipLevel >= sci.mipLevels || ds.mipLevel >= dci.mipLevels) {
        if (Bounds::Get().ShouldReport(site)) {
            std::printf("Bounds: %s asked mip %u of %u-level %ux%u %s into mip %u of %u-level %ux%u %s; dropped\n",
                        Bounds::SiteName(site), ss.mipLevel, sci.mipLevels, sci.extent.width, sci.extent.height,
                        vk::to_string(sci.format).c_str(), ds.mipLevel, dci.mipLevels, dci.extent.width,
                        dci.extent.height, vk::to_string(dci.format).c_str());
            std::fflush(stdout);
        }
        return false;
    }
    const Bounds::Extent asked{region.extent.width, region.extent.height, region.extent.depth};
    const Bounds::Extent fitted = Bounds::ClampCopyExtent(
        asked, {region.srcOffset.x, region.srcOffset.y, region.srcOffset.z, 0, 0, 0}, real(sci, ss.mipLevel),
        {region.dstOffset.x, region.dstOffset.y, region.dstOffset.z, 0, 0, 0}, real(dci, ds.mipLevel),
        src.info.props.is_block == dst.info.props.is_block);
    const Bounds::Range src_layers = Bounds::ClampRange(ss.baseArrayLayer, ss.layerCount, sci.arrayLayers);
    const Bounds::Range dst_layers = Bounds::ClampRange(ds.baseArrayLayer, ds.layerCount, dci.arrayLayers);
    const bool layers_same = Bounds::Same(src_layers, {ss.baseArrayLayer, ss.layerCount}) &&
                             Bounds::Same(dst_layers, {ds.baseArrayLayer, ds.layerCount});
    if (Bounds::Same(asked, fitted) && layers_same) {
        return true;
    }
    const bool keep = fitted.width && fitted.height && fitted.depth && src_layers.count && dst_layers.count &&
                      src_layers.base == ss.baseArrayLayer && dst_layers.base == ds.baseArrayLayer;
    if (Bounds::Get().ShouldReport(site)) {
        std::printf("Bounds: %s from %ux%u %s (mip %u, layers %u+%u) into %ux%u %s (mip %u, layers %u+%u) asked "
                    "%ux%ux%u; %s %ux%ux%u\n",
                    Bounds::SiteName(site), sci.extent.width, sci.extent.height, vk::to_string(sci.format).c_str(),
                    ss.mipLevel, ss.baseArrayLayer, ss.layerCount, dci.extent.width, dci.extent.height,
                    vk::to_string(dci.format).c_str(), ds.mipLevel, ds.baseArrayLayer, ds.layerCount, asked.width,
                    asked.height, asked.depth, keep ? "clamped to" : "dropped, clamped to", fitted.width,
                    fitted.height, fitted.depth);
        std::fflush(stdout);
    }
    if (!keep) {
        return false;
    }
    region.extent = vk::Extent3D{fitted.width, fitted.height, fitted.depth};
    region.srcSubresource.layerCount = src_layers.count;
    region.dstSubresource.layerCount = dst_layers.count;
    return true;
}

static u64 BufferImageCopySize(const vk::BufferImageCopy& copy, const vk::Format pixel_format) {
    const u32 row_length = copy.bufferRowLength ? copy.bufferRowLength : copy.imageExtent.width;
    const u32 height = copy.bufferImageHeight ? copy.bufferImageHeight : copy.imageExtent.height;

    const auto block = vk::blockExtent(pixel_format);
    const u32 block_size = vk::blockSize(pixel_format);
    const u64 row_pitch = ((u64(row_length) + block[0] - 1) / block[0]) * block_size;
    const u64 slice_pitch = ((u64(height) + block[1] - 1) / block[1]) * row_pitch;

    const u32 width_in_blocks = (copy.imageExtent.width + block[0] - 1) / block[0];
    const u32 height_in_blocks = (copy.imageExtent.height + block[1] - 1) / block[1];
    const u64 num_slices = u64(copy.imageExtent.depth) * copy.imageSubresource.layerCount;

    return (num_slices - 1) * slice_pitch + (height_in_blocks - 1) * row_pitch +
           width_in_blocks * block_size;
}

Runtime::Runtime(const Instance& instance_, Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_}, staging_pool{instance_, scheduler_} {
    blit_helper = std::make_unique<VideoCore::BlitHelper>(instance, scheduler);

    memory_barrier.dstStageMask = vk::PipelineStageFlagBits2::eAllCommands;
    memory_barrier.dstAccessMask =
        vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
}

void Runtime::TickFrame() {
    staging_pool.TickFrame();
    if (BbStats::enabled) {
        GpuSavings::Report();
    }
}

void Runtime::CopyBuffer(const VideoCore::Buffer* src, const VideoCore::Buffer* dst,
                         std::span<const vk::BufferCopy> copies) {
    scheduler.EndRendering();

    // bbport: many regions (HLE copy shaders) are tracked as one bounding range per buffer:
    // conservative for barriers, and two tree lookups instead of two per region.
    const bool bounded = copies.size() > 4;
    u64 src_min = ~0ULL, src_max = 0, dst_min = ~0ULL, dst_max = 0;
    if (bounded) {
        for (const auto& copy : copies) {
            src_min = std::min<u64>(src_min, copy.srcOffset);
            src_max = std::max<u64>(src_max, copy.srcOffset + copy.size);
            dst_min = std::min<u64>(dst_min, copy.dstOffset);
            dst_max = std::max<u64>(dst_max, copy.dstOffset + copy.size);
        }
    }

    bool needs_flush{};
    if (bounded) {
        needs_flush = IsBufferAccessed(src, src_min, src_max - src_min) ||
                      IsBufferAccessed(dst, dst_min, dst_max - dst_min, true);
    } else {
        for (const auto& copy : copies) {
            needs_flush |= IsBufferAccessed(src, copy.srcOffset, copy.size);
            needs_flush |= IsBufferAccessed(dst, copy.dstOffset, copy.size, true);
        }
    }
    if (needs_flush) {
        FlushBarriers();
    }

    scheduler.Record([src_handle = src->Handle(), dst_handle = dst->Handle(),
                      regions = scheduler.RecordData(copies)](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyBuffer(src_handle, dst_handle, regions.size(), regions.data());
    });

    if (bounded) {
        AccessBuffer(src, src_min, src_max - src_min, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferRead);
        AccessBuffer(dst, dst_min, dst_max - dst_min, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferWrite);
        return;
    }
    for (const auto& copy : copies) {
        AccessBuffer(src, copy.srcOffset, copy.size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferRead);
        AccessBuffer(dst, copy.dstOffset, copy.size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferWrite);
    }
}

void Runtime::FillBuffer(const VideoCore::Buffer* dst, u64 offset, u64 size, u32 value) {
    scheduler.EndRendering();

    if (IsBufferAccessed(dst, offset, size, true)) {
        FlushBarriers();
    }

    scheduler.Record([handle = dst->Handle(), offset, size, value](vk::CommandBuffer cmdbuf) {
        cmdbuf.fillBuffer(handle, offset, size, value);
    });

    AccessBuffer(dst, offset, size, vk::PipelineStageFlagBits2::eClear,
                 vk::AccessFlagBits2::eTransferWrite);
}

void Runtime::CopyFromGuestChunk(vk::Buffer src, const VideoCore::Buffer* dst,
                                 std::span<const vk::BufferCopy> copies) {
    if (copies.empty()) {
        return;
    }
    scheduler.EndRendering();
    bool needs_flush = false;
    for (const auto& copy : copies) {
        needs_flush |= IsBufferAccessed(dst, copy.dstOffset, copy.size, true);
    }
    if (needs_flush) {
        FlushBarriers();
    }
    scheduler.Record([src, dst_handle = dst->Handle(),
                      regions = scheduler.RecordData(copies)](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyBuffer(src, dst_handle, regions.size(), regions.data());
    });
    for (const auto& copy : copies) {
        AccessBuffer(dst, copy.dstOffset, copy.size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferWrite);
    }
}

void Runtime::UpdateBuffer(const VideoCore::Buffer* dst, u64 offset, std::span<const u8> data) {
    if (data.empty()) {
        return;
    }
    scheduler.EndRendering();
    if (IsBufferAccessed(dst, offset, data.size(), true)) {
        FlushBarriers();
    }
    constexpr std::size_t Piece = 32 * 1024; // vkCmdUpdateBuffer takes 64 KiB at most
    for (std::size_t at = 0; at < data.size(); at += Piece) {
        const auto piece = data.subspan(at, std::min(Piece, data.size() - at));
        scheduler.Record([handle = dst->Handle(), to = offset + at,
                          bytes = scheduler.RecordData(piece)](vk::CommandBuffer cmdbuf) {
            cmdbuf.updateBuffer(handle, to, bytes.size_bytes(), bytes.data());
        });
    }
    AccessBuffer(dst, offset, data.size(), vk::PipelineStageFlagBits2::eCopy,
                 vk::AccessFlagBits2::eTransferWrite);
}

void Runtime::InlineData(VideoCore::Buffer* dst, u64 offset, u32 value) {
    scheduler.EndRendering();

    if (IsBufferAccessed(dst, offset, sizeof(value), true)) {
        FlushBarriers();
    }

    scheduler.Record([handle = dst->Handle(), offset, value](vk::CommandBuffer cmdbuf) {
        cmdbuf.updateBuffer(handle, offset, sizeof(value), &value);
    });

    AccessBuffer(dst, offset, sizeof(value), vk::PipelineStageFlagBits2::eCopy,
                 vk::AccessFlagBits2::eTransferWrite);
}

bool Runtime::Transit(VideoCore::Image* image, vk::ImageLayout dst_layout,
                      vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access,
                      std::optional<VideoCore::SubresourceRange> subres_range) {
    BeforeImageAccess();
    if (scene_targets) scene_targets->NativeAccess(*image, dst_access);
    constexpr vk::AccessFlags2 ImageWrites =
        vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eShaderStorageWrite |
        vk::AccessFlagBits2::eTransferWrite | vk::AccessFlagBits2::eColorAttachmentWrite |
        vk::AccessFlagBits2::eDepthStencilAttachmentWrite | vk::AccessFlagBits2::eMemoryWrite |
        vk::AccessFlagBits2::eHostWrite;
    if (dst_access & ImageWrites) {
        ++image->write_seq;
    }
    const size_t prev_num_barriers = static_cast<size_t>(image_barriers.size());
    image->GetBarriers(image_barriers, dst_layout, dst_access, dst_stage, subres_range);
    return image_barriers.size() != prev_num_barriers;
}

Runtime::TransferMark::TransferMark(Runtime& runtime, const char* what,
                                    const VideoCore::Image& image) {
    profiler = GpuProfiler::Get();
    if (!profiler || !profiler->Records(&runtime.scheduler)) {
        profiler = nullptr;
        return;
    }
    resume = profiler->Current();
    const auto& info = image.info;
    const u64 key = (u64(reinterpret_cast<uintptr_t>(what)) << 20) ^
                    (u64(info.pixel_format) << 40) ^ (u64(info.size.width) << 16) ^
                    info.size.height ^ 0x7A5Full;
    profiler->Mark(key, [&] {
        return fmt::format("{} {} {}x{}", what, vk::to_string(info.pixel_format),
                           info.size.width, info.size.height);
    });
}

Runtime::TransferMark::~TransferMark() {
    if (profiler && resume) {
        profiler->Resume(resume);
    }
}

void Runtime::UploadImage(VideoCore::Image* dst, const VideoCore::Buffer* src,
                          std::span<const vk::BufferImageCopy> upload_copies) {
    SetBackingSamples(dst, dst->info.num_samples, false);
    const auto bounded = BoundCopies(*dst, upload_copies, BbEngine::ImageBounds::Site::Upload);
    const bool asked = !upload_copies.empty();
    upload_copies = bounded;
    if (asked && upload_copies.empty()) {
        dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
        return;
    }
    scheduler.EndRendering();
    const TransferMark mark{*this, "image upload", *dst};

    bool needs_flush =
        Transit(dst, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferWrite);
    for (const auto& copy : upload_copies) {
        const auto copy_size = BufferImageCopySize(copy, dst->info.pixel_format);
        needs_flush |= IsBufferAccessed(src, copy.bufferOffset, copy_size);
    }
    if (needs_flush) {
        FlushBarriers();
    }

    scheduler.Record([src_handle = src->Handle(), image = dst->GetImage(),
                      regions = scheduler.RecordData(upload_copies)](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyBufferToImage(src_handle, image, vk::ImageLayout::eTransferDstOptimal,
                                 regions.size(), regions.data());
    });

    for (const auto& copy : upload_copies) {
        const auto copy_size = BufferImageCopySize(copy, dst->info.pixel_format);
        AccessBuffer(src, copy.bufferOffset, copy_size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferRead);
    }

    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::DownloadImage(VideoCore::Image* src, const VideoCore::Buffer* dst,
                            std::span<const vk::BufferImageCopy> download_copies) {
    SetBackingSamples(src, src->info.num_samples);
    const auto bounded = BoundCopies(*src, download_copies, BbEngine::ImageBounds::Site::Download);
    const bool asked = !download_copies.empty();
    download_copies = bounded;
    if (asked && download_copies.empty()) {
        return;
    }
    scheduler.EndRendering();
    const TransferMark mark{*this, "image download", *src};

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    for (const auto& copy : download_copies) {
        const auto copy_size = BufferImageCopySize(copy, src->info.pixel_format);
        needs_flush |= IsBufferAccessed(dst, copy.bufferOffset, copy_size, true);
    }
    if (needs_flush) {
        FlushBarriers();
    }

    scheduler.Record([image = src->GetImage(), buffer = dst->Handle(),
                      regions = scheduler.RecordData(download_copies)](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImageToBuffer(image, vk::ImageLayout::eTransferSrcOptimal, buffer,
                                 regions.size(), regions.data());
    });

    for (const auto& copy : download_copies) {
        const auto copy_size = BufferImageCopySize(copy, src->info.pixel_format);
        AccessBuffer(dst, copy.bufferOffset, copy_size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferWrite);
    }
}

void Runtime::CopyImage(VideoCore::Image* src, VideoCore::Image* dst) {
    const u32 num_mips = std::min(src->info.resources.levels, dst->info.resources.levels);

    // Format mismatch warning (safe but useful)
    if (src->info.pixel_format != dst->info.pixel_format) {
        LOG_DEBUG(Render_Vulkan,
                  "Copy between different formats: src={}, dst={}. "
                  "Result may be undefined.",
                  vk::to_string(src->info.pixel_format), vk::to_string(dst->info.pixel_format));
    }

    // Match sample count before copying
    SetBackingSamples(dst, dst->info.num_samples, false);
    SetBackingSamples(src, src->info.num_samples);

    boost::container::small_vector<vk::ImageCopy, 8> regions;

    const vk::ImageAspectFlags src_aspect = src->aspect_mask & ~vk::ImageAspectFlagBits::eStencil;
    const vk::ImageAspectFlags dst_aspect = dst->aspect_mask & ~vk::ImageAspectFlagBits::eStencil;

    for (u32 mip = 0; mip < num_mips; ++mip) {
        const auto copy = SanitizeCopyLayers(src->info, dst->info, mip, mip);
        if (!copy) {
            continue;
        }
        vk::ImageCopy region{
            .srcSubresource{.aspectMask = src_aspect, .mipLevel = mip, .baseArrayLayer = 0,
                            .layerCount = copy.source},
            .dstSubresource{.aspectMask = dst_aspect, .mipLevel = mip, .baseArrayLayer = 0,
                            .layerCount = copy.destination},
            .extent = CopyExtent(src->info, mip, dst->info, mip, copy.depth),
        };
        if (BoundRegion(*src, *dst, region, BbEngine::ImageBounds::Site::ImageCopy)) {
            regions.push_back(region);
        }
    }
    if (regions.empty()) {
        return;
    }

    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                      regions](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                         vk::ImageLayout::eTransferDstOptimal, regions);
    });

    dst->flags |= (src->flags & VideoCore::ImageFlagBits::GpuModified);
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::CopyImageWithBuffer(VideoCore::Image* src, VideoCore::Image* dst) {
    const u32 num_mips = std::min(src->info.resources.levels, dst->info.resources.levels);
    SetBackingSamples(dst, dst->info.num_samples, false);
    SetBackingSamples(src, src->info.num_samples);

    boost::container::small_vector<std::pair<vk::BufferImageCopy, vk::BufferImageCopy>, 8> regions;
    u64 copy_size = 0;
    for (u32 mip = 0; mip < num_mips; ++mip) {
        const auto layers = SanitizeCopyLayers(src->info, dst->info, mip, mip);
        if (!layers) {
            continue;
        }
        vk::BufferImageCopy download{
            .bufferOffset = 0,
            .imageSubresource{
                .aspectMask = src->aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = mip,
                .baseArrayLayer = 0,
                .layerCount = layers.source,
            },
            .imageExtent = CopyExtent(src->info, mip, dst->info, mip,
                                     src->info.props.is_volume ? layers.depth : 1u),
        };
        auto upload = download;
        upload.imageSubresource.aspectMask = dst->aspect_mask & ~vk::ImageAspectFlagBits::eStencil;
        upload.imageSubresource.layerCount = layers.destination;
        upload.imageExtent.depth = dst->info.props.is_volume ? layers.depth : 1u;
        const auto down_fit = BoundCopies(*src, {&download, 1}, BbEngine::ImageBounds::Site::Download);
        const auto up_fit = BoundCopies(*dst, {&upload, 1}, BbEngine::ImageBounds::Site::Upload);
        if (down_fit.empty() || up_fit.empty()) {
            continue;
        }
        if (down_fit[0].imageExtent != download.imageExtent || up_fit[0].imageExtent != upload.imageExtent) {
            const u32 row = download.bufferRowLength ? download.bufferRowLength : download.imageExtent.width;
            const u32 rows = download.bufferImageHeight ? download.bufferImageHeight : download.imageExtent.height;
            download = down_fit[0];
            upload = up_fit[0];
            download.bufferRowLength = upload.bufferRowLength = row;
            download.bufferImageHeight = upload.bufferImageHeight = rows;
            download.imageExtent.width = upload.imageExtent.width =
                std::min(download.imageExtent.width, upload.imageExtent.width);
            download.imageExtent.height = upload.imageExtent.height =
                std::min(download.imageExtent.height, upload.imageExtent.height);
        }
        copy_size = std::max<u64>(copy_size, BufferImageCopySize(download, src->info.pixel_format));
        regions.emplace_back(download, upload);
    }
    if (regions.empty()) {
        return;
    }
    const auto staging =
        staging_pool.Request(copy_size, VideoCore::MemoryType::DeviceLocal, kDepthCopyAlignment);
    const VideoCore::Buffer* buffer = staging.buffer;
    const u64 offset = staging.offset;
    for (auto& [download, upload] : regions) {
        download.bufferOffset = offset;
        upload.bufferOffset = offset;
    }

    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    needs_flush |= IsBufferAccessed(buffer, offset, copy_size);
    if (needs_flush) {
        FlushBarriers();
    }

    scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                      handle = buffer->Handle(), regions](vk::CommandBuffer cmdbuf) {
        for (const auto& [download, upload] : regions) {
            cmdbuf.copyImageToBuffer(src_image, vk::ImageLayout::eTransferSrcOptimal, handle, download);
            const vk::MemoryBarrier2 written{
                .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
                .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
            };
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &written});
            cmdbuf.copyBufferToImage(handle, dst_image, vk::ImageLayout::eTransferDstOptimal, upload);
            // Reuse the staging range for the next mip only after the previous upload read it.
            const vk::MemoryBarrier2 consumed{
                .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
                .srcAccessMask = vk::AccessFlagBits2::eTransferRead,
                .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
            };
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &consumed});
        }
    });

    dst->flags |= (src->flags & VideoCore::ImageFlagBits::GpuModified);
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::CopyMip(VideoCore::Image* src, VideoCore::Image* dst, u32 mip, u32 slice) {
    const auto copy = SanitizeCopyLayers(src->info, dst->info, 0, mip, 0, slice);
    if (!copy || mip >= dst->info.mips_layout.size()) {
        return;
    }
    const auto dst_dim = dst->info.props.is_block ? 2 : 0;
    const auto mip_block_w = std::max(dst->info.size.width >> (mip + dst_dim), 1u);
    const auto mip_block_h = std::max(dst->info.size.height >> (mip + dst_dim), 1u);
    const auto mip_block_p = std::max(dst->info.mips_layout[mip].pitch >> dst_dim, 1u);

    const auto src_dim = src->info.props.is_block ? 2 : 0;
    ASSERT(mip_block_w == std::max(src->info.size.width >> src_dim, 1u));
    ASSERT(mip_block_h == std::max(src->info.size.height >> src_dim, 1u));
    ASSERT(mip_block_p == std::max(src->info.mips_layout[0].pitch >> src_dim, 1u));

    vk::ImageCopy image_copy{
        .srcSubresource{
            .aspectMask = src->aspect_mask,
            .mipLevel = 0,
            .baseArrayLayer = 0,
            .layerCount = copy.source,
        },
        .dstSubresource{
            .aspectMask = src->aspect_mask,
            .mipLevel = mip,
            .baseArrayLayer = slice,
            .layerCount = copy.destination,
        },
        .extent = CopyExtent(src->info, 0, dst->info, mip, copy.depth),
    };
    if (!BoundRegion(*src, *dst, image_copy, BbEngine::ImageBounds::Site::ImageCopy)) {
        return;
    }

    SetBackingSamples(dst, dst->info.num_samples);
    SetBackingSamples(src, src->info.num_samples);

    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                      image_copy](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                         vk::ImageLayout::eTransferDstOptimal, image_copy);
    });

    dst->flags |= (src->flags & VideoCore::ImageFlagBits::GpuModified);
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::CopyColorAndDepth(VideoCore::Image* src, VideoCore::Image* dst) {
    if (src->info.num_samples == 1 && dst->info.num_samples == 1) {
        if (instance.IsMaintenance8Supported() ||
            src->info.props.is_depth == dst->info.props.is_depth) {
            CopyImage(src, dst);
        } else {
            CopyImageWithBuffer(src, dst);
        }
    } else if (src->info.num_samples == 1 && dst->info.num_samples > 1 &&
               dst->info.props.is_depth) {
        // Perform a rendering pass to transfer the channels of source as samples in dest.
        bool needs_flush =
            Transit(src, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead);
        needs_flush |= Transit(dst, vk::ImageLayout::eDepthStencilAttachmentOptimal,
                               vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                   vk::PipelineStageFlagBits2::eLateFragmentTests,
                               vk::AccessFlagBits2::eDepthStencilAttachmentWrite);
        if (needs_flush) {
            FlushBarriers();
        }

        blit_helper->ReinterpretColorAsMsDepth(
            dst->info.size.width, dst->info.size.height, dst->info.num_samples,
            src->info.pixel_format, dst->info.pixel_format, src->GetImage(), dst->GetImage());
    } else {
        LOG_WARNING(Render_Vulkan, "Unimplemented depth overlap copy");
    }
}

void Runtime::CopyDepthStencil(VideoCore::Image* src, VideoCore::Image* dst,
                               const VideoCore::SubresourceRange& sub_range) {
    const auto layers = SanitizeCopyLayers(src->info, dst->info, 0, 0, sub_range.base.layer,
                                           sub_range.base.layer, sub_range.extent.layers);
    if (!layers) {
        return;
    }
    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    const auto aspect_mask = src->aspect_mask & dst->aspect_mask;

    vk::ImageCopy region = {
        .srcSubresource{
            .aspectMask = aspect_mask,
            .mipLevel = 0,
            .baseArrayLayer = sub_range.base.layer,
            .layerCount = layers.source,
        },
        .srcOffset = {0, 0, 0},
        .dstSubresource{
            .aspectMask = aspect_mask,
            .mipLevel = 0,
            .baseArrayLayer = sub_range.base.layer,
            .layerCount = layers.destination,
        },
        .dstOffset = {0, 0, 0},
        .extent = CopyExtent(src->info, 0, dst->info, 0, layers.depth),
    };
    if (!BoundRegion(*src, *dst, region, BbEngine::ImageBounds::Site::ImageCopy)) {
        return;
    }

    scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                      region](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                         vk::ImageLayout::eTransferDstOptimal, region);
    });

    dst->flags |= VideoCore::ImageFlagBits::GpuModified;
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::ResolveImage(VideoCore::Image* src, VideoCore::Image* dst,
                           const VideoCore::SubresourceRange& src_range,
                           const VideoCore::SubresourceRange& dst_range) {
    SetBackingSamples(dst, 1, false);
    scheduler.EndRendering();

    const bool needs_resolve = src->backing->num_samples != 1;
    const auto dst_stage =
        needs_resolve ? vk::PipelineStageFlagBits2::eResolve : vk::PipelineStageFlagBits2::eCopy;

    bool needs_flush = Transit(src, vk::ImageLayout::eTransferSrcOptimal, dst_stage,
                               vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal, dst_stage,
                           vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    const auto copy = SanitizeCopyLayers(src->info, dst->info, src_range.base.level,
                                         dst_range.base.level, src_range.base.layer,
                                         dst_range.base.layer,
                                         std::min(src_range.extent.layers, dst_range.extent.layers));
    if (!copy) {
        return;
    }
    if (!needs_resolve) {
        vk::ImageCopy region = {
            .srcSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = src_range.base.level,
                .baseArrayLayer = src_range.base.layer,
                .layerCount = copy.source,
            },
            .srcOffset = {0, 0, 0},
            .dstSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = dst_range.base.level,
                .baseArrayLayer = dst_range.base.layer,
                .layerCount = copy.destination,
            },
            .dstOffset = {0, 0, 0},
            .extent = CopyExtent(src->info, src_range.base.level, dst->info, dst_range.base.level,
                                 copy.depth),
        };
        if (!BoundRegion(*src, *dst, region, BbEngine::ImageBounds::Site::Resolve)) {
            return;
        }
        scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                          region](vk::CommandBuffer cmdbuf) {
            cmdbuf.copyImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                             vk::ImageLayout::eTransferDstOptimal, region);
        });
    } else {
        vk::ImageResolve region = {
            .srcSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = src_range.base.level,
                .baseArrayLayer = src_range.base.layer,
                .layerCount = copy.source,
            },
            .srcOffset = {0, 0, 0},
            .dstSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = dst_range.base.level,
                .baseArrayLayer = dst_range.base.layer,
                .layerCount = copy.destination,
            },
            .dstOffset = {0, 0, 0},
            .extent = CopyExtent(src->info, src_range.base.level, dst->info, dst_range.base.level,
                                 copy.depth),
        };
        if (!BoundRegion(*src, *dst, region, BbEngine::ImageBounds::Site::Resolve)) {
            return;
        }
        scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                          region](vk::CommandBuffer cmdbuf) {
            cmdbuf.resolveImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                                vk::ImageLayout::eTransferDstOptimal, region);
        });
    }

    dst->flags |= VideoCore::ImageFlagBits::GpuModified;
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::ClearImage(VideoCore::Image* dst, const VideoCore::SubresourceRange& range,
                         const vk::ClearValue& clear_value) {
    scheduler.EndRendering();

    const bool needs_flush =
        Transit(dst, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eClear,
                vk::AccessFlagBits2::eTransferWrite, range);
    if (needs_flush) {
        FlushBarriers();
    }

    const vk::ImageSubresourceRange vk_range = {
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = range.base.level,
        .levelCount = range.extent.levels,
        .baseArrayLayer = range.base.layer,
        .layerCount = range.extent.layers,
    };
    scheduler.Record([image = dst->GetImage(), color = clear_value.color,
                      vk_range](vk::CommandBuffer cmdbuf) {
        cmdbuf.clearColorImage(image, vk::ImageLayout::eTransferDstOptimal, color, vk_range);
    });

    dst->flags |= VideoCore::ImageFlagBits::GpuModified;
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::SetBackingSamples(VideoCore::Image* image, u32 num_samples, bool copy_backing) {
    BeforeImageAccess();
    auto& backing = image->backing;
    auto& backing_images = image->backing_images;
    const auto& info = image->info;
    if (!backing || backing->num_samples == num_samples) {
        return;
    }
    ASSERT_MSG(!image->info.props.is_depth, "Swapping samples is only valid for color images");
    VideoCore::Image::BackingImage* new_backing;
    auto it = std::ranges::find(backing_images, num_samples,
                                &VideoCore::Image::BackingImage::num_samples);
    if (it == backing_images.end()) {
        auto new_image_ci = backing->image.image_ci;
        new_image_ci.samples = LiverpoolToVK::NumSamples(num_samples, image->supported_samples);

        new_backing = &backing_images.emplace_back();
        new_backing->num_samples = num_samples;
        new_backing->image = VideoCore::UniqueImage{instance.GetDevice(), instance.GetAllocator()};
        new_backing->image.Create(new_image_ci);

        Vulkan::SetObjectName(instance.GetDevice(), new_backing->image.image,
                              "Image {}x{}x{} {} {} {:#x}:{:#x} L:{} M:{} S:{} (backing)",
                              info.size.width, info.size.height, info.size.depth,
                              AmdGpu::NameOf(info.tile_mode), vk::to_string(info.pixel_format),
                              info.guest_address, info.guest_size, info.resources.layers,
                              info.resources.levels, num_samples);
    } else {
        new_backing = std::addressof(*it);
    }

    if (copy_backing) {
        scheduler.EndRendering();
        ASSERT(image->info.resources.levels == 1 && image->info.resources.layers == 1);

        // Transition current backing to shader read layout
        Transit(image, vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead);

        // Transition dest backing to color attachment layout, not caring of previous contents
        constexpr auto dst_stage = vk::PipelineStageFlagBits2::eColorAttachmentOutput;
        constexpr auto dst_access =
            vk::AccessFlagBits2::eColorAttachmentRead | vk::AccessFlagBits2::eColorAttachmentWrite;
        constexpr auto dst_layout = vk::ImageLayout::eColorAttachmentOptimal;
        image_barriers.push_back(vk::ImageMemoryBarrier2{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_access,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = dst_layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = new_backing->image,
            .subresourceRange{
                .aspectMask = image->aspect_mask,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = image->info.resources.layers,
            },
        });
        FlushBarriers();

        // Copy between ms and non ms backing images
        blit_helper->CopyBetweenMsImages(
            info.size.width, info.size.height, new_backing->num_samples, info.pixel_format,
            backing->num_samples > 1, backing->image, new_backing->image);

        // Update current layout in tracker to new backings layout
        new_backing->state.layout = dst_layout;
        new_backing->state.access_mask = dst_access;
        new_backing->state.pl_stage = dst_stage;
    }

    BbEngine::GxTextureViews::Moved(image->view_entry);
    backing = new_backing;
    ++image->write_seq; // other contents from here on (BB_IMAGE_TILE_MEMO)
}

bool Runtime::IsBufferAccessed(const VideoCore::Buffer* handle, u64 offset, u64 size,
                               bool check_read_access) {
    if (aliased) {
        return true;
    }
    const AddressRange range = {
        .resource = reinterpret_cast<u64>(handle),
        .range_start = offset,
        .range_end = offset + size - 1,
    };
    bool has_access = barrier_tracker.FindRange(range, Access::Write);
    if (check_read_access && !has_access) {
        has_access |= barrier_tracker.FindRange(range, Access::Read);
    }
    return has_access;
}

u64 Runtime::WatchBufferWrites(const VideoCore::Buffer* handle, u64 offset, u64 size) {
    const u64 token = next_watch_token++;
    auto& watch = buffer_watches[token % buffer_watches.size()];
    if (!watch.written) {
        --live_watches;
    }
    watch = {reinterpret_cast<u64>(handle), offset, offset + size, token, false};
    ++live_watches;
    return token;
}

bool Runtime::BufferUnwritten(u64 token) const {
    const auto& watch = buffer_watches[token % buffer_watches.size()];
    return token != 0 && watch.token == token && !watch.written;
}

void Runtime::NoteAliasedAccess(const VideoCore::Buffer* handle, u64 offset, u64 size) {
    aliased = AliasedAccess{reinterpret_cast<u64>(handle), offset, offset + size};
    for (auto& watch : buffer_watches) {
        if (!watch.written) {
            watch.written = true;
            --live_watches;
        }
    }
}

void Runtime::AccessBuffer(const VideoCore::Buffer* handle, u64 offset, u64 size,
                           vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access) {
    AddressRange range = {
        .resource = reinterpret_cast<u64>(handle),
        .range_start = offset,
        .range_end = offset + size - 1,
    };

    constexpr static vk::AccessFlags2 READ_MASK =
        vk::AccessFlagBits2::eIndexRead | vk::AccessFlagBits2::eVertexAttributeRead |
        vk::AccessFlagBits2::eUniformRead | vk::AccessFlagBits2::eShaderRead |
        vk::AccessFlagBits2::eColorAttachmentRead |
        vk::AccessFlagBits2::eDepthStencilAttachmentRead | vk::AccessFlagBits2::eTransferRead |
        vk::AccessFlagBits2::eMemoryRead;

    constexpr static vk::AccessFlags2 WRITE_MASK =
        vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eColorAttachmentWrite |
        vk::AccessFlagBits2::eDepthStencilAttachmentWrite | vk::AccessFlagBits2::eTransferWrite |
        vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eTransformFeedbackWriteEXT;

    // bbport: reads are tracked at 4 KiB granularity. Constant data comes from ring allocations
    // at a new offset every draw; rounded, they land in ranges already present and the
    // insert returns early instead of growing the tree until the next barrier flush.
    // Wider read ranges only add barriers, never drop one.
    if (!(src_access & WRITE_MASK) && !BbToggle::Disabled(BbToggle::CoarseReadTracking)) {
        range.range_start &= ~u64{0xFFF};
        range.range_end |= 0xFFF;
    }
    const auto insert = [&](Access access) {
        if (BbToggle::Disabled(BbToggle::AccessMemo)) {
            barrier_tracker.InsertRange(range, access);
            return;
        }
        u64 hash = range.resource ^ range.range_start * 0x9E3779B97F4A7C15ull ^
                   range.range_end << 13 ^ u64(access) << 61;
        hash = (hash ^ hash >> 31) * 0xFF51AFD7ED558CCDull;
        auto& memo = access_memo[(hash ^ hash >> 29) % access_memo.size()];
        if (memo.epoch == access_epoch && memo.resource == range.resource &&
            memo.start == range.range_start && memo.end == range.range_end &&
            memo.access == u32(access)) {
            return;
        }
        barrier_tracker.InsertRange(range, access);
        memo = {range.resource, range.range_start, range.range_end, access_epoch, u32(access)};
    };
    if (aliased && !aliased->recorded && range.resource == aliased->resource &&
        offset < aliased->end && aliased->start < offset + size) {
        aliased->recorded = true;
    }
    if (src_access & WRITE_MASK) {
        insert(Access::Write);
        if (live_watches != 0) {
            for (auto& watch : buffer_watches) {
                if (!watch.written && watch.resource == range.resource &&
                    offset < watch.end && watch.start < offset + size) {
                    watch.written = true;
                    --live_watches;
                }
            }
        }
    }
    if (src_access & READ_MASK) {
        insert(Access::Read);
    }

    memory_barrier.srcStageMask |= src_stage;
    memory_barrier.srcAccessMask |= src_access & WRITE_MASK;
}

void Runtime::FlushBarriers() {
    BeforeImageAccess();
    // bbport BB_CHUNK_BUFFERS: an aliased access is done with once this barrier follows it (or
    // after a few barriers without it: a binding taken for residency only is never accessed).
    if (aliased && (aliased->recorded || ++aliased->flushes > 4)) {
        aliased.reset();
    }
    vk::DependencyInfo dep_info{};

    if (memory_barrier.srcStageMask) {
        dep_info.pMemoryBarriers = &memory_barrier;
        dep_info.memoryBarrierCount = 1U;
    }
    if (!image_barriers.empty()) {
        dep_info.pImageMemoryBarriers = image_barriers.data();
        dep_info.imageMemoryBarrierCount = static_cast<u32>(image_barriers.size());
    }

    if (!dep_info.memoryBarrierCount && !dep_info.imageMemoryBarrierCount) {
        return;
    }

    scheduler.EndRendering();

    // Repeated area transitions exposed a crash inside the NVIDIA driver while an image
    // pipelineBarrier2 was being emitted by the deferred VkRecorder thread. Upstream shadPS4
    // records this barrier synchronously. Keep the optimized path by default, but Detailed Logs
    // can force only image barriers onto the caller thread to isolate/avoid that lifetime/race
    // without disabling threaded recording for every Vulkan command.
    static const bool direct_image_barriers = [] {
        const char* value = std::getenv("BB_DIRECT_IMAGE_BARRIERS");
        return value && value[0] == '1';
    }();

    if (direct_image_barriers && dep_info.imageMemoryBarrierCount != 0) {
        scheduler.CommandBuffer().pipelineBarrier2(dep_info);
    } else {
        scheduler.Record([memory = memory_barrier, has_memory = dep_info.memoryBarrierCount != 0,
                          images = scheduler.RecordData(std::span<const vk::ImageMemoryBarrier2>(
                              image_barriers.data(), image_barriers.size()))](vk::CommandBuffer cmdbuf) {
            const vk::DependencyInfo info = {
                .memoryBarrierCount = has_memory ? 1U : 0U,
                .pMemoryBarriers = has_memory ? &memory : nullptr,
                .imageMemoryBarrierCount = static_cast<u32>(images.size()),
                .pImageMemoryBarriers = images.data(),
            };
            cmdbuf.pipelineBarrier2(info);
        });
    }

    memory_barrier.srcStageMask = vk::PipelineStageFlagBits2::eNone;
    memory_barrier.srcAccessMask = vk::AccessFlagBits2::eNone;

    image_barriers.clear();
    barrier_tracker.Clear();
    ++access_epoch;
}

} // namespace Vulkan
