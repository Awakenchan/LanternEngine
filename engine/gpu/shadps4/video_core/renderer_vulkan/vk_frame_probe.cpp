// SPDX-License-Identifier: GPL-3.0-or-later

#include "video_core/renderer_vulkan/vk_frame_probe.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>

#include <fmt/format.h>

#include "lantern_switches.h"
#include "video_core/host_shaders/frame_probe_comp.h"
#include "video_core/renderer_vulkan/vk_effect_pass.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {
namespace {

namespace R = FrameProbeRules;

struct Push {
    u32 base;
    u32 width;
    u32 height;
    u32 stride;
    u32 frame_tag;
    u32 big_bits;
};

constexpr vk::DeviceSize BufferBytes = vk::DeviceSize(R::Sets) * 48 * R::Words * sizeof(u32);

bool Probeable(vk::Format format, bool& hdr) {
    switch (format) {
    case vk::Format::eR16G16B16A16Sfloat:
    case vk::Format::eB10G11R11UfloatPack32:
    case vk::Format::eR32G32B32A32Sfloat:
    case vk::Format::eR16G16Sfloat:
    case vk::Format::eR16Sfloat:
    case vk::Format::eR32Sfloat:
    case vk::Format::eR32G32Sfloat:
        hdr = true;
        return true;
    case vk::Format::eR8G8B8A8Unorm:
    case vk::Format::eR8G8B8A8Srgb:
    case vk::Format::eB8G8R8A8Unorm:
    case vk::Format::eB8G8R8A8Srgb:
    case vk::Format::eA2B10G10R10UnormPack32:
    case vk::Format::eA2R10G10B10UnormPack32:
        hdr = false;
        return true;
    default:
        return false;
    }
}

const char* Channel(int c) {
    return c == 0 ? "red" : c == 1 ? "green" : "blue";
}

}

FrameProbe::FrameProbe(const Instance& instance_, Scheduler& scheduler_,
                       VideoCore::TextureCache& texture_cache_, Runtime& runtime_)
    : instance{instance_}, scheduler{scheduler_}, texture_cache{texture_cache_}, runtime{runtime_} {
    on = Lantern::Switches::Get().frame_stats && Lantern::Switches::Get().frame_probe;
}

FrameProbe::~FrameProbe() {
    const auto device = instance.GetDevice();
    for (const auto& entry : views) {
        if (entry.view) {
            device.destroyImageView(entry.view);
        }
    }
}

bool FrameProbe::Ready() {
    if (!on || failed) {
        return false;
    }
    if (!tried) {
        tried = true;
        failed = !EffectPass::Create(instance, set_layout, layout, pipeline,
                                     {vk::DescriptorType::eSampledImage, vk::DescriptorType::eStorageBuffer},
                                     sizeof(Push), FRAME_PROBE_COMP, "Frame probe");
        if (!failed) {
            buffer = std::make_unique<VideoCore::Buffer>(instance, 0, BufferBytes,
                                                         VideoCore::MemoryType::HostCached, "Frame probe");
            failed = buffer->mapped_data.empty();
        }
        std::printf("Frame probe (BB_FRAME_STATS): %s\n",
                    failed ? "off, the pass or its read-back buffer could not be made"
                           : "on, NaN, infinity, past 60000 and tint a channel in the scene before the upscaler, "
                             "its output, every target the post-processing draws and the display frame");
    }
    return !failed;
}

void FrameProbe::Begin(vk::CommandBuffer cmdbuf) {
    if (begun) {
        return;
    }
    begun = true;
    if (frame >= R::Lag) {
        Report();
    }
    const u32 set = R::SetOf(frame);
    probed[set].clear();
    const vk::MemoryBarrier2 before{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eMemoryRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    cmdbuf.fillBuffer(buffer->Handle(), vk::DeviceSize(set) * Slots * R::Words * sizeof(u32),
                      vk::DeviceSize(Slots) * R::Words * sizeof(u32), 0u);
    const vk::MemoryBarrier2 after{
        .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
}

void FrameProbe::ProbeView(vk::CommandBuffer cmdbuf, vk::ImageView view, u32 width, u32 height, bool hdr,
                           const std::string& name, const std::string& detail) {
    if (!Ready() || !view || width == 0 || height == 0) {
        return;
    }
    Begin(cmdbuf);
    const u32 set = R::SetOf(frame);
    auto& list = probed[set];
    if (list.size() >= Slots) {
        return;
    }
    const u32 slot = u32(list.size());
    const u32 stride = R::Stride(width, height);
    list.push_back({name, hdr, R::Samples(width, height, stride), detail});
    const Push push{
        .base = (set * Slots + slot) * R::Words,
        .width = width,
        .height = height,
        .stride = stride,
        .frame_tag = u32(frame + 1),
        .big_bits = std::bit_cast<u32>(R::Big),
    };
    const vk::MemoryBarrier2 before{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    const vk::DescriptorImageInfo image_info{.imageView = view, .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorBufferInfo buffer_info{buffer->Handle(), 0, BufferBytes};
    const std::array writes{
        vk::WriteDescriptorSet{.dstBinding = 0,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eSampledImage,
                               .pImageInfo = &image_info},
        vk::WriteDescriptorSet{.dstBinding = 1,
                               .descriptorCount = 1,
                               .descriptorType = vk::DescriptorType::eStorageBuffer,
                               .pBufferInfo = &buffer_info},
    };
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline);
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *layout, 0, writes);
    cmdbuf.pushConstants(*layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
    const u32 sw = (width + stride - 1) / stride, sh = (height + stride - 1) / stride;
    cmdbuf.dispatch((sw + 15) / 16, (sh + 15) / 16, 1);
    const vk::MemoryBarrier2 after{
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands | vk::PipelineStageFlagBits2::eHost,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eHostRead,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
}

void FrameProbe::NoteTarget(VideoCore::ImageId id, u64 vs, u64 ps) {
    if (!on || failed || !id) {
        return;
    }
    for (auto& target : targets) {
        if (target.id == id) {
            ++target.draws;
            return;
        }
    }
    if (targets.size() < Slots - 4) {
        targets.push_back({id, vs, ps, 1});
    }
}

void FrameProbe::NoteTextures(VideoCore::ImageId id, std::string textures) {
    for (auto& target : targets) {
        if (target.id == id && target.textures.empty()) {
            target.textures = std::move(textures);
            return;
        }
    }
}

vk::ImageView FrameProbe::ViewOf(const VideoCore::Image& image) {
    const vk::Image handle = image.GetImage();
    ViewEntry* oldest = &views[0];
    for (auto& entry : views) {
        if (entry.view && entry.image == handle && entry.uid == image.image_uid &&
            entry.format == image.info.pixel_format) {
            entry.last_use = ++view_uses;
            return entry.view;
        }
        if (entry.last_use < oldest->last_use) {
            oldest = &entry;
        }
    }
    const auto device = instance.GetDevice();
    if (oldest->view) {
        scheduler.DeferOperation([device, view = oldest->view] { device.destroyImageView(view); });
    }
    const auto made = device.createImageView({
        .image = handle,
        .viewType = vk::ImageViewType::e2D,
        .format = image.info.pixel_format,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    });
    if (made.result != vk::Result::eSuccess) {
        *oldest = {};
        return {};
    }
    *oldest = {.image = handle, .uid = image.image_uid, .format = image.info.pixel_format, .view = made.value,
               .last_use = ++view_uses};
    return oldest->view;
}

void FrameProbe::ProbeImage(const Target& target, const std::string& name) {
    auto& image = texture_cache.GetImage(target.id);
    bool hdr = false;
    if (!(image.usage_flags & vk::ImageUsageFlagBits::eSampled) ||
        image.aspect_mask != vk::ImageAspectFlagBits::eColor || !Probeable(image.info.pixel_format, hdr)) {
        return;
    }
    const vk::ImageView view = ViewOf(image);
    if (!view) {
        return;
    }
    scheduler.EndRendering();
    runtime.Transit(&image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eComputeShader,
                    vk::AccessFlagBits2::eShaderRead);
    runtime.FlushBarriers();
    char label[160];
    std::snprintf(label, sizeof(label), "%s %ux%u %s", name.c_str(), image.info.size.width,
                  image.info.size.height, vk::to_string(image.info.pixel_format).c_str());
    const std::string detail =
        fmt::format("image {:#x}+{:#x} uid {} tile {}, first drawn by vs {:016x} ps {:016x}, {} draws; memory shared "
                    "with:{}; that draw sampled:{}",
                    image.info.guest_address, image.info.guest_size, image.image_uid, u32(image.info.tile_mode),
                    target.vs, target.ps, target.draws,
                    texture_cache.DescribeImagesIn(image.info.guest_address, image.info.guest_size),
                    target.textures.empty() ? std::string(" nothing noted") : target.textures);
    ProbeView(scheduler.CommandBuffer(), view, image.info.size.width, image.info.size.height, hdr, label, detail);
}

void FrameProbe::EndFrame(VideoCore::ImageId display) {
    if (!Ready()) {
        targets.clear();
        return;
    }
    for (std::size_t i = 0; i < targets.size(); ++i) {
        char name[32];
        std::snprintf(name, sizeof(name), "post target %zu", i + 1);
        ProbeImage(targets[i], name);
    }
    if (display) {
        ProbeImage({display, 0, 0, 0, {}}, "display buffer (last frame)");
    }
    targets.clear();
    if (begun) {
        ++frame;
    }
    begun = false;
}

void FrameProbe::Report() {
    const u64 seen = frame - R::Lag;
    const u32 set = R::SetOf(seen);
    const auto& list = probed[set];
    if (list.empty()) {
        return;
    }
    buffer->Invalidate(0, BufferBytes);
    std::vector<u32> words(std::size_t(Slots) * R::Words);
    std::memcpy(words.data(), buffer->mapped_data.data() + std::size_t(set) * Slots * R::Words * sizeof(u32),
                words.size() * sizeof(u32));
    bool any_bad = false;
    std::string table;
    for (std::size_t slot = 0; slot < list.size(); ++slot) {
        const u32* w = words.data() + slot * R::Words;
        if (!R::Landed(w[15], seen)) {
            continue;
        }
        const auto stats = R::Read(w, list[slot].samples);
        const u32 bad = R::Judge(stats, list[slot].hdr);
        char row[400];
        std::snprintf(row, sizeof(row),
                      "\n  %s: R nan %u inf %u big %u max %g mean %u; G nan %u inf %u big %u max %g mean %u; "
                      "B nan %u inf %u big %u max %g mean %u",
                      list[slot].name.c_str(), stats.nan[0], stats.inf[0], stats.big[0], R::Max(stats, 0),
                      R::Mean255(stats, 0), stats.nan[1], stats.inf[1], stats.big[1], R::Max(stats, 1),
                      R::Mean255(stats, 1), stats.nan[2], stats.inf[2], stats.big[2], R::Max(stats, 2),
                      R::Mean255(stats, 2));
        table += row;
        if (bad != 0 && !list[slot].detail.empty()) {
            table += " [" + list[slot].detail + "]";
        }
        const u32 before = state[list[slot].name];
        if (bad != before) {
            for (int c = 0; c < 3; ++c) {
                const u32 mask = (R::BadNonFinite | R::BadBig | R::BadTint) << c;
                if ((bad & mask) != (before & mask)) {
                    std::printf("Frame probe: frame %llu, %s: %s %s%s%s%s (%s)\n", static_cast<unsigned long long>(seen),
                                list[slot].name.c_str(), Channel(c), (bad & mask) ? "goes bad:" : "clears",
                                (bad & (R::BadNonFinite << c)) ? " NaN or infinite" : "",
                                (bad & (R::BadBig << c)) ? " past 60000" : "",
                                (bad & (R::BadTint << c)) ? " tinted over the other channels" : "",
                                list[slot].detail.c_str());
                }
            }
            state[list[slot].name] = bad;
        }
        any_bad |= bad != 0;
    }
    u32& run = episode["any"];
    if (any_bad) {
        if (R::Detail(run)) {
            std::printf("Frame probe: frame %llu (%u frames into a bad stretch):%s\n",
                        static_cast<unsigned long long>(seen), run, table.c_str());
        }
        ++run;
    } else if (run) {
        std::printf("Frame probe: frame %llu, every probed stage clean again after %u frames:%s\n",
                    static_cast<unsigned long long>(seen), run, table.c_str());
        run = 0;
    }
    if (++report_frames >= 300) {
        report_frames = 0;
        std::printf("Frame probe: frame %llu, %zu stages probed:%s\n", static_cast<unsigned long long>(seen),
                    list.size(), table.c_str());
    }
}

}
