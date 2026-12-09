// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <span>
#include "common/types.h"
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

class RtReflections {
public:
    RtReflections(const Instance& instance, Scheduler& scheduler, VideoCore::TextureCache& texture_cache,
                  Runtime& runtime, SceneTargets& scene_targets, CameraMotion& camera_motion, RtShadow& rt_shadow);
    ~RtReflections();

    struct Constants {
        vk::Buffer buffer;
        vk::DeviceSize offset = 0;
        vk::DeviceSize range = 0;
        u32 packed_offset = 0;
    };
    struct SsrInputs {
        Constants constants;
        vk::ImageView normals_view;
        vk::ImageView color_view;
        vk::ImageLayout normals_layout = vk::ImageLayout::eGeneral;
        vk::ImageLayout color_layout = vk::ImageLayout::eGeneral;
    };

    [[nodiscard]] bool Wanted() const;
    void OnGBufferDraw(VideoCore::ImageId depth, VideoCore::ImageId gloss, VideoCore::ImageId spec);
    void OnShadowConstants(const Constants& constants);
    void OnSsrDraw(VideoCore::ImageId ssr_target, const SsrInputs& inputs);
    void Flush(vk::ImageView ssr_full_result);
    [[nodiscard]] vk::ImageView Result() const;
    void OnFrameEnd();

    [[nodiscard]] bool WaterLog() const noexcept {
        return water_log;
    }
    [[nodiscard]] VideoCore::ImageId SsrTarget() const noexcept {
        return ssr_target;
    }
    struct WaterImage {
        VideoCore::ImageId id;
        u32 width = 0, height = 0;
        vk::Format format{};
    };
    struct WaterDraw {
        u64 hash = 0;
        u64 vertex_hash = 0;
        u32 mrt_mask = 0;
        bool depth_test = false;
        bool depth_write = false;
        bool blend = false;
        s32 ssr_slot = -1;
        u32 vs_buffers = 0;
        std::array<u32, 4> vs_buffer_sizes{};
    };
    void LogWaterDraw(const WaterDraw& draw, std::span<const WaterImage> images);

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
    struct Source {
        vk::ImageView view;
        u32 width = 0, height = 0;
    };

    bool Ready();
    bool EnsureImage(OwnImage& own, u32 width, u32 height, const char* name);
    vk::ImageView CachedView(const VideoCore::Image& image, vk::Format format, vk::ImageAspectFlags aspect);
    Source Sampled(VideoCore::ImageId id, bool reduced, vk::ImageAspectFlags aspect);
    void Skipped(const char* why);
    void ReportStart();

    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::TextureCache& texture_cache;
    Runtime& runtime;
    SceneTargets& scene_targets;
    CameraMotion& camera_motion;
    RtShadow& rt_shadow;

    Pass trace, resolve;
    vk::UniqueSampler nearest_sampler, linear_sampler;
    OwnImage raw;
    std::array<OwnImage, 2> history;
    bool pipelines_failed = false;
    bool memory_short_said = false;

    VideoCore::ImageId gbuffer_depth, gbuffer_gloss, gbuffer_spec;
    Constants shadow_constants;
    bool shadow_this_frame = false;
    VideoCore::ImageId ssr_target;
    SsrInputs ssr_inputs;
    bool ssr_pending = false;
    bool result_ready = false;
    bool history_valid = false;
    bool was_running = false;
    bool water_log = false;
    bool reported = false;
    u32 frame = 0;
    u32 current = 0;
    u32 skipped = 0;
    u64 last_skip_frame = 0;
    std::array<ViewEntry, 6> view_cache{};
    u64 view_uses = 0;
    std::array<u64, 32> water_logged{};
    u32 water_logged_count = 0;
};

}
