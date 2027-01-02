// SPDX-License-Identifier: GPL-3.0-or-later

#include "video_core/renderer_vulkan/vk_point_shadow.h"
#include "engine/image_holders.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "bbport_settings.h"
#include "common/assert.h"
#include "lantern_switches.h"
#include "video_core/host_shaders/point_shadow_comp.h"
#include "video_core/host_shaders/point_shadow_ray_comp.h"
#include "video_core/host_shaders/point_shadow_f16_comp.h"
#include "video_core/host_shaders/point_shadow_ray_f16_comp.h"
#include "video_core/renderer_vulkan/path_light_rules.h"
#include "video_core/renderer_vulkan/path_trace_rules.h"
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
struct Push {
    u32 first_light;
    u32 frame_index;
    std::array<float, 2> size;
    float length_m;
    float thickness_m;
    float strength;
    float fade_start_m;
    float fade_end_m;
    u32 light_count;
    u32 steps;
    float bias_m;
    std::array<s32, 4> rect;
};
static_assert(sizeof(Push) == 64);

constexpr auto Compute = vk::PipelineStageFlagBits2::eComputeShader;
constexpr vk::ImageSubresourceRange ColorRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
constexpr auto TargetFormat = vk::Format::eB10G11R11UfloatPack32;
constexpr auto WideTargetFormat = vk::Format::eR16G16B16A16Sfloat;
constexpr u32 ConstantWords = 16, LightWords = 16;
constexpr u32 DataWords = 64 * 1024;
constexpr u32 UpdateWords = 16 * 1024;
constexpr u32 WholeImageBatches = 4;
constexpr u32 TileWords = 8;
constexpr auto HistoryFormat = vk::Format::eR16G16B16A16Sfloat;
constexpr u32 HistoryRead = 1, HistoryWrite = 2, HistoryEveryFrame = 4;
constexpr std::size_t GameLightsPerBatch = 64;
constexpr u32 GameLightsPick = 2;
constexpr u32 ProofEvery = 300;

std::array<float, 16> Invert(const u32* words, bool& ok) {
    std::array<double, 32> t{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            t[r * 8 + c] = std::bit_cast<float>(words[r * 4 + c]);
        }
        t[r * 8 + 4 + r] = 1.0;
    }
    ok = false;
    std::array<float, 16> out{};
    for (int p = 0; p < 4; ++p) {
        int best = p;
        for (int r = p + 1; r < 4; ++r) {
            if (std::abs(t[r * 8 + p]) > std::abs(t[best * 8 + p])) {
                best = r;
            }
        }
        if (std::abs(t[best * 8 + p]) < 1e-12) {
            return out;
        }
        for (int c = 0; c < 8; ++c) {
            std::swap(t[p * 8 + c], t[best * 8 + c]);
        }
        const double scale = 1.0 / t[p * 8 + p];
        for (int c = 0; c < 8; ++c) {
            t[p * 8 + c] *= scale;
        }
        for (int r = 0; r < 4; ++r) {
            if (r != p) {
                const double f = t[r * 8 + p];
                for (int c = 0; c < 8; ++c) {
                    t[r * 8 + c] -= f * t[p * 8 + c];
                }
            }
        }
    }
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            out[r * 4 + c] = float(t[r * 8 + 4 + c]);
        }
    }
    ok = std::ranges::all_of(out, [](float v) { return std::isfinite(v); });
    return out;
}

std::array<float, 12> Multiply(const std::array<float, 12>& a, const std::array<float, 12>& b) {
    std::array<float, 12> out{};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c) {
            float sum = c == 3 ? a[r * 4 + 3] : 0.0f;
            for (int k = 0; k < 3; ++k) {
                sum += a[r * 4 + k] * b[k * 4 + c];
            }
            out[r * 4 + c] = sum;
        }
    }
    return out;
}

bool Overlaps(const std::array<s32, 4>& a, const std::array<s32, 4>& b) {
    return a[0] < b[2] && b[0] < a[2] && a[1] < b[3] && b[1] < a[3];
}
}

PointShadow::PointShadow(const Instance& instance_, Scheduler& scheduler_,
                         VideoCore::TextureCache& texture_cache_, Runtime& runtime_,
                         SceneTargets& scene_targets_, CameraMotion& camera_motion_,
                         RtShadow& rt_shadow_)
    : instance{instance_}, scheduler{scheduler_}, texture_cache{texture_cache_},
      runtime{runtime_}, scene_targets{scene_targets_}, rt_shadow{rt_shadow_},
      camera_motion{camera_motion_} {
    fade_start_m = fade_end_m * 0.6f;
    if (const char* env = std::getenv("LANTERN_RT_LAMPS_EXACT"); env && env[0] == '1') {
        lamp_pick = 0;
        lamps_exact = true;
    }
    if (const char* env = std::getenv("LANTERN_RT_LAMP_REUSE"); env && env[0] == '0') {
        lamp_reuse = false;
    }
    respect_game_shadow = Lantern::Switches::Get().rt_light_shadows != 0;
    list_every_tile = Lantern::Switches::Get().rt_list_every_tile != 0;
    path_direct = Lantern::Switches::Get().rt_path_direct != 0;
    path_soft = Lantern::Switches::Get().rt_path_soft_lamps != 0;
    std::printf("Ray traced lamps with the game's light list: %s\n",
                list_every_tile ? "the list fills every lamp tile and lights are weighted by the game's falloff "
                                  "(LANTERN_RT_LIST_EVERY_TILE=1)"
                                : "the list fills only tiles of unrecognised lamp shaders (LANTERN_RT_LIST_EVERY_TILE=0)");
    std::printf("Ray traced light shadows: %s\n",
                respect_game_shadow
                    ? "the game's flag (LANTERN_RT_LIGHT_SHADOWS=1): a light from the game's list casts a traced shadow "
                      "only when the game marks it as shadowed (+0xb1 with +0x94 > 0); =0 makes every listed light cast"
                    : "every light (LANTERN_RT_LIGHT_SHADOWS=0): every light from the game's list casts a traced "
                      "shadow, whatever the game's flag says");
}

bool PointShadow::Ready() {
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

bool PointShadow::ReadyBase() {
    using enum vk::DescriptorType;
    const bool made =
        instance.GetPhysicalDevice().getFeatures().shaderStorageImageExtendedFormats &&
        EffectPass::StorageFormat(instance, TargetFormat) &&
        EffectPass::CreateSampler(instance, sampler, vk::Filter::eNearest) &&
        EffectPass::Create(instance, set_layout, layout, pipeline,
                           {eStorageBuffer, eCombinedImageSampler, eStorageImage, eStorageImage,
                            eStorageImage, eStorageImage},
                           sizeof(Push), POINT_SHADOW_COMP, "Point shadows", true);
    if (!made) {
        failed = true;
        std::printf("Point shadows: off - this GPU cannot run the pass\n");
        return false;
    }
    light_data = std::make_unique<VideoCore::Buffer>(
        instance, 0, DataWords * sizeof(u32), VideoCore::MemoryType::DeviceLocal, "Point shadow lights");
    if (!EffectPass::StorageFormat(instance, WideTargetFormat) ||
        !EffectPass::Create(instance, set_layout16, layout16, pipeline16,
                            {eStorageBuffer, eCombinedImageSampler, eStorageImage, eStorageImage,
                             eStorageImage, eStorageImage},
                            sizeof(Push), POINT_SHADOW_F16_COMP, "Point shadows (FP16 light)", true)) {
        std::printf("Point shadows: FP16 light targets unsupported on this GPU; those light draws are skipped\n");
    }
    return true;
}

void PointShadow::ReadyRays() {
    if (ray_pipeline || !rt_shadow.Capturing() || rays_tried == rt_shadow.Generation()) {
        return;
    }
    rays_tried = rt_shadow.Generation();
    using enum vk::DescriptorType;
    const u32 ray_mask = rt_shadow.LampRayMask();
    const vk::SpecializationMapEntry mask_entry{0, 0, sizeof(ray_mask)};
    const vk::SpecializationInfo mask_info{1, &mask_entry, sizeof(ray_mask), &ray_mask};
    if (!EffectPass::Create(instance, ray_set_layout, ray_layout, ray_pipeline,
                            {eStorageBuffer, eCombinedImageSampler, eStorageImage, eStorageImage,
                             eStorageImage, eStorageImage, eAccelerationStructureKHR, eStorageImage,
                             eStorageImage},
                            sizeof(Push), POINT_SHADOW_RAY_COMP, "Ray traced lamps", true,
                            ray_mask != 0xffu ? &mask_info : nullptr)) {
        std::printf("Ray traced lamps: off - the pass could not be made\n");
    }
    if (ray_pipeline && pipeline16 &&
        !EffectPass::Create(instance, ray_set_layout16, ray_layout16, ray_pipeline16,
                            {eStorageBuffer, eCombinedImageSampler, eStorageImage, eStorageImage,
                             eStorageImage, eStorageImage, eAccelerationStructureKHR, eStorageImage,
                             eStorageImage},
                            sizeof(Push), POINT_SHADOW_RAY_F16_COMP, "Ray traced lamps (FP16 light)", true,
                            ray_mask != 0xffu ? &mask_info : nullptr)) {
        std::printf("Ray traced lamps: FP16 light targets use the screen-space pass\n");
    }
}

PointShadow::~PointShadow() = default;

bool PointShadow::EnsureImage(OwnImage& own, u32 width, u32 height, vk::Format format,
                              const char* name) {
    if (own.image && own.width == width && own.height == height && own.format == format) {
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
        .usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferDst,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    SetObjectName(device, vk::Image(own.image), name);
    own.view = Check<"create point shadow snapshot view">(device.createImageViewUnique({
        .image = vk::Image(own.image),
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange = ColorRange,
    }));
    own.width = width;
    own.height = height;
    own.format = format;
    return true;
}

bool PointShadow::EnsureHistory(u32 slot, u32 width, u32 height) {
    auto& pair = history[slot];
    if (pair[0].image && pair[0].width == width && pair[0].height == height) {
        return true;
    }
    if (!EffectPass::HasRoom(instance, 2ull * 8 * width * height)) {
        return false;
    }
    for (int i = 0; i < 2; ++i) {
        EnsureImage(pair[i], width, height, HistoryFormat,
                    slot == 0 ? "Ray traced lamp history" : "Ray traced lamp history, later batch");
        history_laid_out[slot][i] = false;
    }
    history_fresh[slot] = false;
    return true;
}

void PointShadow::OnFrameEnd() {
    ++frame_index;
    if (history_slots_written != 0) {
        history_index ^= 1u;
        last_view = pending_view;
        last_proj = pending_proj;
        last_valid = pending_valid;
    }
    for (u32 slot = 0; slot < HistorySlots; ++slot) {
        history_fresh[slot] = slot < history_slots_written;
    }
    history_slots_written = 0;
    if (batches != 0 && (!reported || frame_index % 1800 == 0)) {
        reported = true;
        std::printf("Point shadows: %u light tiles in %u batches this frame; %u draws between tiles "
                    "kept the batch, %u ended it (%08llx %08llx %08llx %08llx)\n",
                    frame_tiles, batches, kept_draws, ended_by_draws,
                    (unsigned long long)ending_hashes[0], (unsigned long long)ending_hashes[1],
                    (unsigned long long)ending_hashes[2], (unsigned long long)ending_hashes[3]);
        if (game_lights) {
            std::printf("Ray traced lamps from the game's light list: %zu lights in view this frame (nearest %.1f m), "
                        "%u added to batches, %u already in a tile, %u drawn by a tile elsewhere, %u outside the "
                        "unrecognised draws, %u over the limit of %zu a batch, %u torn reads; %u draws of "
                        "unrecognised lamp shaders kept (%08llx %08llx %08llx %08llx), %u dropped before any "
                        "known lamp; %llu rows, %u cells cut over %zu a light, %u lights cut for room, %u drawn "
                        "lights over %zu; %.3f ms this frame (max %.3f)\n",
                        game_placed.size(), game_nearest_m, game_count.added, game_count.matched,
                        game_count.elsewhere, game_count.outside, game_count.dropped, GameLightsPerBatch, game_torn,
                        unknown_draws, (unsigned long long)unknown_hashes[0], (unsigned long long)unknown_hashes[1],
                        (unsigned long long)unknown_hashes[2], (unsigned long long)unknown_hashes[3],
                        unknown_dropped, (unsigned long long)game_rows, game_count.cells_cut,
                        RtLamps::MaxCellsPerLight, game_room_cut, drawn.Truncated(), RtLamps::DrawnLights::Most,
                        double(game_ns_frame) / 1e6, double(std::max(game_ns_max, game_ns_frame)) / 1e6);
            game_ns_max = 0;
            if (proof_frames != 0) {
                std::printf("Game light list proof (%u sampled frames): %u of %u lamp-tile lights found in the game's "
                            "list at the same view position, median offset %.1f cm, median colour of the tile over "
                            "the list's %.3f (%zu compared); %u lamp-tile lights the game does not shadow lit without a ray\n",
                            proof_frames, proof.found, proof.tile_lights, double(proof.MedianMetres()) * 100.0,
                            double(proof.MedianColourRatio()), proof.colour_ratios.size(), game_unshadowed);
                game_unshadowed = 0;
                proof = {};
                proof_frames = 0;
            }
        }
    }
    if (frame_index % 1800 == 0 && (skipped_draws != skips_reported || mixed_flushes != mixed_reported)) {
        std::printf("Point shadows: %llu light draws skipped so far; %llu batches drew into full-size light "
                    "targets over the reduced depth\n",
                    static_cast<unsigned long long>(skipped_draws), static_cast<unsigned long long>(mixed_flushes));
        skips_reported = skipped_draws;
        mixed_reported = mixed_flushes;
    }
    if (game_lights) {
        drawn.Roll();
    }
    if (direct_on && listed_count.added + listed_count.drawn_here + listed_count.drawn_before != 0 &&
        frame_index % 1800 == 0) {
        std::printf("Path traced direct light: this frame %u listed lights added once each over their whole reach, "
                    "%u drawn by a tile of the same batch, %u drawn by a tile this frame or the last, %u already "
                    "added by an earlier batch, %u over the limit; %u added lights held to the brightest lamp of "
                    "their batch (%llu so far)\n",
                    listed_count.added, listed_count.drawn_here, listed_count.drawn_before, listed_count.already,
                    listed_count.dropped, listed_count.bounded, static_cast<unsigned long long>(listed_bounded_total));
    }
    listed_count = {};
    listed_this_frame.clear();
    FollowGameLights();
    game_ns_max = std::max(game_ns_max, game_ns_frame);
    game_ns_frame = 0;
    game_rows = 0;
    game_room_cut = 0;
    game_count = {};
    game_torn = 0;
    unknown_dropped = 0;
    unknown_draws = 0;
    unknown_hashes = {};
    frame_constants_valid = false;
    if (frame_tiles != tiles_logged && frame_index - tiles_logged_frame >= 120) {
        std::printf("Point shadows: %u light tiles this frame (was %u), %llu light draws skipped so far\n",
                    frame_tiles, tiles_logged, static_cast<unsigned long long>(skipped_draws));
        tiles_logged = frame_tiles;
        tiles_logged_frame = frame_index;
    }
    tally.tiles += frame_tiles;
    tally.batches += batches;
    ++tally.frames;
    ReportTally();
    batches = 0;
    frame_tiles = 0;
    kept_draws = 0;
    ended_by_draws = 0;
    ending_hashes = {};
}

void PointShadow::ReportTally() {
    constexpr auto Every = std::chrono::seconds(5);
    const auto now = std::chrono::steady_clock::now();
    if (now - tally_start < Every || tally.frames == 0) {
        return;
    }
    const double f = double(tally.frames);
    const bool rays = rt_shadow.Capturing();
    std::printf("Ray traced lamps (5 s): %s; a frame %.1f lamp tiles, %.1f lights from the game's tiles, %.1f added "
                "from the game's light list (list %s, %s), %.1f unrecognised lamp draws (%s), %.1f batches, %.1f "
                "traced; shadows %s\n",
                rays ? "on, traced shadows" : "off, screen-space only", double(tally.tiles) / f,
                double(tally.lights) / f, double(tally.listed) / f, game_lights ? "on" : "off",
                list_every_tile ? "every tile" : "unrecognised tiles only", double(tally.unrecognised) / f,
                game_lights ? "lit from the list" : "no shadow without the list", double(tally.batches) / f,
                double(tally.ray_batches) / f,
                respect_game_shadow ? "only for lights the game shadows (LANTERN_RT_LIGHT_SHADOWS=1)"
                                    : "for every light (LANTERN_RT_LIGHT_SHADOWS=0)");
    tally = {};
    tally_start = now;
}

std::array<VAddr, 2> PointShadow::PendingAddresses() const {
    std::array<VAddr, 2> out{};
    for (int i = 0; i < 2; ++i) {
        if (pending[i]) {
            if (const auto* image = texture_cache.TryGetImage(pending[i], pending_uid[i])) {
                out[i] = image->info.guest_address;
            }
        }
    }
    return out;
}

void PointShadow::FollowGameLights() {
    const auto& settings = BbSettings::Get();
    const bool wanted =
        rt_shadow.Capturing() &&
        PathTrace::GameLights(settings.rt_game_lights.load(std::memory_order_relaxed),
                              settings.effects[BbSettings::EffectPathTracing].load(std::memory_order_relaxed),
                              settings.path_tracing_blocked);
    if (wanted == game_lights) {
        return;
    }
    game_lights = wanted;
    frame_constants_valid = false;
    if (!lamps_exact) {
        lamp_pick = game_lights ? GameLightsPick : 1;
    }
    std::printf("Ray traced lamps from the game's light list: %s\n", game_lights ? "on" : "off");
}

void PointShadow::Ended(u64 hash) {
    if (tiles.empty()) {
        return;
    }
    ++ended_by_draws;
    for (u64& slot : ending_hashes) {
        if (slot == hash) {
            return;
        }
        if (slot == 0) {
            slot = hash;
            return;
        }
    }
}

void PointShadow::Drop() {
    tiles.clear();
    cone_records.clear();
    pending[0] = pending[1] = {};
    merged = false;
    history_fresh.fill(false);
}

void PointShadow::OnLightDraw(VideoCore::ImageId color0, VideoCore::ImageId color1,
                              const Inputs& inputs) {
    const bool unknown = inputs.count == 0;
    tally.unrecognised += unknown ? 1 : 0;
    if (unknown && game_lights && !frame_constants_valid) {
        if (tiles.empty() || data.size() < ConstantWords) {
            ++unknown_dropped;
            return;
        }
        std::copy_n(data.begin(), ConstantWords, frame_constants.begin());
        frame_constants_valid = true;
    }
    if (failed || !color0 || !color1 ||
        (unknown ? !game_lights || !frame_constants_valid : !inputs.constants || !inputs.lights) ||
        (!BbSettings::Get().effects[BbSettings::EffectPointShadows].load(
             std::memory_order_relaxed) &&
         !rt_shadow.Wanted()) ||
        !Ready()) {
        return;
    }
    const auto depth_id = camera_motion.Depth();
    if (!depth_id) {
        return;
    }
    const bool reduced_depth = scene_targets.Reduced() &&
                               scene_targets.Eligible(texture_cache.GetImage(depth_id));
    const std::array ids{color0, color1};
    std::array<VideoCore::Image*, 2> targets{};
    std::array<bool, 2> eligible{};
    for (int i = 0; i < 2; ++i) {
        targets[i] = &texture_cache.GetImage(ids[i]);
        eligible[i] = reduced_depth && scene_targets.Eligible(*targets[i]);
    }
    const bool reduced = RtLamps::ProxyTargets(reduced_depth, eligible[0], eligible[1]);
    for (int i = 0; i < 2; ++i) {
        const auto& info = targets[i]->info;
        if (eligible[0] != eligible[1] ||
            !RtLamps::LightTargetUsable(info.pixel_format == targets[0]->info.pixel_format &&
                                            (info.pixel_format == TargetFormat ||
                                             (info.pixel_format == WideTargetFormat && pipeline16)),
                                        reduced,
                                        bool(targets[i]->usage_flags & vk::ImageUsageFlagBits::eStorage),
                                        bool(targets[i]->usage_flags & vk::ImageUsageFlagBits::eTransferSrc)) ||
            info.size.width != targets[0]->info.size.width ||
            info.size.height != targets[0]->info.size.height) {
            ++skipped_draws;
            if (skipped_draws == 1) {
                std::printf("Point shadows: light draw skipped, target %d is format %d %ux%u usage 0x%x "
                            "against %ux%u, reduced depth %d, proxies %d/%d; point shadows stay on and the "
                            "count is in the summary line\n",
                            i, static_cast<int>(info.pixel_format), info.size.width, info.size.height,
                            static_cast<u32>(targets[i]->usage_flags), targets[0]->info.size.width,
                            targets[0]->info.size.height, reduced_depth ? 1 : 0, eligible[0] ? 1 : 0,
                            eligible[1] ? 1 : 0);
            }
            if (!tiles.empty()) {
                Flush(false);
            }
            return;
        }
    }
    u32 width = targets[0]->info.size.width, height = targets[0]->info.size.height;
    if (reduced) {
        const auto size = scene_targets.ProxySize(*targets[0]);
        width = size.width;
        height = size.height;
    }
    const s32 x0 = std::clamp(inputs.tile.offset.x, 0, s32(width));
    const s32 y0 = std::clamp(inputs.tile.offset.y, 0, s32(height));
    const s32 x1 = std::clamp(inputs.tile.offset.x + s32(inputs.tile.extent.width), x0, s32(width));
    const s32 y1 = std::clamp(inputs.tile.offset.y + s32(inputs.tile.extent.height), y0, s32(height));
    if (x0 == x1 || y0 == y1) {
        return;
    }
    const std::array<s32, 4> rect{x0, y0, x1, y1};
    const u32 words = inputs.count * LightWords;
    if (game_lights && !unknown) {
        std::copy_n(inputs.constants, ConstantWords, frame_constants.begin());
        frame_constants_valid = true;
    }
    if (unknown) {
        ++unknown_draws;
        for (u64& slot : unknown_hashes) {
            if (slot == inputs.shader || slot == 0) {
                slot = inputs.shader;
                break;
            }
        }
    }
    const auto add_lights = [&] {
        if (inputs.stride == LightWords && !inputs.radius_in_w) {
            data.insert(data.end(), inputs.lights, inputs.lights + words);
        } else {
            const std::size_t at = data.size();
            data.resize(at + words);
            RtLamps::Normalize(inputs.lights, {inputs.count, inputs.stride, inputs.radius_in_w}, data.data() + at,
                               &cone_records, at);
        }
        ++frame_tiles;
        tally.lights += inputs.count;
    };
    if (!tiles.empty()) {
        const bool same_targets = pending[0] == color0 && pending[1] == color1 &&
                                  pending_uid[0] == targets[0]->image_uid &&
                                  pending_uid[1] == targets[1]->image_uid;
        const bool room = data.size() + words + TileWords * (tiles.size() + 1) <= DataWords;
        if (same_targets && (merged || !one_tile_batches) && room) {
            if (tiles.back().rect == rect && tiles.back().unknown == unknown) {
                tiles.back().count += inputs.count;
                add_lights();
                return;
            }
            if (merged ||
                std::ranges::none_of(tiles, [&](const Tile& t) { return Overlaps(t.rect, rect); })) {
                tiles.push_back({rect, u32(data.size()), inputs.count, unknown});
                add_lights();
                return;
            }
        }
        Flush(false);
        if (failed) {
            return;
        }
    }
    static bool printed = false;
    if (!printed) {
        printed = true;
        std::printf("Point shadows: %ux%u, length %.2f m, thickness %.2f m, strength %.2f, "
                    "%u steps, first tile %dx%d\n",
                    width, height, length_m, thickness_m, strength, steps, x1 - x0, y1 - y0);
    }

    const vk::Format light_format = targets[0]->info.pixel_format;
    const u64 texel_bytes = light_format == WideTargetFormat ? 8 : 4;
    if ((!snapshot[0].image || snapshot[0].width != width || snapshot[0].height != height ||
         snapshot[0].format != light_format) &&
        !EffectPass::HasRoom(instance, 2ull * texel_bytes * width * height)) {
        failed = true;
        std::printf("Point shadows: off - not enough video memory\n");
        return;
    }
    scheduler.EndRendering();
    for (auto& own : snapshot) {
        EnsureImage(own, width, height, light_format, "Point shadow snapshot");
    }
    VideoCore::ImageViewInfo target_info;
    target_info.format = light_format;
    std::array<vk::Image, 2> src{};
    vk::ImageLayout src_layout = vk::ImageLayout::eTransferSrcOptimal;
    if (reduced) {
        src_layout = vk::ImageLayout::eGeneral;
        for (int i = 0; i < 2; ++i) {
            const auto proxy = scene_targets.Read(ids[i], target_info, vk::PipelineStageFlagBits2::eCopy,
                                                  vk::AccessFlagBits2::eTransferRead);
            if (!(proxy.usage & vk::ImageUsageFlagBits::eStorage) ||
                !(proxy.usage & vk::ImageUsageFlagBits::eTransferSrc)) {
                failed = true;
                scene_targets.Attachment(ids[0], target_info);
                scene_targets.Attachment(ids[1], target_info);
                std::printf("Point shadows: the reduced light targets cannot be used; off\n");
                return;
            }
            src[i] = proxy.image;
        }
    } else {
        for (auto* target : targets) {
            runtime.Transit(target, vk::ImageLayout::eTransferSrcOptimal,
                            vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferRead);
        }
        runtime.FlushBarriers();
        src = {targets[0]->GetImage(), targets[1]->GetImage()};
    }
    merged = (light_format == WideTargetFormat ? bool(ray_pipeline16) : bool(ray_pipeline)) && rt_shadow.Wanted();
    one_tile_batches = ++batches > WholeImageBatches;
    const std::array<s32, 4> copied = one_tile_batches && !merged
                                          ? rect
                                          : std::array<s32, 4>{0, 0, s32(width), s32(height)};
    const std::array<vk::Image, 2> dst{vk::Image(snapshot[0].image),
                                       vk::Image(snapshot[1].image)};
    EffectPass::Mark(5, "point shadow snapshots");
    scheduler.RecordCrumb({.name = "Point shadows snapshot"},
                          [src, dst, copied, src_layout](vk::CommandBuffer cmdbuf) {
        std::array<vk::ImageMemoryBarrier2, 2> to_dst;
        for (int i = 0; i < 2; ++i) {
            to_dst[i] = {
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryRead |
                                 vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst[i],
                .subresourceRange = ColorRange,
            };
        }
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 2, .pImageMemoryBarriers = to_dst.data()});
        const vk::ImageCopy region{
            .srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .srcOffset = {copied[0], copied[1], 0},
            .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
            .dstOffset = {copied[0], copied[1], 0},
            .extent = {u32(copied[2] - copied[0]), u32(copied[3] - copied[1]), 1},
        };
        for (int i = 0; i < 2; ++i) {
            cmdbuf.copyImage(src[i], src_layout, dst[i],
                             vk::ImageLayout::eTransferDstOptimal, region);
        }
        std::array<vk::ImageMemoryBarrier2, 2> to_general;
        for (int i = 0; i < 2; ++i) {
            to_general[i] = to_dst[i];
            to_general[i].srcStageMask = vk::PipelineStageFlagBits2::eCopy;
            to_general[i].srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
            to_general[i].dstStageMask = Compute;
            to_general[i].dstAccessMask = vk::AccessFlagBits2::eShaderRead;
            to_general[i].oldLayout = vk::ImageLayout::eTransferDstOptimal;
            to_general[i].newLayout = vk::ImageLayout::eGeneral;
        }
        cmdbuf.pipelineBarrier2(
            {.imageMemoryBarrierCount = 2, .pImageMemoryBarriers = to_general.data()});
    });
    if (reduced) {
        scene_targets.Attachment(ids[0], target_info);
        scene_targets.Attachment(ids[1], target_info);
    } else {
        for (auto* target : targets) {
            runtime.Transit(target, vk::ImageLayout::eColorAttachmentOptimal,
                            vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                            vk::AccessFlagBits2::eColorAttachmentWrite |
                                vk::AccessFlagBits2::eColorAttachmentRead);
        }
        runtime.FlushBarriers();
    }

    pending[0] = color0;
    pending[1] = color1;
    pending_uid = {targets[0]->image_uid, targets[1]->image_uid};
    const u32* constants = unknown ? frame_constants.data() : inputs.constants;
    data.assign(constants, constants + ConstantWords);
    cone_records.clear();
    tiles.push_back({rect, u32(data.size()), inputs.count, unknown});
    add_lights();
}

void PointShadow::RefreshGameLights(u32 width, u32 height) {
    game_frame = frame_index;
    std::vector<RtLamps::WorldLight> read;
    u64 stamp = 0;
    if (RtLamps::SharedFeed().Read(read, stamp)) {
        game_world = std::move(read);
        game_stamp = stamp;
    } else {
        ++game_torn;
    }
    game_placed.clear();
    game_nearest_m = 0.0f;
    const auto now = u64(std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now().time_since_epoch())
                             .count());
    const auto camera = camera_motion.PassMatrices();
    bool ok = false;
    const auto proj = Invert(data.data(), ok);
    if (camera.valid) {
        RtLamps::SharedCameraHint().Store({camera.inv_view[3], camera.inv_view[7], camera.inv_view[11]});
    }
    if (!ok || !camera.valid || !RtLamps::Fresh(game_stamp, now)) {
        return;
    }
    game_placed = RtLamps::FrameLights(game_world, camera.view, proj, width, height, respect_game_shadow);
    float nearest = 0.0f;
    for (const auto& light : game_placed) {
        const float x = RtLamps::Word(light.record, 0), y = RtLamps::Word(light.record, 1),
                    z = RtLamps::Word(light.record, 2);
        const float d = std::sqrt(x * x + y * y + z * z);
        nearest = nearest == 0.0f ? d : std::min(nearest, d);
    }
    game_nearest_m = nearest;
}

void PointShadow::AddGameLights(std::vector<Tile>& batch, u32 width, u32 height, bool direct) {
    const auto start = std::chrono::steady_clock::now();
    const auto spent = [&] {
        game_ns_frame += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now() - start)
                                 .count());
    };
    if (game_frame != frame_index) {
        RefreshGameLights(width, height);
    }
    const auto camera = camera_motion.PassMatrices();
    if (batch.empty() || !camera.valid) {
        spent();
        return;
    }
    std::vector<RtLamps::Rect> unknown;
    std::vector<RtLamps::Drawn> tile_lights;
    for (const Tile& tile : batch) {
        const RtLamps::Rect rect{tile.rect[0], tile.rect[1], tile.rect[2], tile.rect[3]};
        if (tile.unknown || list_every_tile) {
            unknown.push_back(rect);
        }
        for (u32 k = 0; k < tile.count; ++k) {
            const std::size_t at = std::size_t(tile.first_light) + std::size_t(k) * LightWords;
            if (at + LightWords <= data.size()) {
                RtLamps::Drawn drawn_light{{}, rect};
                std::copy_n(data.begin() + std::ptrdiff_t(at), LightWords, drawn_light.record.begin());
                tile_lights.push_back(drawn_light);
            }
        }
    }
    if (frame_index % ProofEvery == 0 && !game_placed.empty()) {
        std::vector<RtLamps::Record> known;
        for (const Tile& tile : batch) {
            for (u32 k = 0; !tile.unknown && k < tile.count; ++k) {
                const std::size_t at = std::size_t(tile.first_light) + std::size_t(k) * LightWords;
                if (at + LightWords <= data.size()) {
                    RtLamps::Record record{};
                    std::copy_n(data.begin() + std::ptrdiff_t(at), LightWords, record.begin());
                    known.push_back(record);
                }
            }
        }
        proof.Add(RtLamps::ProveList(known, game_placed));
        if (proof_frame != frame_index) {
            proof_frame = frame_index;
            ++proof_frames;
        }
    }
    std::vector<RtLamps::Lamp> added;
    if (PathLight::ListedWholeReach(direct, list_every_tile) && !game_placed.empty()) {
        PathLight::ListedCount step{};
        added = PathLight::ListedOnce(game_placed, tile_lights, drawn,
                                      direct ? std::span<const std::array<float, 3>>(listed_this_frame)
                                             : std::span<const std::array<float, 3>>{},
                                      camera.inv_view, GameLightsPerBatch, step);
        listed_count.moving += step.moving;
        listed_count.drawn_here += step.drawn_here;
        listed_count.drawn_before += step.drawn_before;
        listed_count.already += step.already;
        listed_count.dark += step.dark;
        listed_count.added += step.added;
        listed_count.dropped += step.dropped;
        listed_count.bounded += step.bounded;
        listed_bounded_total += step.bounded;
        game_count.added += step.added;
        game_count.matched += step.drawn_here;
        game_count.elsewhere += step.drawn_before;
        game_count.outside += step.moving + step.dark;
        game_count.dropped += step.dropped;
        game_count.cells += step.added;
    } else if (!game_placed.empty() && !unknown.empty()) {
        added = RtLamps::ForBatch(game_placed, tile_lights, drawn, camera.inv_view, unknown,
                                  GameLightsPerBatch, game_count);
    }
    if (respect_game_shadow) {
        for (const RtLamps::Placed& light : game_placed) {
            if (light.record[RtLamps::NoShadowAt] != RtLamps::NoShadowMark) {
                continue;
            }
            for (const Tile& tile : batch) {
                for (u32 k = 0; !tile.unknown && k < tile.count; ++k) {
                    const std::size_t at = std::size_t(tile.first_light) + std::size_t(k) * LightWords;
                    if (at + LightWords > data.size()) {
                        continue;
                    }
                    RtLamps::Record record{};
                    std::copy_n(data.begin() + std::ptrdiff_t(at), LightWords, record.begin());
                    if (RtLamps::SameLight(light.record, record, light.tolerance)) {
                        data[at + RtLamps::NoShadowAt] = RtLamps::NoShadowMark;
                        ++game_unshadowed;
                    }
                }
            }
        }
    }
    for (const auto& tile_light : tile_lights) {
        drawn.Add(RtLamps::ViewToWorld(camera.inv_view, tile_light.record), tile_light.rect);
    }
    for (std::size_t i = 0; i < added.size(); ++i) {
        const auto& light = added[i];
        const std::size_t rows = batch.size() + light.cells.size();
        if (data.size() + LightWords + TileWords * rows + 32 > DataWords) {
            game_room_cut += u32(added.size() - i);
            break;
        }
        const u32 first = u32(data.size());
        ++tally.listed;
        data.insert(data.end(), light.record.begin(), light.record.end());
        if (direct) {
            listed_this_frame.push_back(RtLamps::ViewToWorld(camera.inv_view, light.record).position);
        }
        for (const auto& cell : light.cells) {
            batch.push_back({{cell.x0, cell.y0, cell.x1, cell.y1}, first, 1, false, true});
            ++game_rows;
        }
    }
    spent();
}

void PointShadow::ProbeCone(const RtLamps::ConeRecord& cone, const std::vector<u32>& words) {
    if (cones_logged >= MaxConesLogged) {
        return;
    }
    RtLamps::Record record;
    std::copy_n(words.begin() + std::ptrdiff_t(cone.record), LightWords, record.begin());
    const std::array<float, 3> at{RtLamps::Word(record, 0), RtLamps::Word(record, 1), RtLamps::Word(record, 2)};
    const auto camera = camera_motion.PassMatrices();
    const auto world = RtLamps::ViewToWorld(camera.inv_view, record);
    const std::array<s32, 3> key{s32(std::lround(world.position[0] * 10.0f)), s32(std::lround(world.position[1] * 10.0f)),
                                 s32(std::lround(world.position[2] * 10.0f))};
    if (std::ranges::find(cones_seen, key) != cones_seen.end()) {
        return;
    }
    cones_seen.push_back(key);
    ++cones_logged;
    const auto probe = RtLamps::ProbeCone(cone.matrix, at);
    std::printf("Ray traced lamps: spot at view (%.2f, %.2f, %.2f), world (%.2f, %.2f, %.2f); cone q at the spot "
                "(%.3f, %.3f, %.3f, %.3f), 1 m along its axis (%.2f, %.2f, %.2f) (%.3f, %.3f, %.3f, %.3f), %s\n",
                at[0], at[1], at[2], world.position[0], world.position[1], world.position[2], probe.apex[0],
                probe.apex[1], probe.apex[2], probe.apex[3], probe.axis[0], probe.axis[1], probe.axis[2],
                probe.ahead[0], probe.ahead[1], probe.ahead[2], probe.ahead[3],
                !probe.valid ? "no axis"
                : RtLamps::InCone(cone.matrix, {at[0] + probe.axis[0], at[1] + probe.axis[1], at[2] + probe.axis[2]})
                    ? "inside"
                    : "OUTSIDE");
}

void PointShadow::Flush(bool animate_noise) {
    if (tiles.empty()) {
        return;
    }
    const auto ids = pending;
    const auto uids = pending_uid;
    auto batch = std::move(tiles);
    tiles.clear();
    auto cones = std::move(cone_records);
    cone_records.clear();
    pending[0] = pending[1] = {};
    const auto depth_id = camera_motion.Depth();
    if (!depth_id) {
        return;
    }
    auto* depth_ptr = texture_cache.TryGetImage(depth_id, 0);
    auto* target0 = texture_cache.TryGetImage(ids[0], uids[0]);
    auto* target1 = texture_cache.TryGetImage(ids[1], uids[1]);
    if (!depth_ptr || !target0 || !target1) {
        return;
    }
    auto& depth = *depth_ptr;
    std::array<VideoCore::Image*, 2> targets{target0, target1};
    const bool reduced_depth = scene_targets.Reduced() && scene_targets.Eligible(depth);
    const bool reduced = RtLamps::ProxyTargets(reduced_depth, scene_targets.Eligible(*targets[0]),
                                               scene_targets.Eligible(*targets[1]));
    u32 width = targets[0]->info.size.width, height = targets[0]->info.size.height;
    if (reduced) {
        const auto size = scene_targets.ProxySize(*targets[0]);
        width = size.width;
        height = size.height;
    }
    const vk::Format light_format = targets[0]->info.pixel_format;
    const bool wide = light_format == WideTargetFormat;
    if (snapshot[0].width != width || snapshot[0].height != height || snapshot[0].format != light_format ||
        (wide && !pipeline16)) {
        return;
    }

    scheduler.EndRendering();
    const bool batch_merged = merged;
    merged = false;
    const bool use_rays = (wide ? bool(ray_pipeline16) : bool(ray_pipeline)) && rt_shadow.PrepareScene();
    const auto& settings = BbSettings::Get();
    const bool direct = PathLight::DirectWanted(
        path_direct,
        PathTrace::On(settings.effects[BbSettings::EffectPathTracing].load(std::memory_order_relaxed),
                      settings.path_tracing_blocked),
        use_rays, game_lights);
    const int quality = BbSettings::PathQuality(settings.rt_path_quality.load(std::memory_order_relaxed));
    const auto lamp_trace = PathLight::LampTraceFor(direct, lamp_pick, path_soft, quality);
    if (!use_rays &&
        (batch_merged ||
         !BbSettings::Get().effects[BbSettings::EffectPointShadows].load(std::memory_order_relaxed))) {
        return;
    }
    std::array<s32, 4> covered{s32(width), s32(height), 0, 0};
    u32 table = 0;
    if (use_rays) {
        for (const auto& cone : cones) {
            if (cone.record + LightWords <= data.size() && data.size() + cone.matrix.size() <= DataWords) {
                data[cone.record + RtLamps::ConeAt] = u32(data.size());
                data.insert(data.end(), cone.matrix.begin(), cone.matrix.end());
                ProbeCone(cone, data);
            }
        }
        if (game_lights) {
            AddGameLights(batch, width, height, direct);
        }
        table = u32(data.size());
        for (const Tile& tile : batch) {
            covered = {std::min(covered[0], tile.rect[0]), std::min(covered[1], tile.rect[1]),
                       std::max(covered[2], tile.rect[2]), std::max(covered[3], tile.rect[3])};
            data.insert(data.end(), {u32(tile.rect[0]), u32(tile.rect[1]), u32(tile.rect[2]),
                                     u32(tile.rect[3]), tile.first_light, tile.count, tile.from_list ? 1u : 0u, 0u});
            static_assert(RtLamps::TileFromListAt == 6);
        }
        if (data.size() > DataWords || covered[0] >= covered[2] || covered[1] >= covered[3]) {
            data.clear();
            return;
        }
        if (!EnsureHistory(0, width, height)) {
            data.clear();
            return;
        }
    }
    u32 slot = HistorySlots;
    if (use_rays && lamp_reuse && history_slots_written < HistorySlots &&
        EnsureHistory(history_slots_written, width, height)) {
        slot = history_slots_written;
    }
    u32 history_at = 0;
    bool clear_history = false;
    std::array<bool, 2> lay_out{};
    if (slot < HistorySlots) {
        const auto camera = camera_motion.PassMatrices();
        bool ok = false;
        const auto proj = Invert(data.data(), ok);
        u32 flags = lamp_reuse ? HistoryWrite : 0u;
        if (lamp_reuse && lamp_trace.every_frame) {
            flags |= HistoryEveryFrame;
        }
        if (lamp_reuse && history_fresh[slot] && last_valid && camera.valid && ok) {
            flags |= HistoryRead;
        }
        history_at = u32(data.size());
        data.push_back(flags);
        data.push_back(frame_index);
        constexpr std::array<float, 12> Identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
        const auto reproject = (flags & HistoryRead) ? Multiply(last_view, camera.inv_view) : Identity;
        for (const float v : reproject) {
            data.push_back(std::bit_cast<u32>(v));
        }
        for (const float v : last_proj) {
            data.push_back(std::bit_cast<u32>(v));
        }
        if (data.size() > DataWords) {
            data.clear();
            return;
        }
        if (slot == 0) {
            pending_view = camera.view;
            pending_proj = proj;
            pending_valid = camera.valid && ok;
        }
        ++history_slots_written;
        clear_history = true;
    }
    const u32 bound = slot < HistorySlots ? slot : 0;
    if (use_rays) {
        lay_out = {!history_laid_out[bound][0], !history_laid_out[bound][1]};
        history_laid_out[bound] = {true, true};
    }
    auto& pair = history[bound];
    const vk::ImageView history_prev = use_rays ? *pair[history_index ^ 1u].view : vk::ImageView{};
    const vk::ImageView history_cur = use_rays ? *pair[history_index].view : vk::ImageView{};
    const vk::Image history_cur_image = use_rays ? vk::Image(pair[history_index].image) : vk::Image{};
    const std::array<vk::Image, 2> history_images{
        use_rays ? vk::Image(pair[0].image) : vk::Image{},
        use_rays ? vk::Image(pair[1].image) : vk::Image{}};
    const auto device = instance.GetDevice();
    std::array<vk::ImageView, 2> target_views;
    vk::ImageView depth_view{};
    if (reduced) {
        VideoCore::ImageViewInfo target_info, depth_info;
        target_info.format = light_format;
        depth_info.format = depth.info.pixel_format;
        for (int i = 0; i < 2; ++i) {
            target_views[i] = scene_targets
                                  .Read(ids[i], target_info, Compute,
                                        vk::AccessFlagBits2::eShaderRead |
                                            vk::AccessFlagBits2::eShaderWrite)
                                  .view;
        }
        depth_view = scene_targets.Read(depth_id, depth_info).view;
    } else {
        for (int i = 0; i < 2; ++i) {
            target_views[i] = Check<"create point shadow target view">(device.createImageView({
                .image = targets[i]->GetImage(),
                .viewType = vk::ImageViewType::e2D,
                .format = light_format,
                .subresourceRange = ColorRange,
            }));
        }
        vk::ImageView own_depth{};
        if (reduced_depth) {
            VideoCore::ImageViewInfo depth_info;
            depth_info.format = depth.info.pixel_format;
            depth_view = scene_targets.Read(depth_id, depth_info).view;
            ++mixed_flushes;
        } else {
            own_depth = Check<"create point shadow depth view">(device.createImageView({
                .image = depth.GetImage(),
                .viewType = vk::ImageViewType::e2D,
                .format = depth.info.pixel_format,
                .subresourceRange = {vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1},
            }));
            depth_view = own_depth;
        }
        scheduler.DeferOperation([device, target_views, own_depth] {
            device.destroyImageView(target_views[0]);
            device.destroyImageView(target_views[1]);
            if (own_depth) {
                device.destroyImageView(own_depth);
            }
        });
        for (auto* target : targets) {
            runtime.Transit(target, vk::ImageLayout::eGeneral, Compute,
                            vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);
        }
        if (!reduced_depth) {
            runtime.Transit(&depth, vk::ImageLayout::eGeneral, Compute, vk::AccessFlagBits2::eShaderRead);
        }
        runtime.FlushBarriers();
    }

    if (use_rays && lamp_trace.soft != soft_on) {
        soft_on = lamp_trace.soft;
        if (soft_on) {
            std::printf("Path traced lamp shadows: soft, every lamp a %.0f cm sphere sampled once a pixel a frame and "
                        "blended over frames (LANTERN_RT_PATH_SOFT_LAMPS=1)\n",
                        double(PathLight::SoftLampRadiusMetres) * 100.0);
        } else {
            const char* why = PathLight::SoftLampsOff(path_soft, direct, quality);
            std::printf("Path traced lamp shadows: hard, %s\n", why ? why : "unknown");
        }
    }
    if (use_rays && direct && quality != quality_on) {
        quality_on = quality;
        std::printf("Path tracing quality: %s (LANTERN_RT_PATH_QUALITY=%d), lamp shadows %s\n",
                    PathLight::QualityName(quality), quality,
                    lamp_trace.pick == 0     ? "trace every lamp every frame"
                    : lamp_trace.every_frame ? "trace the strongest lamps and one picked from the rest every frame"
                                             : "trace as ray tracing does, still blocks refreshed one frame in four");
    }
    if (use_rays && direct != direct_on) {
        direct_on = direct;
        BbSettings::MarkPathPart(BbSettings::Get().path_parts, BbSettings::PathPartDirect, direct);
        if (direct) {
            std::printf("Path traced direct light: on, lamps the game's tiles draw keep their colour with traced "
                        "shadows and lights from the game's list that no tile draws add their own light "
                        "(LANTERN_RT_PATH_DIRECT=1)\n");
        } else {
            const char* why = PathLight::DirectOff(
                path_direct,
                PathTrace::On(settings.effects[BbSettings::EffectPathTracing].load(std::memory_order_relaxed),
                              settings.path_tracing_blocked),
                use_rays, game_lights);
            std::printf("Path traced direct light: off, %s; traced lamp shadows only\n", why ? why : "unknown");
        }
    }
    Push push{
        .first_light = 0,
        .frame_index = animate_noise ? frame_index : 0u,
        .size = {float(width), float(height)},
        .length_m = use_rays ? std::bit_cast<float>(history_at) : length_m,
        .thickness_m = thickness_m,
        .strength = use_rays ? 1.0f : strength,
        .fade_start_m = use_rays ? 60.0f : fade_start_m,
        .fade_end_m = use_rays ? 100.0f : fade_end_m,
        .light_count = 0,
        .steps = use_rays ? PathLight::LampSteps(lamp_trace) | (game_lights && list_every_tile ? RtLamps::GameWeightBit : 0u) |
                                (direct ? RtLamps::DirectBit : 0u)
                          : steps,
        .bias_m = bias_m,
        .rect = {},
    };
    EffectPass::Mark(direct ? 21 : use_rays ? 15 : 6,
                     direct ? "path traced direct light" : use_rays ? "ray traced lamps" : "point shadows");
    tally.ray_batches += use_rays ? 1 : 0;
    scheduler.RecordCrumb(
        {.name = "Point shadows"},
        [push, target_views, depth_view, sampler = *sampler, snap0 = *snapshot[0].view,
         snap1 = *snapshot[1].view, batch = std::move(batch), words = std::move(data),
         buffer = light_data->Handle(),
         pipeline = use_rays ? (wide ? *ray_pipeline16 : *ray_pipeline) : (wide ? *pipeline16 : *pipeline),
         layout = use_rays ? (wide ? *ray_layout16 : *ray_layout) : (wide ? *layout16 : *layout), use_rays, scene = rt_shadow.Scene(), covered,
         table, tile_count = u32(batch.size()), history_prev, history_cur, history_cur_image,
         history_images, lay_out, clear_history](vk::CommandBuffer cmdbuf) mutable {
            for (int i = 0; i < 2; ++i) {
                if (!lay_out[i]) {
                    continue;
                }
                const vk::ImageMemoryBarrier2 to_general{
                    .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                    .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                    .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                    .oldLayout = vk::ImageLayout::eUndefined,
                    .newLayout = vk::ImageLayout::eGeneral,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = history_images[i],
                    .subresourceRange = ColorRange,
                };
                cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_general});
            }
            const vk::MemoryBarrier2 to_transfer{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryRead,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite};
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &to_transfer});
            if (clear_history) {
                const vk::MemoryBarrier2 history_free{
                    .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                    .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .dstAccessMask = vk::AccessFlagBits2::eTransferWrite};
                cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &history_free});
                const vk::ClearColorValue zero{std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f}};
                cmdbuf.clearColorImage(history_cur_image, vk::ImageLayout::eGeneral, zero, ColorRange);
            }
            for (u32 at = 0; at < words.size(); at += UpdateWords) {
                const u32 count = std::min<u32>(UpdateWords, u32(words.size()) - at);
                cmdbuf.updateBuffer(buffer, at * sizeof(u32), count * sizeof(u32), words.data() + at);
            }
            const vk::MemoryBarrier2 before{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = Compute,
                .dstAccessMask = vk::AccessFlagBits2::eShaderRead |
                                 vk::AccessFlagBits2::eShaderWrite};
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
            const vk::DescriptorBufferInfo lights{buffer, 0, words.size() * sizeof(u32)};
            const vk::DescriptorImageInfo depth_info{sampler, depth_view,
                                                     vk::ImageLayout::eGeneral};
            const vk::DescriptorImageInfo cur0{{}, target_views[0], vk::ImageLayout::eGeneral};
            const vk::DescriptorImageInfo old0{{}, snap0, vk::ImageLayout::eGeneral};
            const vk::DescriptorImageInfo cur1{{}, target_views[1], vk::ImageLayout::eGeneral};
            const vk::DescriptorImageInfo old1{{}, snap1, vk::ImageLayout::eGeneral};
            const std::array<vk::WriteDescriptorSet, 6> writes{{
                {.dstBinding = 0, .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &lights},
                {.dstBinding = 1, .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                 .pImageInfo = &depth_info},
                {.dstBinding = 2, .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &cur0},
                {.dstBinding = 3, .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &old0},
                {.dstBinding = 4, .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &cur1},
                {.dstBinding = 5, .descriptorCount = 1,
                 .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &old1},
            }};
            const vk::WriteDescriptorSetAccelerationStructureKHR scene_info{
                .accelerationStructureCount = 1, .pAccelerationStructures = &scene};
            const vk::DescriptorImageInfo prev_info{{}, history_prev, vk::ImageLayout::eGeneral};
            const vk::DescriptorImageInfo cur_info{{}, history_cur, vk::ImageLayout::eGeneral};
            const std::array<vk::WriteDescriptorSet, 9> ray_writes{
                writes[0], writes[1], writes[2], writes[3], writes[4], writes[5],
                vk::WriteDescriptorSet{.pNext = &scene_info, .dstBinding = 6, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eAccelerationStructureKHR},
                vk::WriteDescriptorSet{.dstBinding = 7, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eStorageImage,
                                       .pImageInfo = &prev_info},
                vk::WriteDescriptorSet{.dstBinding = 8, .descriptorCount = 1,
                                       .descriptorType = vk::DescriptorType::eStorageImage,
                                       .pImageInfo = &cur_info}};
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
            if (use_rays) {
                cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, ray_writes);
            } else {
                cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
            }
            if (use_rays) {
                push.first_light = table;
                push.light_count = tile_count;
                push.rect = covered;
                cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(Push), &push);
                const u32 gx0 = u32(covered[0]) / 8, gy0 = u32(covered[1]) / 8;
                const u32 gx1 = (u32(covered[2]) + 7) / 8, gy1 = (u32(covered[3]) + 7) / 8;
                cmdbuf.dispatchBase(gx0, gy0, 0, gx1 - gx0, gy1 - gy0, 1);
                batch.clear();
            }
            for (const Tile& tile : batch) {
                push.first_light = tile.first_light;
                push.light_count = tile.count;
                push.rect = tile.rect;
                cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(Push),
                                     &push);
                const u32 gx0 = u32(tile.rect[0]) / 8, gy0 = u32(tile.rect[1]) / 8;
                const u32 gx1 = (u32(tile.rect[2]) + 7) / 8, gy1 = (u32(tile.rect[3]) + 7) / 8;
                cmdbuf.dispatchBase(gx0, gy0, 0, gx1 - gx0, gy1 - gy0, 1);
            }
            const vk::MemoryBarrier2 after{
                .srcStageMask = Compute,
                .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .dstAccessMask = vk::AccessFlagBits2::eMemoryRead |
                                 vk::AccessFlagBits2::eMemoryWrite};
            cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
        });
}

}

namespace Vulkan {

bool PointShadow::HoldsImage(const BbEngine::ImageHolders::Freed& freed, char* detail, std::size_t size) const {
    for (int i = 0; i < 2; ++i) {
        if (pending[i] && freed.IsSlot(pending[i].index, pending_uid[i])) {
            std::snprintf(detail, size, "pending light target %d slot %u uid %llu", i, pending[i].index,
                          static_cast<unsigned long long>(pending_uid[i]));
            return true;
        }
    }
    return false;
}

}
