// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include "common/types.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/frame_probe_rules.h"
#include "video_core/renderer_vulkan/vk_common.h"
#include "video_core/texture_cache/image.h"

namespace VideoCore {
class TextureCache;
}

namespace Vulkan {

class Instance;
class Scheduler;
class Runtime;

class FrameProbe {
public:
    FrameProbe(const Instance& instance, Scheduler& scheduler, VideoCore::TextureCache& texture_cache,
               Runtime& runtime);
    ~FrameProbe();

    bool On() const {
        return on;
    }
    void ProbeView(vk::CommandBuffer cmdbuf, vk::ImageView view, u32 width, u32 height, bool hdr,
                   const std::string& name, const std::string& detail = {});
    void NoteTarget(VideoCore::ImageId id, u64 vs, u64 ps);
    void NoteTextures(VideoCore::ImageId id, std::string textures);
    void EndFrame(VideoCore::ImageId display);

private:
    static constexpr u32 Slots = 48;
    struct Probed {
        std::string name;
        bool hdr = false;
        u32 samples = 0;
        std::string detail;
    };
    struct Target {
        VideoCore::ImageId id;
        u64 vs = 0;
        u64 ps = 0;
        u32 draws = 0;
        std::string textures;
    };
    struct ViewEntry {
        vk::Image image{};
        u64 uid = 0;
        vk::Format format{};
        vk::ImageView view{};
        u64 last_use = 0;
    };
    bool Ready();
    void Begin(vk::CommandBuffer cmdbuf);
    void ProbeImage(const Target& target, const std::string& name);
    void Report();
    vk::ImageView ViewOf(const VideoCore::Image& image);

    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::TextureCache& texture_cache;
    Runtime& runtime;
    bool on = false;
    bool tried = false;
    bool failed = false;
    bool begun = false;
    u64 frame = 0;
    std::unique_ptr<VideoCore::Buffer> buffer;
    vk::UniqueDescriptorSetLayout set_layout;
    vk::UniquePipelineLayout layout;
    vk::UniquePipeline pipeline;
    std::array<std::vector<Probed>, FrameProbeRules::Sets> probed;
    std::vector<Target> targets;
    std::map<std::string, u32> state;
    std::map<std::string, u32> episode;
    std::array<ViewEntry, 32> views{};
    u64 view_uses = 0;
    u32 report_frames = 0;
};

}
