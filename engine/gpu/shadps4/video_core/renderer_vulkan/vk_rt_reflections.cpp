// SPDX-License-Identifier: GPL-3.0-or-later

#include "video_core/renderer_vulkan/vk_rt_reflections.h"

#include <algorithm>
#include <cstdio>

#include "bbport_settings.h"
#include "lantern_switches.h"
#include "video_core/host_shaders/rt_reflect_resolve_comp.h"
#include "video_core/host_shaders/rt_reflect_trace_comp.h"
#include "video_core/renderer_vulkan/path_light_rules.h"
#include "video_core/renderer_vulkan/rt_reflect_rules.h"
#include "video_core/renderer_vulkan/vk_camera_motion.h"
#include "video_core/renderer_vulkan/vk_effect_pass.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/vk_rt_shadow.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scene_resolution.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {
namespace {
namespace R = RtReflect;

constexpr vk::ImageSubresourceRange ColorRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
constexpr auto AllCommands = vk::PipelineStageFlagBits2::eAllCommands;
constexpr auto Compute = vk::PipelineStageFlagBits2::eComputeShader;
constexpr auto Format = vk::Format::eR16G16B16A16Sfloat;
constexpr auto GBufferFormat = vk::Format::eR8G8B8A8Unorm;
constexpr u64 ProfileKey = 20;
constexpr u32 SkipReportFrames = 300;
constexpr u32 ImagesOwned = 3;
constexpr u32 BytesPerTexel = 8;
constexpr std::array<float, 4> SunColor{PathLight::SunColour[0], PathLight::SunColour[1], PathLight::SunColour[2],
                                        R::SkyScale};

void MemoryBarrier(vk::CommandBuffer cmdbuf, vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access,
                   vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access) {
    const vk::MemoryBarrier2 barrier{.srcStageMask = src_stage,
                                     .srcAccessMask = src_access,
                                     .dstStageMask = dst_stage,
                                     .dstAccessMask = dst_access};
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
}

vk::ImageMemoryBarrier2 ToGeneral(vk::Image image) {
    return {
        .srcStageMask = AllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eNone,
        .dstStageMask = Compute,
        .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite | vk::AccessFlagBits2::eShaderRead,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eGeneral,
        .image = image,
        .subresourceRange = ColorRange,
    };
}

vk::WriteDescriptorSet ImageWrite(u32 binding, vk::DescriptorType type, const vk::DescriptorImageInfo* info) {
    return {.dstBinding = binding, .descriptorCount = 1, .descriptorType = type, .pImageInfo = info};
}

vk::WriteDescriptorSet BufferWrite(u32 binding, const vk::DescriptorBufferInfo* info) {
    return {.dstBinding = binding,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eUniformBuffer,
            .pBufferInfo = info};
}

const char* FormatName(vk::Format format) {
    switch (format) {
    case vk::Format::eR8G8B8A8Unorm: return "RGBA8";
    case vk::Format::eR8G8B8A8Srgb: return "RGBA8 sRGB";
    case vk::Format::eB8G8R8A8Unorm: return "BGRA8";
    case vk::Format::eR16G16B16A16Sfloat: return "RGBA16F";
    case vk::Format::eB10G11R11UfloatPack32: return "R11G11B10F";
    case vk::Format::eA2B10G10R10UnormPack32: return "A2B10G10R10";
    case vk::Format::eR32Sfloat: return "R32F";
    case vk::Format::eD32Sfloat: return "D32";
    case vk::Format::eD32SfloatS8Uint: return "D32S8";
    case vk::Format::eR16G16Sfloat: return "RG16F";
    case vk::Format::eR8Unorm: return "R8";
    default: return "other";
    }
}
}

RtReflections::RtReflections(const Instance& instance_, Scheduler& scheduler_,
                             VideoCore::TextureCache& texture_cache_, Runtime& runtime_,
                             SceneTargets& scene_targets_, CameraMotion& camera_motion_, RtShadow& rt_shadow_)
    : instance{instance_}, scheduler{scheduler_}, texture_cache{texture_cache_}, runtime{runtime_},
      scene_targets{scene_targets_}, camera_motion{camera_motion_}, rt_shadow{rt_shadow_} {
    water_log = Lantern::Switches::Get().rt_reflections_log != 0;
}

RtReflections::~RtReflections() {
    const auto device = instance.GetDevice();
    for (const auto& entry : view_cache) {
        if (entry.view) {
            device.destroyImageView(entry.view);
        }
    }
}

bool RtReflections::Wanted() const {
    return R::Wanted(rt_shadow.Wanted(), BbSettings::Get().rt_reflections.load(std::memory_order_relaxed));
}

void RtReflections::ReportStart() {
    const auto& s = BbSettings::Get();
    const bool ray_effect = BbSettings::RayScene(s.startup_effects);
    if (!ray_effect) {
        return;
    }
    if (!s.rt_reflections.load(std::memory_order_relaxed)) {
        std::printf("Ray traced reflections: off (LANTERN_RT_REFLECTIONS=0)\n");
    } else if (!s.reflection_pass_at_start.load(std::memory_order_relaxed)) {
        std::printf("Ray traced reflections: inactive this run - the game's reflection pass was not enabled at start "
                    "(see the Engine line about it)\n");
    } else {
        std::printf("Ray traced reflections: on (game reflection pass enabled at start), one ray a glossy pixel, sun "
                    "light at off-screen hits %s (LANTERN_RT_REFLECTIONS_SUN)\n",
                    s.rt_reflections_sun.load(std::memory_order_relaxed) ? "on" : "off");
    }
    if (water_log) {
        std::printf("Ray traced reflections: water facts log on (LANTERN_RT_REFLECTIONS_LOG=1), no change to the "
                    "picture\n");
    }
}

bool RtReflections::Ready() {
    if (!rt_shadow.Capturing()) {
        return false;
    }
    if (pipelines_failed) {
        return false;
    }
    if (trace.pipeline && resolve.pipeline) {
        return true;
    }
    using enum vk::DescriptorType;
    const bool made =
        EffectPass::StorageFormat(instance, Format) &&
        EffectPass::CreateSampler(instance, nearest_sampler, vk::Filter::eNearest) &&
        EffectPass::CreateSampler(instance, linear_sampler, vk::Filter::eLinear) &&
        EffectPass::Create(instance, trace.set_layout, trace.layout, trace.pipeline,
                           {eUniformBuffer, eCombinedImageSampler, eCombinedImageSampler, eCombinedImageSampler,
                            eSampledImage, eSampledImage, eAccelerationStructureKHR, eStorageImage, eUniformBuffer},
                           sizeof(R::Push), RT_REFLECT_TRACE_COMP, "Ray traced reflections") &&
        EffectPass::Create(instance, resolve.set_layout, resolve.layout, resolve.pipeline,
                           {eUniformBuffer, eCombinedImageSampler, eSampledImage, eSampledImage,
                            eCombinedImageSampler, eCombinedImageSampler, eStorageImage},
                           sizeof(R::Push), RT_REFLECT_RESOLVE_COMP, "Ray traced reflection resolve");
    if (!made) {
        pipelines_failed = true;
        std::printf("Ray traced reflections: off - this GPU cannot make the passes; the game's reflections stay\n");
    }
    return made;
}

bool RtReflections::EnsureImage(OwnImage& own, u32 width, u32 height, const char* name) {
    if (own.image && own.width == width && own.height == height) {
        return false;
    }
    if (own.image) {
        scheduler.DeferOperation([image = std::move(own.image), view = std::move(own.view)]() mutable {
            view.reset();
            image.Destroy();
        });
    }
    const auto device = instance.GetDevice();
    own.image = VideoCore::UniqueImage(device, instance.GetAllocator());
    own.image.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = Format,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    SetObjectName(device, vk::Image(own.image), "RT reflections {}", name);
    own.view = Check<"create RT reflection image view">(device.createImageViewUnique({
        .image = vk::Image(own.image),
        .viewType = vk::ImageViewType::e2D,
        .format = Format,
        .subresourceRange = ColorRange,
    }));
    own.width = width;
    own.height = height;
    return true;
}

vk::ImageView RtReflections::CachedView(const VideoCore::Image& image, vk::Format format,
                                        vk::ImageAspectFlags aspect) {
    const vk::Image handle = image.GetImage();
    ViewEntry* oldest = &view_cache[0];
    for (auto& entry : view_cache) {
        if (entry.view && entry.image == handle && entry.uid == image.image_uid && entry.format == format &&
            entry.aspect == aspect) {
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
    *oldest = {
        .image = handle,
        .uid = image.image_uid,
        .format = format,
        .aspect = aspect,
        .view = Check<"create RT reflection view">(device.createImageView({
            .image = handle,
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = {aspect, 0, 1, 0, 1},
        })),
        .last_use = ++view_uses,
    };
    return oldest->view;
}

RtReflections::Source RtReflections::Sampled(VideoCore::ImageId id, bool reduced, vk::ImageAspectFlags aspect) {
    if (!id) {
        return {};
    }
    auto& image = texture_cache.GetImage(id);
    if (reduced && scene_targets.Eligible(image)) {
        VideoCore::ImageViewInfo info;
        info.format = image.info.pixel_format;
        const auto size = scene_targets.ProxySize(image);
        return {scene_targets.Read(id, info).view, size.width, size.height};
    }
    const auto view = CachedView(image, image.info.pixel_format, aspect);
    runtime.Transit(&image, vk::ImageLayout::eGeneral, Compute, vk::AccessFlagBits2::eShaderRead);
    return {view, image.info.size.width, image.info.size.height};
}

void RtReflections::Skipped(const char* why) {
    ++skipped;
    if (frame - last_skip_frame >= SkipReportFrames || last_skip_frame == 0) {
        last_skip_frame = frame == 0 ? 1 : frame;
        std::printf("Ray traced reflections: %u frames kept the game's reflections, the last because %s\n", skipped,
                    why);
        skipped = 0;
    }
}

void RtReflections::OnGBufferDraw(VideoCore::ImageId depth, VideoCore::ImageId gloss, VideoCore::ImageId spec) {
    gbuffer_depth = depth;
    gbuffer_gloss = gloss;
    gbuffer_spec = spec;
}

void RtReflections::OnShadowConstants(const Constants& constants) {
    shadow_constants = constants;
    shadow_this_frame = constants.buffer != vk::Buffer{};
}

void RtReflections::OnSsrDraw(VideoCore::ImageId target, const SsrInputs& inputs) {
    ssr_target = target;
    if (!Wanted() || result_ready) {
        return;
    }
    ssr_inputs = inputs;
    ssr_pending = true;
}

vk::ImageView RtReflections::Result() const {
    return result_ready ? *history[current].view : vk::ImageView{};
}

void RtReflections::OnFrameEnd() {
    if (!reported) {
        reported = true;
        ReportStart();
    }
    if (!result_ready) {
        history_valid = false;
    }
    result_ready = false;
    ssr_pending = false;
    shadow_this_frame = false;
    gbuffer_depth = {};
    gbuffer_gloss = {};
    gbuffer_spec = {};
    ssr_target = {};
    ++frame;
}

void RtReflections::Flush(vk::ImageView ssr_full_result) {
    if (!ssr_pending) {
        return;
    }
    ssr_pending = false;
    const bool wanted = Wanted();
    if (wanted != was_running) {
        was_running = wanted;
        history_valid = false;
        std::printf("Ray traced reflections: %s\n", wanted ? "running" : "stopped, the game's reflections are back");
    }
    if (!wanted) {
        return;
    }
    const bool pipelines = Ready();
    const bool scene = pipelines && rt_shadow.PrepareScene();
    VideoCore::Image* depth = gbuffer_depth ? &texture_cache.GetImage(gbuffer_depth) : nullptr;
    const auto format_ok = [&](VideoCore::ImageId id) {
        return id && texture_cache.GetImage(id).info.pixel_format == GBufferFormat;
    };
    R::Inputs in{
        .wanted = wanted,
        .scene = scene,
        .pipelines = pipelines,
        .constants = ssr_inputs.constants.buffer != vk::Buffer{},
        .normals = ssr_inputs.normals_view != vk::ImageView{},
        .color = ssr_inputs.color_view != vk::ImageView{},
        .depth = depth != nullptr,
        .gloss = format_ok(gbuffer_gloss),
        .spec = format_ok(gbuffer_spec),
        .sizes_match = true,
    };
    if (!R::Run(in)) {
        Skipped(!in.pipelines ? "the passes are not ready"
                : !in.scene   ? "the ray scene is not ready"
                : !in.depth   ? "no G-buffer this frame"
                : !(in.gloss && in.spec) ? "the G-buffer gloss or specular target has another format"
                                         : "the reflection pass inputs were missing");
        return;
    }

    scheduler.EndRendering();
    const bool reduced = scene_targets.Reduced() && scene_targets.Eligible(*depth);
    const Source depth_src = Sampled(gbuffer_depth, reduced, vk::ImageAspectFlagBits::eDepth);
    const Source gloss_src = Sampled(gbuffer_gloss, reduced, vk::ImageAspectFlagBits::eColor);
    const Source spec_src = Sampled(gbuffer_spec, reduced, vk::ImageAspectFlagBits::eColor);
    Source fallback_src{};
    if (ssr_full_result) {
        fallback_src.view = ssr_full_result;
    } else if (ssr_target && texture_cache.GetImage(ssr_target).info.pixel_format == Format) {
        fallback_src = Sampled(ssr_target, reduced, vk::ImageAspectFlagBits::eColor);
    }
    runtime.FlushBarriers();
    u32 width = depth_src.width, height = depth_src.height;
    if (!reduced) {
        if (const auto render = camera_motion.RenderSize(); render[0] && render[1]) {
            width = std::min(width, render[0]);
            height = std::min(height, render[1]);
        }
    }
    if (!depth_src.view || !gloss_src.view || !spec_src.view || width == 0 || height == 0 ||
        !R::GBufferUsable(gloss_src.width, gloss_src.height, width, height) ||
        !R::GBufferUsable(spec_src.width, spec_src.height, width, height)) {
        Skipped("the G-buffer targets are smaller than the depth");
        return;
    }
    const bool resize = !raw.image || raw.width != width || raw.height != height;
    if (resize && !EffectPass::HasRoom(instance, vk::DeviceSize(ImagesOwned) * BytesPerTexel * width * height)) {
        if (!memory_short_said) {
            memory_short_said = true;
            std::printf("Ray traced reflections: not enough video memory for %ux%u, tried again each frame\n", width,
                        height);
        }
        Skipped("video memory is short");
        return;
    }
    memory_short_said = false;
    bool created = EnsureImage(raw, width, height, "raw");
    for (auto& image : history) {
        created |= EnsureImage(image, width, height, "history");
    }
    if (resize) {
        std::printf("Ray traced reflections: %ux%u (%s scene)\n", width, height, reduced ? "reduced" : "native");
    }
    const bool use_history = R::History(history_valid, !created, camera_motion.PassMatrices().valid);
    const auto& settings = BbSettings::Get();
    const bool sun = R::SunUsable(settings.rt_reflections_sun.load(std::memory_order_relaxed), shadow_this_frame);
    const Constants sun_constants = sun ? shadow_constants : ssr_inputs.constants;
    R::Push push{};
    push.buf_off = R::ConstantOffset(ssr_inputs.constants.packed_offset);
    push.frame = frame;
    push.size[0] = float(width);
    push.size[1] = float(height);
    push.sun_off = R::ConstantOffset(sun_constants.packed_offset);
    push.sun_scale = sun ? 1.0f : 0.0f;
    std::copy(SunColor.begin(), SunColor.end(), push.sun_color);
    push.flags = R::Flags(use_history, sun, fallback_src.view != vk::ImageView{});
    const u32 next = current ^ 1;
    const bool init_old = !use_history;
    EffectPass::Mark(ProfileKey, "ray traced reflections");
    scheduler.RecordCrumb(
        {.name = "RT reflections"},
        [push, width, height, ssr = ssr_inputs, sun_constants, depth_view = depth_src.view,
         gloss_view = gloss_src.view, spec_view = spec_src.view,
         fallback_view = fallback_src.view ? fallback_src.view : *raw.view, scene_handle = rt_shadow.Scene(),
         nearest = *nearest_sampler, linear = *linear_sampler, raw_image = vk::Image(raw.image),
         raw_view = *raw.view, out_image = vk::Image(history[next].image), out_view = *history[next].view,
         old_image = vk::Image(history[current].image), old_view = *history[current].view, init_old,
         trace_pipeline = *trace.pipeline, trace_layout = *trace.layout, resolve_pipeline = *resolve.pipeline,
         resolve_layout = *resolve.layout](vk::CommandBuffer cmdbuf) {
            MemoryBarrier(cmdbuf, AllCommands, vk::AccessFlagBits2::eMemoryWrite, Compute,
                          vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);
            std::array<vk::ImageMemoryBarrier2, 3> barriers{ToGeneral(raw_image), ToGeneral(out_image)};
            u32 barrier_count = 2;
            if (init_old) {
                barriers[barrier_count++] = ToGeneral(old_image);
            }
            cmdbuf.pipelineBarrier2(
                {.imageMemoryBarrierCount = barrier_count, .pImageMemoryBarriers = barriers.data()});
            const u32 groups_x = (width + 7) / 8, groups_y = (height + 7) / 8;
            const vk::DescriptorBufferInfo constants{ssr.constants.buffer, ssr.constants.offset, ssr.constants.range};
            const vk::DescriptorBufferInfo shadow{sun_constants.buffer, sun_constants.offset, sun_constants.range};
            const auto general = vk::ImageLayout::eGeneral;
            {
                const std::array infos{vk::DescriptorImageInfo{nearest, depth_view, general},
                                       vk::DescriptorImageInfo{nearest, ssr.normals_view, ssr.normals_layout},
                                       vk::DescriptorImageInfo{linear, ssr.color_view, ssr.color_layout},
                                       vk::DescriptorImageInfo{{}, gloss_view, general},
                                       vk::DescriptorImageInfo{{}, spec_view, general},
                                       vk::DescriptorImageInfo{{}, raw_view, general}};
                const vk::WriteDescriptorSetAccelerationStructureKHR scene_info{
                    .accelerationStructureCount = 1, .pAccelerationStructures = &scene_handle};
                using enum vk::DescriptorType;
                const std::array<vk::WriteDescriptorSet, 9> writes{
                    BufferWrite(0, &constants),
                    ImageWrite(1, eCombinedImageSampler, &infos[0]),
                    ImageWrite(2, eCombinedImageSampler, &infos[1]),
                    ImageWrite(3, eCombinedImageSampler, &infos[2]),
                    ImageWrite(4, eSampledImage, &infos[3]),
                    ImageWrite(5, eSampledImage, &infos[4]),
                    vk::WriteDescriptorSet{.pNext = &scene_info,
                                           .dstBinding = 6,
                                           .descriptorCount = 1,
                                           .descriptorType = eAccelerationStructureKHR},
                    ImageWrite(7, eStorageImage, &infos[5]),
                    BufferWrite(8, &shadow)};
                cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, trace_pipeline);
                cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, trace_layout, 0, writes);
                cmdbuf.pushConstants(trace_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
                cmdbuf.dispatch(groups_x, groups_y, 1);
            }
            MemoryBarrier(cmdbuf, Compute, vk::AccessFlagBits2::eShaderWrite, Compute,
                          vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);
            {
                const std::array infos{vk::DescriptorImageInfo{nearest, depth_view, general},
                                       vk::DescriptorImageInfo{{}, gloss_view, general},
                                       vk::DescriptorImageInfo{{}, raw_view, general},
                                       vk::DescriptorImageInfo{linear, fallback_view, general},
                                       vk::DescriptorImageInfo{linear, old_view, general},
                                       vk::DescriptorImageInfo{{}, out_view, general}};
                using enum vk::DescriptorType;
                const std::array<vk::WriteDescriptorSet, 7> writes{
                    BufferWrite(0, &constants),
                    ImageWrite(1, eCombinedImageSampler, &infos[0]),
                    ImageWrite(2, eSampledImage, &infos[1]),
                    ImageWrite(3, eSampledImage, &infos[2]),
                    ImageWrite(4, eCombinedImageSampler, &infos[3]),
                    ImageWrite(5, eCombinedImageSampler, &infos[4]),
                    ImageWrite(6, eStorageImage, &infos[5])};
                cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, resolve_pipeline);
                cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, resolve_layout, 0, writes);
                cmdbuf.pushConstants(resolve_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
                cmdbuf.dispatch(groups_x, groups_y, 1);
            }
            MemoryBarrier(cmdbuf, Compute, vk::AccessFlagBits2::eShaderWrite, AllCommands,
                          vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite);
        });
    current = next;
    history_valid = true;
    result_ready = true;
}

void RtReflections::LogWaterDraw(const WaterDraw& draw, std::span<const WaterImage> images) {
    if (!water_log) {
        return;
    }
    for (u32 i = 0; i < water_logged_count; ++i) {
        if (water_logged[i] == draw.hash) {
            return;
        }
    }
    if (water_logged_count >= water_logged.size()) {
        return;
    }
    water_logged[water_logged_count++] = draw.hash;
    std::printf("Ray traced reflections water facts: PS %08llx VS %08llx mrt %02x depth test %d write %d blend %d, "
                "reflection target in slot %d, VS buffers %u (sizes %u %u %u %u), %zu images:",
                static_cast<unsigned long long>(draw.hash), static_cast<unsigned long long>(draw.vertex_hash),
                draw.mrt_mask, int(draw.depth_test), int(draw.depth_write), int(draw.blend), draw.ssr_slot,
                draw.vs_buffers, draw.vs_buffer_sizes[0], draw.vs_buffer_sizes[1], draw.vs_buffer_sizes[2],
                draw.vs_buffer_sizes[3], images.size());
    for (std::size_t i = 0; i < images.size(); ++i) {
        std::printf(" [%zu] %ux%u %s%s", i, images[i].width, images[i].height, FormatName(images[i].format),
                    images[i].id && images[i].id == ssr_target ? " (SSR target)" : "");
    }
    std::printf("\n");
}

}
