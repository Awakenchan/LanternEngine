// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <memory>
#include <span>
#include <vector>
#include "common/types.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/rt_lamp_rules.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/image.h"

namespace VideoCore {
class TextureCache;
}

namespace Vulkan {
class CameraMotion;
class Instance;
class RtShadow;
class Runtime;
class SceneTargets;
class Scheduler;

class ScreenSpaceGI {
public:
    ScreenSpaceGI(const Instance& instance, Scheduler& scheduler,
                  VideoCore::TextureCache& texture_cache, Runtime& runtime,
                  SceneTargets& scene_targets, CameraMotion& camera_motion, RtShadow& rt_shadow);
    ~ScreenSpaceGI();

    void OnOpaqueScene(VideoCore::ImageId color, VideoCore::ImageId depth,
                       std::array<float, 2> jitter, std::span<const RtLamps::Placed> lights);

    void OnGBufferDraw(VideoCore::ImageId depth, VideoCore::ImageId albedo,
                       VideoCore::ImageId normal, VideoCore::ImageId group = {});

    struct Constants {
        vk::Buffer buffer;
        vk::DeviceSize offset = 0;
        vk::DeviceSize range = 0;
        u32 packed_offset = 0;
    };
    void OnShadowConstants(const Constants& constants);
    [[nodiscard]] bool ReplaceWanted() const;
    void OnFogTable(std::span<const float> words);
    struct ReplaceViews {
        vk::ImageView ambient;
        vk::ImageView black;
    };
    [[nodiscard]] ReplaceViews ReplaceAmbient(std::size_t composite_images);

    void OnAoDraw(VideoCore::ImageId ao);

    void OnFrameEnd();

private:
    struct OwnImage {
        VideoCore::UniqueImage image;
        vk::UniqueImageView view;
        u32 width = 0, height = 0;
    };
    struct Pass {
        vk::UniqueDescriptorSetLayout set_layout;
        vk::UniquePipelineLayout layout;
        vk::UniquePipeline pipeline;
    };
    struct ViewEntry {
        vk::Image image;
        u64 uid = 0;
        vk::Format format{};
        vk::ImageAspectFlags aspect{};
        vk::ImageView view;
        u64 last_use = 0;
    };

    bool Ready();
    bool CreatePass(Pass& pass, std::initializer_list<vk::DescriptorType> types,
                    std::span<const u32> code, const char* name);

    bool EnsureImage(OwnImage& image, u32 width, u32 height, vk::Format format, const char* name,
                     vk::ImageUsageFlags extra_usage = {});
    vk::ImageView CachedView(const VideoCore::Image& image, vk::Format format,
                             vk::ImageAspectFlags aspect);

    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::TextureCache& texture_cache;
    Runtime& runtime;
    SceneTargets& scene_targets;
    RtShadow& rt_shadow;
    CameraMotion& camera_motion;

    Pass prep, gather, gather_ray, denoise, composite;
    Pass replace_firefly, replace_atrous, replace_stable;
    bool replace_denoise_ready = false;
    bool replace_denoise_tried = false;
    std::array<OwnImage, 2> steady;
    bool steady_valid = false;
    OwnImage geo;
    std::array<OwnImage, 2> light;
    std::array<OwnImage, 2> filtered;
    std::array<float, 12> prev_view{};
    std::array<float, 2> prev_proj{};
    std::array<float, 2> prev_jitter{};
    bool prev_camera_valid = false;
    u32 frame = 0;
    bool done_this_frame = false;
    bool history_valid = false;
    bool failed = false;
    bool tried = false;
    u32 rays_tried = 0;
    bool ReadyBase();
    void ReadyRays();
    bool bounce_motion = false;
    bool bounce_lights_option = true;
    bool more_rays_option = true;
    bool bounce_lights = false;
    std::unique_ptr<VideoCore::Buffer> light_buffer;
    bool path_mode = false;
    bool path_more_rays = false;
    bool motion_stats = false;
    u32 motion_frames = 0, motion_missing = 0, motion_reported = 0;
    VideoCore::ImageId gbuffer_depth, gbuffer_albedo, gbuffer_normal;
    VideoCore::ImageId ao_image;
    std::array<ViewEntry, 4> view_cache{};
    bool replace_option = false;
    bool replace_on = false;
    bool replace_ready = false;
    bool replace_said = false;
    u32 replace_width = 0, replace_height = 0;
    u32 replace_swaps = 0;
    vk::ImageView replace_view{};
    OwnImage black;
    bool black_cleared = false;
    VideoCore::ImageId gbuffer_group;
    Constants shadow_constants{};
    bool shadow_this_frame = false;
    std::vector<float> fog_words;
    std::unique_ptr<VideoCore::Buffer> sky_buffer;
    std::unique_ptr<VideoCore::Buffer> guard_buffer;
    u32 guard_seen = 0, guard_window = 0, guard_frames = 0;
    u64 guard_total = 0;
    void ReadGuard();
    u64 view_uses = 0;
};

}
