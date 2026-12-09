// SPDX-License-Identifier: GPL-3.0-or-later

#include "video_core/renderer_vulkan/vk_ssgi.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "common/assert.h"
#include "bbport_settings.h"
#include "video_core/host_shaders/ssgi_composite_comp.h"
#include "video_core/host_shaders/ssgi_denoise_comp.h"
#include "video_core/host_shaders/ssgi_gather_comp.h"
#include "video_core/host_shaders/ssgi_gather_ray_comp.h"
#include "video_core/host_shaders/ssgi_prep_comp.h"
#include "video_core/host_shaders/pt_replace_atrous_comp.h"
#include "video_core/host_shaders/pt_replace_firefly_comp.h"
#include "video_core/host_shaders/pt_replace_stable_comp.h"
#include "video_core/renderer_vulkan/path_light_rules.h"
#include "video_core/renderer_vulkan/path_trace_rules.h"
#include "video_core/renderer_vulkan/pt_replace_rules.h"
#include "video_core/renderer_vulkan/vk_camera_motion.h"
#include "video_core/renderer_vulkan/vk_effect_pass.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "lantern_switches.h"
#include "video_core/renderer_vulkan/vk_rt_shadow.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scene_resolution.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {
namespace {
struct Params {
    std::array<float, 4> proj;
    std::array<float, 12> reproject;
    std::array<float, 2> size;
    std::array<float, 2> jitter;
    std::array<float, 2> prev_jitter;
    std::array<float, 2> prev_proj;
    u32 frame;
    u32 history;
    float strength;
    float radius;
    float feedback;
    float ao_amount;
    float albedo_on;
    float step_size;
};
static_assert(sizeof(Params) == 128);

std::array<float, 12> Multiply(const std::array<float, 12>& a, const std::array<float, 12>& b) {
    std::array<float, 12> r{};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            r[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j];
        }
        r[i * 4 + 3] = a[i * 4] * b[3] + a[i * 4 + 1] * b[7] + a[i * 4 + 2] * b[11] + a[i * 4 + 3];
    }
    return r;
}

constexpr vk::ImageSubresourceRange ColorRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
constexpr auto AllCommands = vk::PipelineStageFlagBits2::eAllCommands;
constexpr auto Compute = vk::PipelineStageFlagBits2::eComputeShader;
constexpr auto SampledImage = vk::DescriptorType::eSampledImage;
constexpr auto StorageImage = vk::DescriptorType::eStorageImage;
constexpr auto StorageBuffer = vk::DescriptorType::eStorageBuffer;
constexpr vk::DeviceSize LightBufferBytes =
    (PathLight::BounceHeadWords + PathLight::BounceLightWords * PathLight::BounceMaxLights) * sizeof(u32);
constexpr vk::DeviceSize UpdateBytes = 65536;
constexpr vk::DeviceSize SkyTableBytes = PtReplace::TableWords * sizeof(u32);
constexpr vk::DeviceSize GuardBytes = 16;
constexpr u32 GuardReportFrames = 300;

void BeforeCompute(vk::CommandBuffer cmdbuf) {
    const vk::MemoryBarrier2 barrier{
        .srcStageMask = AllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = Compute,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
}

void BetweenPasses(vk::CommandBuffer cmdbuf) {
    const vk::MemoryBarrier2 barrier{
        .srcStageMask = Compute,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = Compute,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
}

void AfterCompute(vk::CommandBuffer cmdbuf) {
    const vk::MemoryBarrier2 barrier{
        .srcStageMask = Compute,
        .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
        .dstStageMask = AllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
    };
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
}

vk::ImageMemoryBarrier2 ToGeneral(vk::Image image) {
    return {
        .srcStageMask = AllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eNone,
        .dstStageMask = Compute,
        .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eGeneral,
        .image = image,
        .subresourceRange = ColorRange,
    };
}

vk::DescriptorImageInfo Info(vk::ImageView view) {
    return {.imageView = view, .imageLayout = vk::ImageLayout::eGeneral};
}

vk::WriteDescriptorSet Write(u32 binding, vk::DescriptorType type,
                             const vk::DescriptorImageInfo* image) {
    return {.dstBinding = binding, .descriptorCount = 1, .descriptorType = type,
            .pImageInfo = image};
}

}

ScreenSpaceGI::ScreenSpaceGI(const Instance& instance_, Scheduler& scheduler_,
                             VideoCore::TextureCache& texture_cache_, Runtime& runtime_,
                             SceneTargets& scene_targets_, CameraMotion& camera_motion_,
                             RtShadow& rt_shadow_)
    : instance{instance_}, scheduler{scheduler_}, texture_cache{texture_cache_},
      runtime{runtime_}, scene_targets{scene_targets_}, rt_shadow{rt_shadow_},
      camera_motion{camera_motion_} {
    motion_stats = Lantern::Switches::Get().frame_stats;
    bounce_lights_option = Lantern::Switches::Get().rt_path_bounce_lights != 0;
    more_rays_option = Lantern::Switches::Get().rt_path_samples != 0;
    replace_option = Lantern::Switches::Get().rt_path_replace != 0;
}

bool ScreenSpaceGI::Ready() {
    if (!tried) {
        tried = true;
        failed = !ReadyBase();
    }
    if (failed) {
        return false;
    }
    ReadyRays();
    return true;
}

void ScreenSpaceGI::ReadyRays() {
    if (gather_ray.pipeline || !rt_shadow.Capturing() || rays_tried == rt_shadow.Generation()) {
        return;
    }
    rays_tried = rt_shadow.Generation();
    if (!CreatePass(gather_ray, {SampledImage, SampledImage, SampledImage, StorageImage, SampledImage,
                                 vk::DescriptorType::eAccelerationStructureKHR, SampledImage, StorageBuffer,
                                 StorageBuffer, StorageBuffer, SampledImage},
                    SSGI_GATHER_RAY_COMP, "Ray traced bounce")) {
        std::printf("Ray traced bounce: off - the pass could not be made, screen-space GI stays\n");
        return;
    }
    if (!light_buffer) {
        light_buffer = std::make_unique<VideoCore::Buffer>(
            instance, 0, LightBufferBytes, VideoCore::MemoryType::DeviceLocal, "Path traced bounce lights");
    }
    if (!sky_buffer) {
        sky_buffer = std::make_unique<VideoCore::Buffer>(instance, 0, SkyTableBytes, VideoCore::MemoryType::DeviceLocal,
                                                         "Path traced sky table");
    }
}

bool ScreenSpaceGI::ReadyBase() {
    const bool made =
        EffectPass::StorageFormat(instance, vk::Format::eR16G16B16A16Sfloat) &&
        EffectPass::StorageFormat(instance, vk::Format::eR32G32B32A32Sfloat) &&
        CreatePass(prep, {SampledImage, StorageImage, SampledImage}, SSGI_PREP_COMP,
                   "SSGI prep") &&
        CreatePass(gather, {SampledImage, SampledImage, SampledImage, StorageImage, SampledImage},
                   SSGI_GATHER_COMP, "SSGI gather") &&
        CreatePass(denoise, {SampledImage, SampledImage, StorageImage}, SSGI_DENOISE_COMP,
                   "SSGI denoise") &&
        CreatePass(composite, {SampledImage, SampledImage, StorageImage, SampledImage, SampledImage, StorageBuffer},
                   SSGI_COMPOSITE_COMP, "SSGI composite");
    if (!made) {
        std::printf("SSGI: off - this GPU cannot run the passes\n");
        return false;
    }
    guard_buffer = std::make_unique<VideoCore::Buffer>(instance, 0, GuardBytes, VideoCore::MemoryType::HostCached,
                                                       "Magenta guard count");
    if (!guard_buffer->mapped_data.empty()) {
        std::memset(guard_buffer->mapped_data.data(), 0, GuardBytes);
        guard_buffer->Flush(0, GuardBytes);
    }
    return true;
}

void ScreenSpaceGI::ReadGuard() {
    if (!guard_buffer || guard_buffer->mapped_data.empty()) {
        return;
    }
    guard_buffer->Invalidate(0, GuardBytes);
    u32 now = 0;
    std::memcpy(&now, guard_buffer->mapped_data.data(), sizeof(now));
    const u32 clamped = now - guard_seen;
    guard_seen = now;
    guard_window += clamped;
    guard_total += clamped;
    if (++guard_frames < GuardReportFrames) {
        return;
    }
    if (guard_window || motion_stats) {
        std::printf("Magenta guard (%u frames): %u scene pixels non-finite or past 65504 clamped where the bounce is "
                    "added (NaN to 0, past 65504 to 65504), %llu so far\n",
                    guard_frames, guard_window, static_cast<unsigned long long>(guard_total));
    }
    guard_frames = 0;
    guard_window = 0;
}

ScreenSpaceGI::~ScreenSpaceGI() {
    const auto device = instance.GetDevice();
    for (const auto& entry : view_cache) {
        if (entry.view) {
            device.destroyImageView(entry.view);
        }
    }
}

bool ScreenSpaceGI::CreatePass(Pass& pass, std::initializer_list<vk::DescriptorType> types,
                               std::span<const u32> code, const char* name) {
    return EffectPass::Create(instance, pass.set_layout, pass.layout, pass.pipeline, types,
                              sizeof(Params), code, name);
}

bool ScreenSpaceGI::EnsureImage(OwnImage& own, u32 width, u32 height, vk::Format format,
                                const char* name, vk::ImageUsageFlags extra_usage) {
    if (own.image && own.width == width && own.height == height) {
        return false;
    }
    if (own.image) {
        scheduler.DeferOperation(
            [image = std::move(own.image), view = std::move(own.view)]() mutable {
                view.reset();
                image.Destroy();
            });
    }
    const auto device = instance.GetDevice();
    own.image = VideoCore::UniqueImage(device, instance.GetAllocator());
    own.image.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled | extra_usage,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    SetObjectName(device, vk::Image(own.image), "SSGI {}", name);
    own.view = Check<"create SSGI image view">(device.createImageViewUnique({
        .image = vk::Image(own.image),
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange = ColorRange,
    }));
    own.width = width;
    own.height = height;
    return true;
}

vk::ImageView ScreenSpaceGI::CachedView(const VideoCore::Image& image, vk::Format format,
                                        vk::ImageAspectFlags aspect) {
    const vk::Image handle = image.GetImage();
    ViewEntry* oldest = &view_cache[0];
    for (auto& entry : view_cache) {
        if (entry.view && entry.image == handle && entry.uid == image.image_uid &&
            entry.format == format && entry.aspect == aspect) {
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
        .view = Check<"create SSGI view">(device.createImageView({
            .image = handle,
            .viewType = vk::ImageViewType::e2D,
            .format = format,
            .subresourceRange = {aspect, 0, 1, 0, 1},
        })),
        .last_use = ++view_uses,
    };
    return oldest->view;
}

void ScreenSpaceGI::OnGBufferDraw(VideoCore::ImageId depth, VideoCore::ImageId albedo,
                                  VideoCore::ImageId normal, VideoCore::ImageId group) {
    gbuffer_depth = depth;
    gbuffer_albedo = albedo;
    gbuffer_normal = normal;
    gbuffer_group = group;
}

void ScreenSpaceGI::OnShadowConstants(const Constants& constants) {
    shadow_constants = constants;
    shadow_this_frame = constants.buffer != vk::Buffer{};
}

bool ScreenSpaceGI::ReplaceWanted() const {
    const auto& settings = BbSettings::Get();
    return PtReplace::On(replace_option,
                         PathTrace::On(settings.effects[BbSettings::EffectPathTracing].load(std::memory_order_relaxed),
                                       settings.path_tracing_blocked));
}

void ScreenSpaceGI::OnFogTable(std::span<const float> words) {
    fog_words.assign(words.begin(), words.end());
}

ScreenSpaceGI::ReplaceViews ScreenSpaceGI::ReplaceAmbient(std::size_t composite_images) {
    if (!replace_ready || !black.view || !gbuffer_depth) {
        return {};
    }
    auto& depth = texture_cache.GetImage(gbuffer_depth);
    u32 scene_width = depth.info.size.width, scene_height = depth.info.size.height;
    if (scene_targets.Reduced() && scene_targets.EligibleScene(depth)) {
        scene_width = scene_targets.Size().width;
        scene_height = scene_targets.Size().height;
    }
    if (!PtReplace::Swap(ReplaceWanted(), replace_ready, composite_images, replace_width, replace_height, scene_width,
                         scene_height)) {
        return {};
    }
    if (replace_swaps++ == 0) {
        std::printf("Path tracing replace: the game's lightmap and baked specular are replaced by traced sky, sun and "
                    "lamp bounce at %ux%u (LANTERN_RT_PATH_REPLACE=1)\n",
                    replace_width, replace_height);
    }
    return {.ambient = replace_view, .black = *black.view};
}

void ScreenSpaceGI::OnAoDraw(VideoCore::ImageId ao) {
    ao_image = ao;
}

void ScreenSpaceGI::OnFrameEnd() {
    if (!done_this_frame) {
        replace_ready = false;
    }
    shadow_this_frame = false;
    gbuffer_group = {};
    done_this_frame = false;
    ao_image = {};
    gbuffer_depth = {};
    gbuffer_albedo = {};
    gbuffer_normal = {};
}

void ScreenSpaceGI::OnOpaqueScene(VideoCore::ImageId color_id, VideoCore::ImageId depth_id,
                                  std::array<float, 2> jitter, std::span<const RtLamps::Placed> lights) {
    const bool gi_on = BbSettings::Get().effects[BbSettings::EffectGi].load(std::memory_order_relaxed);
    if (done_this_frame || failed || !color_id || !depth_id ||
        !PathTrace::Enter(gi_on, rt_shadow.Wanted()) || !Ready()) {
        return;
    }
    const auto proj = camera_motion.PassProjection();
    if (proj[0] == 0.0f || proj[1] == 0.0f) {
        return;
    }
    done_this_frame = true;
    ReadGuard();
    auto& color = texture_cache.GetImage(color_id);
    auto& depth = texture_cache.GetImage(depth_id);
    if (color.info.pixel_format != vk::Format::eR16G16B16A16Sfloat) {
        failed = true;
        std::printf("SSGI: the scene color is not RGBA16F; indirect lighting is off\n");
        return;
    }

    const bool reduced = scene_targets.Reduced() && scene_targets.EligibleScene(color);
    u32 width = color.info.size.width, height = color.info.size.height;
    if (reduced) {
        width = scene_targets.Size().width;
        height = scene_targets.Size().height;
    } else if (const auto render = camera_motion.RenderSize(); render[0] && render[1]) {
        width = std::min(width, render[0]);
        height = std::min(height, render[1]);
    }

    vk::ImageView color_view{}, depth_view{}, albedo_view{};
    VideoCore::Image* albedo = nullptr;
    if (gbuffer_albedo && gbuffer_depth == depth_id) {
        albedo = &texture_cache.GetImage(gbuffer_albedo);
        if (albedo->info.pixel_format != vk::Format::eR8G8B8A8Srgb) {
            albedo = nullptr;
        }
    }
    if (reduced) {
        VideoCore::ImageViewInfo color_info, depth_info;
        color_info.format = color.info.pixel_format;
        depth_info.format = depth.info.pixel_format;
        const auto c = scene_targets.Read(color_id, color_info, Compute,
                                          vk::AccessFlagBits2::eShaderRead |
                                              vk::AccessFlagBits2::eShaderWrite);
        if (!(c.usage & vk::ImageUsageFlagBits::eStorage)) {
            failed = true;
            std::printf("SSGI: the reduced scene color is not a storage image; off\n");
            return;
        }
        color_view = c.view;
        depth_view = scene_targets.Read(depth_id, depth_info).view;
        if (albedo && scene_targets.EligibleScene(*albedo)) {
            VideoCore::ImageViewInfo albedo_info;
            albedo_info.format = albedo->info.pixel_format;
            albedo_view = scene_targets.Read(gbuffer_albedo, albedo_info).view;
        }
    } else {
        if (!(color.usage_flags & vk::ImageUsageFlagBits::eStorage)) {
            failed = true;
            std::printf("SSGI: the scene color is not a storage image; off\n");
            return;
        }
        color_view = CachedView(color, color.info.pixel_format, vk::ImageAspectFlagBits::eColor);
        depth_view = CachedView(depth, depth.info.pixel_format, vk::ImageAspectFlagBits::eDepth);
        scheduler.EndRendering();
        runtime.Transit(&color, vk::ImageLayout::eGeneral, Compute,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);
        runtime.Transit(&depth, vk::ImageLayout::eGeneral, Compute,
                        vk::AccessFlagBits2::eShaderRead);
        if (albedo && albedo->info.size.width >= width && albedo->info.size.height >= height) {
            albedo_view = CachedView(*albedo, albedo->info.pixel_format,
                                     vk::ImageAspectFlagBits::eColor);
            runtime.Transit(albedo, vk::ImageLayout::eGeneral, Compute,
                            vk::AccessFlagBits2::eShaderRead);
        }
        runtime.FlushBarriers();
    }
    scheduler.EndRendering();
    vk::ImageView ao_view{};
    constexpr float ao_amount = 1.0f;
    if (ao_image) {
        auto& ao = texture_cache.GetImage(ao_image);
        if (reduced && scene_targets.EligibleScene(ao)) {
            VideoCore::ImageViewInfo ao_info;
            ao_info.format = ao.info.pixel_format;
            ao_view = scene_targets.Read(ao_image, ao_info).view;
        } else {
            ao_view = CachedView(ao, ao.info.pixel_format, vk::ImageAspectFlagBits::eColor);
            runtime.Transit(&ao, vk::ImageLayout::eGeneral, Compute,
                            vk::AccessFlagBits2::eShaderRead);
            runtime.FlushBarriers();
        }
    }
    const bool has_ao = ao_view != vk::ImageView{};
    const bool has_albedo = albedo_view != vk::ImageView{};

    vk::ImageView normal_view{};
    constexpr float normal_amount = 0.6f;
    if (gbuffer_normal && gbuffer_depth == depth_id) {
        auto& normal = texture_cache.GetImage(gbuffer_normal);
        if (normal.info.pixel_format == vk::Format::eR8G8B8A8Unorm) {
            if (reduced) {
                if (scene_targets.EligibleScene(normal)) {
                    VideoCore::ImageViewInfo normal_info;
                    normal_info.format = normal.info.pixel_format;
                    normal_view = scene_targets.Read(gbuffer_normal, normal_info).view;
                }
            } else if (normal.info.size.width >= width && normal.info.size.height >= height) {
                normal_view = CachedView(normal, normal.info.pixel_format,
                                         vk::ImageAspectFlagBits::eColor);
                runtime.Transit(&normal, vk::ImageLayout::eGeneral, Compute,
                                vk::AccessFlagBits2::eShaderRead);
                runtime.FlushBarriers();
            }
        }
    }
    const bool has_normal = normal_view != vk::ImageView{};
    vk::ImageView group_view{};
    if (gbuffer_group && gbuffer_depth == depth_id && ReplaceWanted()) {
        auto& group = texture_cache.GetImage(gbuffer_group);
        if (group.info.pixel_format == vk::Format::eR8G8B8A8Unorm) {
            if (reduced) {
                if (scene_targets.EligibleScene(group)) {
                    VideoCore::ImageViewInfo group_info;
                    group_info.format = group.info.pixel_format;
                    group_view = scene_targets.Read(gbuffer_group, group_info).view;
                }
            } else if (group.info.size.width >= width && group.info.size.height >= height) {
                group_view = CachedView(group, group.info.pixel_format, vk::ImageAspectFlagBits::eColor);
                runtime.Transit(&group, vk::ImageLayout::eGeneral, Compute, vk::AccessFlagBits2::eShaderRead);
                runtime.FlushBarriers();
            }
        }
    }
    const u32 half_width = (width + 1) / 2, half_height = (height + 1) / 2;
    if ((!geo.image || geo.width != width || geo.height != height) &&
        !EffectPass::HasRoom(instance, 16ull * width * height + 6ull * 8 * half_width * half_height)) {
        failed = true;
        std::printf("SSGI: off - not enough video memory\n");
        return;
    }
    bool created = EnsureImage(geo, width, height, vk::Format::eR32G32B32A32Sfloat, "geometry");
    for (auto& image : light) {
        created |= EnsureImage(image, half_width, half_height, vk::Format::eR16G16B16A16Sfloat,
                               "light");
    }
    for (auto& image : filtered) {
        EnsureImage(image, half_width, half_height, vk::Format::eR16G16B16A16Sfloat, "filtered");
    }
    if (created) {
        history_valid = false;
    }
    const bool wanted_motion = rt_shadow.Capturing() &&
                               BbSettings::Get().rt_bounce_motion.load(std::memory_order_relaxed);
    if (wanted_motion != bounce_motion) {
        bounce_motion = wanted_motion;
        history_valid = false;
        std::printf("Ray traced bounce motion: %s, bounce history reset\n", bounce_motion ? "on" : "off");
    }

    constexpr float radius = 3.0f;
    static bool printed = false;
    if (!printed) {
        printed = true;
        std::printf("SSGI: %ux%u (%s), albedo %s, AO %s, normals %s\n", width, height,
                    reduced ? "reduced scene" : "native scene",
                    has_albedo ? "G-buffer" : "approximated", has_ao ? "bound" : "not found",
                    has_normal ? "G-buffer" : "from depth");
    }

    const auto camera = camera_motion.PassMatrices();
    const bool use_previous = prev_camera_valid && camera.valid;
    constexpr std::array<float, 12> Identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    Params params{
        .proj = proj,
        .reproject = use_previous ? Multiply(prev_view, camera.inv_view) : Identity,
        .size = {float(width), float(height)},
        .jitter = jitter,
        .prev_jitter = use_previous ? prev_jitter : jitter,
        .prev_proj = use_previous ? prev_proj : std::array<float, 2>{proj[0], proj[1]},
        .frame = frame,
        .radius = radius,
        .ao_amount = has_ao ? ao_amount : 0.0f,
        .albedo_on = has_albedo ? 1.0f : 0.0f,
        .step_size = 1.0f,
    };
    const u32 current = frame & 1;
    scheduler.EndRendering();
    const bool use_rays = gather_ray.pipeline && rt_shadow.PrepareScene();
    const auto& settings = BbSettings::Get();
    const auto bounce = PathTrace::Choose(
        gi_on,
        PathTrace::On(settings.effects[BbSettings::EffectPathTracing].load(std::memory_order_relaxed),
                      settings.path_tracing_blocked),
        use_rays, history_valid && use_previous,
        settings.graphics_gi_strength.load(std::memory_order_relaxed), bounce_lights_option && light_buffer,
        PathLight::MoreSamples(more_rays_option,
                               BbSettings::PathQuality(settings.rt_path_quality.load(std::memory_order_relaxed))));
    if (!bounce.run) {
        return;
    }
    std::vector<u32> light_words;
    if (bounce.lights) {
        light_words = PathLight::PackBounceLights(lights);
        static_assert(LightBufferBytes <= UpdateBytes);
        if (!bounce_lights) {
            std::printf("Path traced bounce lights: on, a bounce hit no pixel on screen shows is lit by one of %u "
                        "game lights that do not move, picked from %u candidates with a shadow ray; the sun is left "
                        "out there, its colour is not read from the game; history is cut by motion "
                        "(LANTERN_RT_PATH_BOUNCE_LIGHTS=1)\n",
                        light_words.empty() ? 0u : light_words[0], PathLight::BounceCandidates);
        }
    } else if (bounce_lights) {
        const char* why = PathLight::BounceLightsOff(bounce_lights_option, bounce.path, bool(light_buffer));
        std::printf("Path traced bounce lights: off, %s\n", why ? why : "unknown");
    }
    bounce_lights = bounce.lights;
    BbSettings::MarkPathPart(BbSettings::Get().path_parts, BbSettings::PathPartBounceLights, bounce.lights);
    BbSettings::MarkPathPart(BbSettings::Get().path_parts, BbSettings::PathPartBounce, bounce.path);
    const bool replacing = bounce.path && use_rays && sky_buffer && ReplaceWanted();
    if (replacing) {
        EnsureImage(black, 8, 8, vk::Format::eR16G16B16A16Sfloat, "black", vk::ImageUsageFlagBits::eTransferDst);
        if (!replace_denoise_tried) {
            replace_denoise_tried = true;
            replace_denoise_ready =
                CreatePass(replace_firefly, {SampledImage, SampledImage, StorageImage}, PT_REPLACE_FIREFLY_COMP,
                           "PT replace firefly") &&
                CreatePass(replace_atrous, {SampledImage, SampledImage, StorageImage}, PT_REPLACE_ATROUS_COMP,
                           "PT replace a-trous") &&
                CreatePass(replace_stable, {SampledImage, SampledImage, SampledImage, StorageImage},
                           PT_REPLACE_STABLE_COMP, "PT replace stable");
            std::printf("Path tracing replace denoiser: %s\n",
                        replace_denoise_ready ? "firefly clamp, 4 variance-guided a-trous passes and a clipped "
                                                "temporal pass"
                                              : "off, the passes could not be made; the bounce's own blur stays");
        }
        if (replace_denoise_ready) {
            for (auto& image : steady) {
                if (EnsureImage(image, half_width, half_height, vk::Format::eR16G16B16A16Sfloat, "steady")) {
                    steady_valid = false;
                }
            }
        }
    }
    const bool denoising = replacing && replace_denoise_ready;
    if (!denoising) {
        steady_valid = false;
    }
    if (replacing != replace_on) {
        replace_on = replacing;
        std::printf("Path tracing replace: %s\n",
                    replacing ? "on, the bounce is lit by traced sky, sun and lamps and goes in place of the game's "
                                "lightmap"
                              : "off, the game's lightmap and baked specular stay");
    }
    params.history = PtReplace::History(bounce.history, replacing, bounce.path);
    const u32 steady_history =
        PtReplace::StableHistory(params.history, denoising, steady_valid && (params.history & 1u) != 0u);
    params.strength = bounce.strength;
    params.feedback = bounce.feedback;
    const bool more_rays = (bounce.history & PathTrace::HistoryMoreRays) != 0;
    if (bounce.path != path_mode || (bounce.path && more_rays != path_more_rays)) {
        path_mode = bounce.path;
        path_more_rays = more_rays;
        std::printf("Path tracing: the bounce is %s\n",
                    !path_mode                                       ? "back to its normal mode"
                    : (bounce.history & PathTrace::HistoryMoreRays) != 0 ? "in path mode (8 rays, sky on misses, 16-frame history)"
                                                                         : "in path mode (4 rays, sky on misses, 16-frame history)");
    }
    CameraMotion::ObjectMotionTarget motion{};
    if (use_rays && bounce_motion) {
        motion = camera_motion.ObjectMotionWritten(width, height);
        if (motion.layout == vk::ImageLayout::eUndefined) {
            motion = {};
        }
        const vk::ImageView motion_view = motion.view;
        if (motion_view) {
            params.history |= 4u;
        }
        ++(motion_view ? motion_frames : motion_missing);
        if (motion_stats && ++motion_reported >= 300) {
            std::printf("Ray traced bounce motion (LANTERN_RT_BOUNCE_MOTION=1): object vectors in %u "
                        "of the last %u frames (bounce %ux%u)\n",
                        motion_frames, motion_frames + motion_missing, width, height);
            motion_reported = 0;
            motion_frames = 0;
            motion_missing = 0;
        }
    }
    std::vector<u32> sky_words;
    if (replacing) {
        sky_words = PtReplace::PackTable(
            fog_words, {.sun_base = shadow_this_frame ? (shadow_constants.packed_offset & 0xffu) >> 2 : 0u,
                        .sun = shadow_this_frame});
    }
    const Constants sun_constants = shadow_this_frame ? shadow_constants : Constants{};
    const bool clear_black = replacing && !black_cleared;
    black_cleared |= clear_black;
    EffectPass::Mark(bounce.lights ? 23 : bounce.path ? 19 : use_rays ? 16 : 1,
                     bounce.lights ? "path traced bounce with sampled lights"
                     : bounce.path ? "path traced bounce"
                     : use_rays    ? "ray traced bounce"
                                   : "indirect light");
    scheduler.RecordCrumb(
        {.name = "SSGI"},
        [params, init_previous = !history_valid, width, height, half_width,
         half_height, color_view, depth_view, albedo_view = has_albedo ? albedo_view : *geo.view,
         ao_view = has_ao ? ao_view : *geo.view,
         normal_view = has_normal ? normal_view : *geo.view,
         normal_rows = has_normal && camera.valid ? camera.view : Identity,
         normal_amount = has_normal && camera.valid ? normal_amount : 0.0f,
         geo_image = vk::Image(geo.image), geo_view = *geo.view,
         cur_image = vk::Image(light[current].image), cur_view = *light[current].view,
         old_image = vk::Image(light[current ^ 1].image), old_view = *light[current ^ 1].view,
         filtered_image = std::array{vk::Image(filtered[0].image), vk::Image(filtered[1].image)},
         filtered_view = std::array{*filtered[0].view, *filtered[1].view},
         prep_pipeline = *prep.pipeline, prep_layout = *prep.layout,
         gather_pipeline = use_rays ? *gather_ray.pipeline : *gather.pipeline,
         gather_layout = use_rays ? *gather_ray.layout : *gather.layout, use_rays,
         scene = rt_shadow.Scene(), motion, light_words = std::move(light_words),
         light_handle = light_buffer ? light_buffer->Handle() : vk::Buffer{},
         sky_words = std::move(sky_words), sky_handle = sky_buffer ? sky_buffer->Handle() : vk::Buffer{},
         sun_constants, group_view = group_view ? group_view : *geo.view, replacing, clear_black,
         black_image = vk::Image(black.image), denoising, steady_history,
         steady_image = denoising ? vk::Image(steady[current].image) : vk::Image{},
         steady_view = denoising ? *steady[current].view : vk::ImageView{},
         steady_prev_image = denoising ? vk::Image(steady[current ^ 1].image) : vk::Image{},
         steady_prev_view = denoising ? *steady[current ^ 1].view : vk::ImageView{},
         firefly_pipeline = *replace_firefly.pipeline, firefly_layout = *replace_firefly.layout,
         atrous_pipeline = *replace_atrous.pipeline, atrous_layout = *replace_atrous.layout,
         stable_pipeline = *replace_stable.pipeline, stable_layout = *replace_stable.layout,
         denoise_pipeline = *denoise.pipeline, denoise_layout = *denoise.layout,
         composite_pipeline = *composite.pipeline, composite_layout = *composite.layout,
         guard_handle = guard_buffer->Handle()](vk::CommandBuffer cmdbuf) mutable {
            if (!light_words.empty()) {
                const vk::MemoryBarrier2 reads_done{
                    .srcStageMask = Compute,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderRead,
                    .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                };
                cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &reads_done});
                cmdbuf.updateBuffer(light_handle, 0, light_words.size() * sizeof(u32), light_words.data());
            }
            if (!sky_words.empty()) {
                const vk::MemoryBarrier2 reads_done{
                    .srcStageMask = Compute,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderRead,
                    .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                };
                cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &reads_done});
                cmdbuf.updateBuffer(sky_handle, 0, sky_words.size() * sizeof(u32), sky_words.data());
            }
            if (clear_black) {
                const vk::ImageMemoryBarrier2 to_transfer{
                    .srcStageMask = AllCommands,
                    .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .oldLayout = vk::ImageLayout::eUndefined,
                    .newLayout = vk::ImageLayout::eGeneral,
                    .image = black_image,
                    .subresourceRange = ColorRange,
                };
                cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_transfer});
                cmdbuf.clearColorImage(black_image, vk::ImageLayout::eGeneral,
                                       vk::ClearColorValue{std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}}, ColorRange);
            }
            BeforeCompute(cmdbuf);
            std::array<vk::ImageMemoryBarrier2, 7> barriers{
                ToGeneral(geo_image), ToGeneral(cur_image), ToGeneral(filtered_image[0]),
                ToGeneral(filtered_image[1])};
            u32 barrier_count = 4;
            if (init_previous) {
                barriers[barrier_count++] = ToGeneral(old_image);
            }
            if (denoising) {
                barriers[barrier_count++] = ToGeneral(steady_image);
                if ((steady_history & PtReplace::HistoryStable) == 0u) {
                    barriers[barrier_count++] = ToGeneral(steady_prev_image);
                }
            }
            cmdbuf.pipelineBarrier2(
                {.imageMemoryBarrierCount = barrier_count, .pImageMemoryBarriers = barriers.data()});

            const auto run = [&](vk::Pipeline pipeline, vk::PipelineLayout layout,
                                 std::span<const vk::WriteDescriptorSet> writes, u32 groups_x,
                                 u32 groups_y) {
                cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
                cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
                cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(Params),
                                     &params);
                cmdbuf.dispatch(groups_x, groups_y, 1);
            };
            const u32 full_x = (width + 7) / 8, full_y = (height + 7) / 8;
            const u32 half_x = (half_width + 7) / 8, half_y = (half_height + 7) / 8;
            {
                const std::array infos{Info(depth_view), Info(geo_view), Info(normal_view)};
                const std::array writes{Write(0, SampledImage, &infos[0]),
                                        Write(1, StorageImage, &infos[1]),
                                        Write(2, SampledImage, &infos[2])};

                const auto reproject = params.reproject;
                std::memcpy(params.reproject.data(), normal_rows.data(), sizeof(normal_rows));
                params.step_size = normal_amount;
                run(prep_pipeline, prep_layout, writes, full_x, full_y);
                params.reproject = reproject;
                params.step_size = 1.0f;
            }
            BetweenPasses(cmdbuf);
            {
                const std::array infos{Info(geo_view), Info(color_view), Info(old_view),
                                       Info(cur_view), Info(albedo_view)};
                const std::array writes{Write(0, SampledImage, &infos[0]),
                                        Write(1, SampledImage, &infos[1]),
                                        Write(2, SampledImage, &infos[2]),
                                        Write(3, StorageImage, &infos[3]),
                                        Write(4, SampledImage, &infos[4])};
                if (use_rays) {
                    const vk::WriteDescriptorSetAccelerationStructureKHR scene_info{
                        .accelerationStructureCount = 1, .pAccelerationStructures = &scene};
                    const auto motion_info = Info(motion.view ? motion.view : geo_view);
                    const auto motion_barrier = [&](vk::ImageLayout from, vk::ImageLayout to,
                                                    vk::PipelineStageFlags2 src,
                                                    vk::AccessFlags2 src_access,
                                                    vk::PipelineStageFlags2 dst,
                                                    vk::AccessFlags2 dst_access) {
                        const vk::ImageMemoryBarrier2 barrier{
                            .srcStageMask = src,
                            .srcAccessMask = src_access,
                            .dstStageMask = dst,
                            .dstAccessMask = dst_access,
                            .oldLayout = from,
                            .newLayout = to,
                            .image = motion.image,
                            .subresourceRange = ColorRange,
                        };
                        cmdbuf.pipelineBarrier2(
                            {.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier});
                    };
                    if (motion.image) {
                        motion_barrier(motion.layout, vk::ImageLayout::eGeneral,
                                       vk::PipelineStageFlagBits2::eAllCommands,
                                       vk::AccessFlagBits2::eMemoryWrite,
                                       vk::PipelineStageFlagBits2::eComputeShader,
                                       vk::AccessFlagBits2::eShaderRead);
                    }
                    const vk::DescriptorBufferInfo light_info{light_handle, 0, LightBufferBytes};
                    const vk::DescriptorBufferInfo sky_info{sky_handle, 0, SkyTableBytes};
                    const vk::DescriptorBufferInfo shadow_info =
                        sun_constants.buffer ? vk::DescriptorBufferInfo{sun_constants.buffer, sun_constants.offset,
                                                                        sun_constants.range}
                                             : sky_info;
                    const auto group_info = Info(group_view);
                    const std::array ray_writes{
                        writes[0], writes[1], writes[2], writes[3], writes[4],
                        vk::WriteDescriptorSet{
                            .pNext = &scene_info,
                            .dstBinding = 5,
                            .descriptorCount = 1,
                            .descriptorType = vk::DescriptorType::eAccelerationStructureKHR},
                        Write(6, SampledImage, &motion_info),
                        vk::WriteDescriptorSet{.dstBinding = 7,
                                               .descriptorCount = 1,
                                               .descriptorType = StorageBuffer,
                                               .pBufferInfo = &light_info},
                        vk::WriteDescriptorSet{.dstBinding = 8,
                                               .descriptorCount = 1,
                                               .descriptorType = StorageBuffer,
                                               .pBufferInfo = &shadow_info},
                        vk::WriteDescriptorSet{.dstBinding = 9,
                                               .descriptorCount = 1,
                                               .descriptorType = StorageBuffer,
                                               .pBufferInfo = &sky_info},
                        Write(10, SampledImage, &group_info)};
                    run(gather_pipeline, gather_layout, ray_writes, half_x, half_y);
                    if (motion.image) {
                        motion_barrier(vk::ImageLayout::eGeneral, motion.layout,
                                       vk::PipelineStageFlagBits2::eComputeShader,
                                       vk::AccessFlagBits2::eShaderRead,
                                       vk::PipelineStageFlagBits2::eAllCommands,
                                       vk::AccessFlagBits2::eMemoryRead |
                                           vk::AccessFlagBits2::eMemoryWrite);
                    }
                } else {
                    run(gather_pipeline, gather_layout, writes, half_x, half_y);
                }
            }
            BetweenPasses(cmdbuf);
            vk::ImageView result_view = cur_view;
            if (denoising) {
                const auto filter = [&](vk::Pipeline pipeline, vk::PipelineLayout layout, vk::ImageView src,
                                        vk::ImageView dst) {
                    const std::array infos{Info(geo_view), Info(src), Info(dst)};
                    const std::array writes{Write(0, SampledImage, &infos[0]), Write(1, SampledImage, &infos[1]),
                                            Write(2, StorageImage, &infos[2])};
                    run(pipeline, layout, writes, half_x, half_y);
                    BetweenPasses(cmdbuf);
                };
                params.step_size = 1.0f;
                filter(firefly_pipeline, firefly_layout, cur_view, filtered_view[0]);
                for (int i = 0; i < PtReplace::AtrousPasses; ++i) {
                    params.step_size = float(PtReplace::AtrousSpacing(i));
                    filter(atrous_pipeline, atrous_layout, filtered_view[std::size_t(i & 1)],
                           filtered_view[std::size_t((i + 1) & 1)]);
                }
                params.step_size = 1.0f;
                const u32 own_history = params.history;
                params.history = steady_history;
                const std::array infos{Info(geo_view), Info(filtered_view[std::size_t(PtReplace::AtrousPasses & 1)]),
                                       Info(steady_prev_view), Info(steady_view)};
                const std::array writes{Write(0, SampledImage, &infos[0]), Write(1, SampledImage, &infos[1]),
                                        Write(2, SampledImage, &infos[2]), Write(3, StorageImage, &infos[3])};
                run(stable_pipeline, stable_layout, writes, half_x, half_y);
                params.history = own_history;
                result_view = steady_view;
            } else {
                const u32 denoise_passes = use_rays ? 3u : 2u;
                for (u32 i = 0; i < denoise_passes; ++i) {
                    params.step_size = float(1u << i);
                    const std::array infos{Info(geo_view),
                                           Info(i == 0 ? cur_view : filtered_view[(i - 1) & 1]),
                                           Info(filtered_view[i & 1])};
                    const std::array writes{Write(0, SampledImage, &infos[0]),
                                            Write(1, SampledImage, &infos[1]),
                                            Write(2, StorageImage, &infos[2])};
                    run(denoise_pipeline, denoise_layout, writes, half_x, half_y);
                    BetweenPasses(cmdbuf);
                }
                result_view = filtered_view[(denoise_passes - 1) & 1];
            }
            if (!replacing) {
                const std::array infos{Info(geo_view), Info(result_view), Info(color_view),
                                       Info(albedo_view), Info(ao_view)};
                const vk::DescriptorBufferInfo guard_info{guard_handle, 0, GuardBytes};
                const std::array writes{Write(0, SampledImage, &infos[0]),
                                        Write(1, SampledImage, &infos[1]),
                                        Write(2, StorageImage, &infos[2]),
                                        Write(3, SampledImage, &infos[3]),
                                        Write(4, SampledImage, &infos[4]),
                                        vk::WriteDescriptorSet{.dstBinding = 5,
                                                               .descriptorCount = 1,
                                                               .descriptorType = StorageBuffer,
                                                               .pBufferInfo = &guard_info}};
                run(composite_pipeline, composite_layout, writes, full_x, full_y);
            }
            AfterCompute(cmdbuf);
        });
    replace_ready = replacing;
    steady_valid = denoising;
    if (replacing) {
        replace_view = denoising ? *steady[current].view : *filtered[(3u - 1u) & 1u].view;
        replace_width = width;
        replace_height = height;
    }
    history_valid = true;
    prev_view = camera.view;
    prev_proj = {proj[0], proj[1]};
    prev_jitter = jitter;
    prev_camera_valid = camera.valid;
    ++frame;
}

}
