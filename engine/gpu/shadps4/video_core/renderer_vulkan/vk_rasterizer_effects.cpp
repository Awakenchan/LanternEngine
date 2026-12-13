// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>

#include <fmt/format.h>

#include "bbport_settings.h"
#include <xxhash.h>

#include "core/memory.h"
#include "lantern_switches.h"
#include "video_core/renderer_vulkan/rt_lamp_rules.h"
#include "video_core/renderer_vulkan/rt_reflect_rules.h"
#include "video_core/renderer_vulkan/vk_effect_shaders.h"
#include "video_core/renderer_vulkan/pt_replace_rules.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_oom_fallback.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"

namespace Vulkan {

namespace {
constexpr u64 ShadowResolveHash = 0xf55643de;
constexpr u64 ShadowBlurHash = 0x11ffdfb5;
constexpr u64 HdrPostHash = 0xccbf44a6;
constexpr u64 DirectionalTableHash = 0xd92266b9;
constexpr u64 SceneTargetHash = 0x32e47788;
constexpr u64 PointGridVertexHash = 0x8747a367;

u32 PointLightCount(u64 hash) {
    return RtLamps::TileFamily(hash, false).count;
}

void TracedFog(VolumetricLight& fog, const ScreenSpaceGI& ssgi, RtShadow& rt) {
    const bool replace = ssgi.ReplaceWanted();
    const bool rays = replace && rt.Capturing() && rt.PrepareScene();
    fog.SetTracedScene(replace, rays ? rt.Scene() : vk::AccelerationStructureKHR{}, rt.Generation());
}

RtLamps::Family LampFamily(const GraphicsPipeline* pipeline, u64 hash, bool families, bool extended) {
    RtLamps::Family family = RtLamps::TileFamily(hash, families || extended);
    const bool claimed = hash == ShadowResolveHash || hash == ShadowBlurHash || hash == HdrPostHash ||
                         hash == DirectionalTableHash || hash == SceneTargetHash ||
                         hash == EffectShaders::SsaoHash || hash == EffectShaders::SsrHash ||
                         hash == EffectShaders::SsrCompositeHash || hash == EffectShaders::MotionBlurHash;
    if (!family.Lamp() && extended && !claimed && (pipeline->GetGraphicsKey().mrt_mask & 3) == 3 &&
        pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash == PointGridVertexHash) {
        family.unknown = true;
    }
    return family;
}

u32 PackedOffsets(const Shader::PushData& push) {
    static_assert(offsetof(Shader::PushData, buf_offsets) == 80);
    u32 word = 0;
    std::memcpy(&word, push.buf_offsets.data(), sizeof(word));
    return word;
}

u64 FragmentHash(const GraphicsPipeline* pipeline) {
    const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    return ps ? ps->pgm_hash : 0;
}

bool AnyWanted() {
    const auto& s = BbSettings::Get();
    for (const int effect : {BbSettings::EffectGi, BbSettings::EffectContactShadows,
                             BbSettings::EffectPcss, BbSettings::EffectVolumetricLight,
                             BbSettings::EffectPointFog, BbSettings::EffectPointShadows,
                             BbSettings::EffectRayTracing, BbSettings::EffectPathTracing}) {
        if (s.effects[effect].load(std::memory_order_relaxed)) {
            return true;
        }
    }
    return EffectShaders::GtaoActive() || EffectShaders::SsrActive();
}
}

void Rasterizer::EffectsOnFrameEnd() {
    OomFallback::OnFrameEnd();
    effects_wanted = AnyWanted();
    if (!effects_wanted) {
        point_shadow->Drop();
    }
    point_shadow->OnFrameEnd();
    FollowRayScene();
    rt_shadow->OnFrameEnd();
    ssgi->OnFrameEnd();
    ssr_temporal->OnFrameEnd();
    rt_reflections->OnFrameEnd();
}

void Rasterizer::FollowRayScene() {
    const auto& s = BbSettings::Get();
    const bool wanted = RtLive::SceneWanted(s.effects[BbSettings::EffectRayTracing].load(std::memory_order_relaxed),
                                            s.effects[BbSettings::EffectPathTracing].load(std::memory_order_relaxed),
                                            s.path_tracing_blocked);
    const u64 waits = pipeline_cache.TakeCaptureWaits();
    if (waits && !capture_waiting) {
        std::printf("Ray tracing: capture pipelines compiling, their draws use the plain pipelines until ready\n");
    } else if (!waits && capture_waiting) {
        std::printf("Ray tracing: capture pipelines ready\n");
    }
    capture_waiting = waits != 0;
    switch (RtLive::Next(rt_live, wanted, rt_shadow->Available(), pipeline_cache.CaptureReleased())) {
    case RtLive::Action::None:
        return;
    case RtLive::Action::Enable: {
        const bool on = rt_shadow->Enable();
        RtLive::Enabled(rt_live, on);
        pipeline_cache.SetPositionCapture(rt_shadow->Capturing());
        if (on) {
            return;
        }
        if (rt_live.retry_wait == RtLive::NoRetry) {
            std::printf("Ray tracing: could not be turned on %u times; tried again when it is turned off and on\n",
                        rt_live.failures);
        } else {
            std::printf("Ray tracing: could not be turned on (%u times), tried again after %u frames\n",
                        rt_live.failures, rt_live.retry_wait);
        }
        return;
    }
    case RtLive::Action::StopCapture:
        pipeline_cache.SetPositionCapture(false);
        RtLive::CaptureStopped(rt_live);
        return;
    case RtLive::Action::ResumeCapture:
        pipeline_cache.SetPositionCapture(true);
        RtLive::CaptureResumed(rt_live);
        return;
    case RtLive::Action::Disable:
        rt_shadow->Disable();
        RtLive::Disabled(rt_live);
        return;
    }
}

bool Rasterizer::BindCaptureAddresses(const GraphicsPipeline* pipeline) {
    const bool bound = rt_shadow->BindAddresses(pipeline->GetLayout(), pipeline->GetGraphicsKey().motion_vectors);
    if (RtLive::CaptureBindable(true, bound)) {
        return true;
    }
    if (std::has_single_bit(++capture_unbound)) {
        std::printf("Ray tracing: %llu capture draws left out, their capture set is gone\n",
                    static_cast<unsigned long long>(capture_unbound));
    }
    return false;
}

void Rasterizer::EffectsBeforeTargets(const GraphicsPipeline* pipeline) {
    if (!effects_wanted) {
        return;
    }
    const u64 hash = FragmentHash(pipeline);
    if (hash != EffectShaders::SsrHash) {
        ssr_temporal->Flush(upscaler->Jitter());
        rt_reflections->Flush(ssr_temporal->FullResult());
    }
    contact_shadow->Flush(hash == ShadowBlurHash);
    if (!LampFamily(pipeline, hash, rt_shadow->Wanted(), point_shadow->GameLights() && rt_shadow->Wanted()).Lamp()) {
        if (point_shadow->Pending()) {
            const auto& regs = Regs();
            const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
            const bool writes_color =
                pipeline->GetGraphicsKey().mrt_mask != 0 &&
                regs.color_control.mode != AmdGpu::ColorControl::OperationMode::Disable;
            const bool writes_depth =
                regs.depth_control.depth_enable && regs.depth_control.depth_write_enable;
            const auto lights = point_shadow->PendingAddresses();
            const auto is_light = [&](VAddr address) {
                return address != 0 && (address == lights[0] || address == lights[1]);
            };
            const u32 mrt = pipeline->GetGraphicsKey().mrt_mask;
            bool touches = !lights[0] || !lights[1] || (ps && ps->has_storage_images);
            for (u32 cb = 0; writes_color && !touches && cb < 8; ++cb) {
                touches = (mrt & (1u << cb)) && is_light(regs.color_buffers[cb].Address());
            }
            for (std::size_t i = 0; ps && !touches && i < ps->images.size(); ++i) {
                touches = is_light(ps->images[i].GetSharp(*ps).Address());
            }
            if (!writes_depth && !touches) {
                point_shadow->Kept();
                return;
            }
            point_shadow->Ended(hash);
        }
        const auto jitter = upscaler->Jitter();
        point_shadow->Flush(jitter[0] != 0.0f || jitter[1] != 0.0f);
    }
}

void Rasterizer::EffectsAfterTargets(const GraphicsPipeline* pipeline) {
    if (!effects_wanted) {
        return;
    }
    const auto& key = pipeline->GetGraphicsKey();
    if (std::popcount(key.mrt_mask) >= 5 && db_desc.first) {
        volumetric_light->Reset();
        ssgi->OnGBufferDraw(db_desc.first, cb_descs[2].first, cb_descs[0].first, cb_descs[3].first);
        rt_reflections->OnGBufferDraw(db_desc.first, cb_descs[1].first, cb_descs[3].first);
    }
    if (cb_descs[0].first && EffectShaders::GtaoActive() &&
        FragmentHash(pipeline) == EffectShaders::SsaoHash) {
        ssgi->OnAoDraw(cb_descs[0].first);
    }
}

void Rasterizer::EffectsBlendedScene() {
    if (effects_wanted) {
        ssgi->OnOpaqueScene(cb_descs[0].first, db_desc.first, upscaler->Jitter(), point_shadow->BounceLights());
    }
}

void Rasterizer::EffectsBeforeUpscaler(u64 compute_hash) {
    if (effects_wanted && compute_hash == upscaler->TriggerHash()) {
        const auto camera = camera_motion->PassMatrices();
        volumetric_light->SetCamera({camera.view, camera.inv_view, camera.valid});
        TracedFog(*volumetric_light, *ssgi, *rt_shadow);
        volumetric_light->Composite(upscaler->SceneColor(), "the upscaler");
    }
}

void Rasterizer::EffectsBeforeResources(const GraphicsPipeline* pipeline) {
    if (effects_wanted && FragmentHash(pipeline) == HdrPostHash) {
        const auto camera = camera_motion->PassMatrices();
        volumetric_light->SetCamera({camera.view, camera.inv_view, camera.valid});
        TracedFog(*volumetric_light, *ssgi, *rt_shadow);
        volumetric_light->Composite();
    }
}

void Rasterizer::EffectsCaptureDraw(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline,
                                    bool is_indexed, u32 index_offset) {
    auto& dc = Dc();
    const u32 mode = pipeline->GetGraphicsKey().motion_vectors;
    if (mode == Shader::MotionVectors::VertexBoth) {
        dc.push_data.motion_param &= 0xffffu;
    } else {
        dc.push_data.motion_param = 0;
    }
    if (!rt_shadow->Wanted() || !dc.motion_geometry) {
        return;
    }
    u64* const capture_clock = rt_shadow->CaptureClock();
    const auto capture_start =
        capture_clock ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
    const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    const auto& fetch = pipeline->GetFetchShader();
    u32 first_vertex = regs.index_offset, first_instance = 0;
    if (fetch) {
        if (first_vertex == 0 && fetch->vertex_offset_sgpr != -1) {
            first_vertex = vs.UserData()[fetch->vertex_offset_sgpr];
        }
        if (fetch->instance_offset_sgpr != -1) {
            first_instance = vs.UserData()[fetch->instance_offset_sgpr];
        }
    }
    const u32 index_size = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16 ? 2u : 4u;
    RtShadow::Draw draw{
        .shader = vs.pgm_hash,
        .geometry = dc.motion_geometry,
        .index_size = index_size,
        .index_count = regs.num_indices,
        .first_vertex = first_vertex,
        .first_instance = first_instance,
        .instances = regs.num_instances.NumInstances(),
        .restart = regs.enable_primitive_restart != 0,
        .strip = regs.primitive_type == AmdGpu::PrimitiveType::TriangleStrip,
        .triangles = regs.primitive_type == AmdGpu::PrimitiveType::TriangleStrip ||
                     regs.primitive_type == AmdGpu::PrimitiveType::TriangleList,
        .shadow_pass = !gbuffer_draw &&
                       regs.depth_buffer.Pitch() == regs.depth_buffer.Height() &&
                       regs.depth_buffer.Height() >= 1024,
        .camera_pass = gbuffer_draw,
        .solid = regs.depth_control.depth_write_enable != 0 && !regs.blend_control[0].enable,
        .alpha = ps && ps->has_discard,
        .screen_discard = ps && ps->discard_kind == Shader::DiscardKind::Screen,
    };
    if (fetch) {
        for (const auto& attribute : fetch->attributes) {
            if (attribute.semantic == 0) {
                draw.positions = attribute.GetSharp(vs).base_address;
                break;
            }
        }
    }
    if (is_indexed) {
        const VAddr address = regs.index_base_address.Address<VAddr>() + u64(index_offset) * index_size;
        const u64 bytes = u64(regs.num_indices) * index_size;
        if (address && memory->IsValidGpuMapping(address, 0) &&
            memory->ClampRangeSize(address, bytes) == bytes) {
            draw.indices = address;
        }
    }
    const bool rigid = rt_shadow->RigidWanted();
    draw.pose.known = rigid && (draw.camera_pass || draw.shadow_pass) && vs.images.empty() && !vs.has_readconst &&
                      !vs.uses_dma;
    for (const auto& resource : vs.buffers) {
        if (resource.IsSpecial()) {
            continue;
        }
        const auto buffer = resource.GetSharp(vs);
        const u32 size = buffer.GetSize();
        if (!buffer.Valid() || !memory->IsValidGpuMapping(buffer.base_address, 0) ||
            memory->ClampRangeSize(buffer.base_address, size) != size) {
            draw.pose.known = false;
            continue;
        }
        if (size == 864) {
            draw.constants = reinterpret_cast<const float*>(buffer.base_address);
            continue;
        }
        if (draw.pose.known) {
            if (size > RtRules::PaletteHashLimit ||
                buffer_cache.IsRegionGpuWrittenTracked(buffer.base_address, size)) {
                draw.pose.known = false;
            } else {
                draw.pose.hash = XXH3_64bits_withSeed(reinterpret_cast<const void*>(buffer.base_address), size,
                                                      draw.pose.hash ^ size);
            }
        }
        if (buffer.GetStride() == 16) {
            const auto role = Motion::ClassifyBuffer(size);
            if (role == Motion::BufferRole::Skeleton) {
                draw.skinned = true;
            } else if (role == Motion::BufferRole::SmallSkeleton) {
                draw.palette = XXH3_64bits_withSeed(reinterpret_cast<const void*>(buffer.base_address),
                                                    size, draw.palette);
                if (!draw.anchor) {
                    draw.anchor = reinterpret_cast<const float*>(buffer.base_address);
                }
            }
            if (rigid && role != Motion::BufferRole::Skeleton &&
                RtRules::PaletteBuffer(size, resource.only_const_reads)) {
                draw.bones.present = true;
                if (buffer_cache.IsRegionGpuWrittenTracked(buffer.base_address, size)) {
                    draw.bones.written = true;
                } else if (!RtRules::PaletteHashed(size)) {
                    draw.bones.pooled = true;
                } else {
                    draw.bones.hash = XXH3_64bits_withSeed(
                        reinterpret_cast<const void*>(buffer.base_address), size, draw.bones.hash);
                    draw.bones.bytes += size;
                }
            }
        }
    }
    const u32 param = rt_shadow->PrepareDraw(draw);
    if (mode == Shader::MotionVectors::VertexBoth) {
        dc.push_data.motion_param |= param << 16;
    } else {
        dc.push_data.motion_param = param;
    }
    if (capture_clock) {
        *capture_clock += u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - capture_start)
                                  .count());
    }
}

vk::Rect2D Rasterizer::EffectTile(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline,
                                   bool is_indexed, u32 index_offset, u32 first_vertex) const {
    auto& dc = Dc();
    const vk::Rect2D scissor = DrawScissor(0);
    const auto& fetch = pipeline->GetFetchShader();
    const auto& v = dc.vertex_binds;
    const auto position =
        std::ranges::find(v.attributes, 0u, &vk::VertexInputAttributeDescription2EXT::location);
    if (!fetch || position == v.attributes.end() || position->binding >= v.num_buffers) {
        return scissor;
    }
    const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
    VAddr base = 0;
    u32 stride = 0;
    for (const auto& attribute : fetch->attributes) {
        if (attribute.semantic == 0) {
            const auto sharp = attribute.GetSharp(vs);
            base = sharp.base_address;
            stride = sharp.GetStride();
        }
    }
    if (!base || stride < 16) {
        return scissor;
    }
    const u32 index_size = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16 ? 2u : 4u;
    const VAddr indices =
        is_indexed ? regs.index_base_address.Address<VAddr>() + u64(index_offset) * index_size : 0;
    if (is_indexed && (!memory->IsValidGpuMapping(indices, 0) ||
                       memory->ClampRangeSize(indices, 4 * index_size) != 4 * index_size)) {
        return scissor;
    }
    const auto& vp = regs.viewports[0];
    float lo_x = 1e30f, lo_y = 1e30f, hi_x = -1e30f, hi_y = -1e30f;
    for (u32 i = 0; i < 4; ++i) {
        u32 index = i;
        if (is_indexed) {
            index = index_size == 2
                        ? reinterpret_cast<const u16*>(indices)[i]
                        : reinterpret_cast<const u32*>(indices)[i];
        }
        const VAddr at = base + u64(s64(index) + s64(s32(first_vertex))) * stride + position->offset;
        if (!memory->IsValidGpuMapping(at, 0) || memory->ClampRangeSize(at, 16) != 16) {
            return scissor;
        }
        const auto* p = reinterpret_cast<const float*>(at);
        if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[3]) ||
            std::abs(p[3]) < 1e-8f) {
            return scissor;
        }
        const float x = p[0] / p[3] * (vp.xscale * target_scale[0]) +
                        (vp.xoffset * target_scale[0] + target_offset[0]);
        const float y = p[1] / p[3] * (vp.yscale * target_scale[1]) +
                        (vp.yoffset * target_scale[1] + target_offset[1]);
        lo_x = std::min(lo_x, x);
        lo_y = std::min(lo_y, y);
        hi_x = std::max(hi_x, x);
        hi_y = std::max(hi_y, y);
    }
    const s32 x0 = std::max(s32(std::floor(lo_x)), scissor.offset.x);
    const s32 y0 = std::max(s32(std::floor(lo_y)), scissor.offset.y);
    const s32 x1 = std::min(s32(std::ceil(hi_x)), scissor.offset.x + s32(scissor.extent.width));
    const s32 y1 = std::min(s32(std::ceil(hi_y)), scissor.offset.y + s32(scissor.extent.height));
    if (x1 <= x0 || y1 <= y0) {
        return scissor;
    }
    return {.offset = {x0, y0}, .extent = {u32(x1 - x0), u32(y1 - y0)}};
}

void Rasterizer::EffectsBeforeBind(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline,
                                   bool is_indexed, u32 index_offset, u32 first_vertex) {
    auto& dc = Dc();
    if (!pipeline->GetGraphicsKey().mrt_mask) {
        return;
    }
    const u64 hash = FragmentHash(pipeline);
    const auto family = LampFamily(pipeline, hash, rt_shadow->Wanted(), point_shadow->GameLights() && rt_shadow->Wanted());
    if (family.Lamp()) {
        effect_tile = EffectTile(regs, pipeline, is_indexed, index_offset, first_vertex);
    }
    static_assert(offsetof(Shader::PushData, motion_param) == 120);
    static_assert(offsetof(Shader::PushData, scene_size) == 124);
    if (hash == EffectShaders::SsaoHash) {
        if (EffectShaders::GtaoActive()) {
            const float k = std::clamp(
                BbSettings::Get().graphics_ao_strength.load(std::memory_order_relaxed), 0.0f, 1.0f);
            dc.push_data.motion_param = std::bit_cast<u32>(k);
        }
    } else if (hash == EffectShaders::SsrHash) {
        const bool modern = EffectShaders::SsrActive();
        if ((modern || rt_reflections->Wanted()) && cb_descs[0].first) {
            SsrTemporal::TraceInputs inputs{.frame_index = ssr_frame};
            if (!dc.buffer_infos.empty() && dc.buffer_infos[0].buffer &&
                dc.image_infos.size() == RtReflect::SsrDrawImages) {
                inputs.constants = dc.buffer_infos[0].buffer;
                inputs.constants_offset = dc.buffer_infos[0].offset;
                inputs.constants_range = dc.buffer_infos[0].range;
                inputs.constants_dword_offset = PackedOffsets(dc.push_data);
                inputs.normals_view = dc.image_infos[1].imageView;
                inputs.normals_layout = dc.image_infos[1].imageLayout;
                inputs.color_view = dc.image_infos[2].imageView;
                inputs.color_layout = dc.image_infos[2].imageLayout;
            }
            rt_reflections->OnSsrDraw(cb_descs[0].first,
                                      {.constants = {.buffer = inputs.constants,
                                                     .offset = inputs.constants_offset,
                                                     .range = inputs.constants_range,
                                                     .packed_offset = inputs.constants_dword_offset},
                                       .normals_view = inputs.normals_view,
                                       .color_view = inputs.color_view,
                                       .normals_layout = inputs.normals_layout,
                                       .color_layout = inputs.color_layout});
            if (modern) {
                dc.push_data.motion_param = ssr_frame;
                ssr_temporal->OnSsrDraw(cb_descs[0].first, inputs);
                ++ssr_frame;
            }
        }
    } else if (hash == ShadowBlurHash) {
        if (cb_descs[0].first) {
            const auto& blur = pipeline->GetStage(Shader::SwStage::Fragment);
            contact_shadow->OnBlurDraw(
                cb_descs[0].first, blur.images.empty() ? 0 : blur.images[0].GetSharp(blur).Address());
        }
    } else if (hash == ShadowResolveHash) {
        if (!dc.buffer_infos.empty() && dc.buffer_infos[0].buffer) {
            ssgi->OnShadowConstants({.buffer = dc.buffer_infos[0].buffer,
                                     .offset = dc.buffer_infos[0].offset,
                                     .range = dc.buffer_infos[0].range,
                                     .packed_offset = PackedOffsets(dc.push_data)});
            rt_reflections->OnShadowConstants({.buffer = dc.buffer_infos[0].buffer,
                                               .offset = dc.buffer_infos[0].offset,
                                               .range = dc.buffer_infos[0].range,
                                               .packed_offset = PackedOffsets(dc.push_data)});
        }
        if (cb_descs[0].first && !dc.buffer_infos.empty() && dc.buffer_infos[0].buffer) {
            const bool has_ubo = dc.buffer_infos.size() > 1 && dc.buffer_infos[1].buffer;
            const bool has_map = dc.image_infos.size() > 1 && dc.image_infos[1].imageView;
            contact_shadow->OnShadowDraw(
                cb_descs[0].first,
                {.constants = dc.buffer_infos[0].buffer,
                 .constants_offset = dc.buffer_infos[0].offset,
                 .constants_range = dc.buffer_infos[0].range,
                 .uniforms = has_ubo ? dc.buffer_infos[1].buffer : vk::Buffer{},
                 .uniforms_offset = has_ubo ? dc.buffer_infos[1].offset : 0,
                 .uniforms_range = has_ubo ? dc.buffer_infos[1].range : 0,
                 .shadow_map = has_map ? dc.image_infos[1].imageView : vk::ImageView{},
                 .shadow_layout = has_map ? dc.image_infos[1].imageLayout : vk::ImageLayout::eUndefined,
                 .constants_offset_word = PackedOffsets(dc.push_data),
                 .frame_index = shadow_frame++});
        }
    } else if (family.unknown) {
        if (cb_descs[0].first && cb_descs[1].first) {
            point_shadow->OnLightDraw(cb_descs[0].first, cb_descs[1].first,
                                      {.shader = hash, .tile = effect_tile});
        }
    } else if (family.count != 0) {
        const auto& ps = pipeline->GetStage(Shader::SwStage::Fragment);
        if ((pipeline->GetGraphicsKey().mrt_mask & 3) == 3 && cb_descs[0].first &&
            cb_descs[1].first && ps.buffers.size() >= 2 && !ps.buffers[0].IsSpecial() &&
            !ps.buffers[1].IsSpecial()) {
            const VAddr constants = ps.buffers[0].GetSharp(ps).base_address;
            const VAddr lights = ps.buffers[1].GetSharp(ps).base_address;
            const u64 light_bytes = u64(family.count) * family.stride * 4;
            if (memory->IsValidGpuMapping(constants, 0) && memory->ClampRangeSize(constants, 64) == 64 &&
                memory->IsValidGpuMapping(lights, 0) &&
                memory->ClampRangeSize(lights, light_bytes) == light_bytes) {
                point_shadow->OnLightDraw(cb_descs[0].first, cb_descs[1].first,
                                          {.constants = reinterpret_cast<const u32*>(constants),
                                           .lights = reinterpret_cast<const u32*>(lights),
                                           .count = family.count,
                                           .stride = family.stride,
                                           .radius_in_w = family.radius_in_w,
                                           .shader = hash,
                                           .tile = effect_tile});
            }
        }
    } else if (hash == EffectShaders::SsrCompositeHash) {
        if (EffectShaders::SsrCompositeActive()) {
            const float intensity =
                BbSettings::Get().graphics_ssr_intensity.load(std::memory_order_relaxed);
            dc.push_data.motion_param =
                std::bit_cast<u32>(std::clamp(std::isfinite(intensity) ? intensity : 1.0f, 0.0f, 3.0f));
            if (const auto full = ssr_temporal->FullResult(); full && dc.image_infos.size() == 12) {
                dc.image_infos[6].imageView = full;
                dc.image_infos[6].imageLayout = vk::ImageLayout::eGeneral;
            }
        }
        if (const auto traced = rt_reflections->Result();
            RtReflect::Swap(traced != vk::ImageView{}, dc.image_infos.size())) {
            dc.image_infos[RtReflect::CompositeReflectionSlot].imageView = traced;
            dc.image_infos[RtReflect::CompositeReflectionSlot].imageLayout = vk::ImageLayout::eGeneral;
        }
        if (const auto replace = ssgi->ReplaceAmbient(dc.image_infos.size()); replace.ambient && replace.black) {
            dc.image_infos[PtReplace::AmbientSlot].imageView = replace.ambient;
            dc.image_infos[PtReplace::AmbientSlot].imageLayout = vk::ImageLayout::eGeneral;
            dc.image_infos[PtReplace::BakedSpecularSlot].imageView = replace.black;
            dc.image_infos[PtReplace::BakedSpecularSlot].imageLayout = vk::ImageLayout::eGeneral;
        }
    } else if (hash == SceneTargetHash && ssgi->ReplaceWanted()) {
        const auto& ps = pipeline->GetStage(Shader::SwStage::Fragment);
        if (!ps.buffers.empty() && !ps.buffers[0].IsSpecial()) {
            const auto sharp = ps.buffers[0].GetSharp(ps);
            const VAddr fog = sharp.base_address;
            const u64 most = u64(PtReplace::MaxGroups) * PtReplace::FogVec4PerGroup * 16;
            const u64 bytes = std::min<u64>(sharp.GetSize(), most) & ~u64(15);
            if (bytes && memory->IsValidGpuMapping(fog, 0) && memory->ClampRangeSize(fog, bytes) == bytes) {
                ssgi->OnFogTable({reinterpret_cast<const float*>(fog), std::size_t(bytes / 4)});
            }
        }
    }
    if (rt_reflections->WaterLog()) {
        LogWaterDraw(regs, pipeline, hash);
    }
}

// bbport: graphics_ao_quality=1 (vk_ao_spatial.h). The GTAO gather (the HQ variant of gtao.frag)
// is denoised in place; the draw right after it is the game's bilateral upscale to the internal
// resolution (R8, sampling the gather and the full-resolution depth), whose output HQ AO
// recomputed at that resolution replaces.
void Rasterizer::HqAoAfterDraw(const GraphicsPipeline* pipeline, const RenderState& state) {
    auto& dc = Dc();
    const auto* ps_info = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    const auto& dynamic = scheduler.GetDynamicState();
    const auto draw_region = [&]() -> std::optional<vk::Rect2D> {
        if (dynamic.scissors.size() != 1 || dynamic.viewports.size() != 1) {
            return std::nullopt;
        }
        const auto& vp = dynamic.viewports[0];
        const auto& scissor = dynamic.scissors[0];
        const s32 left =
            std::max(scissor.offset.x, s32(std::ceil(std::min(vp.x, vp.x + vp.width))));
        const s32 top =
            std::max(scissor.offset.y, s32(std::ceil(std::min(vp.y, vp.y + vp.height))));
        const s32 right = std::min<s32>(
            state.width, std::min<s32>(scissor.offset.x + s32(scissor.extent.width),
                                       s32(std::floor(std::max(vp.x, vp.x + vp.width)))));
        const s32 bottom = std::min<s32>(
            state.height, std::min<s32>(scissor.offset.y + s32(scissor.extent.height),
                                        s32(std::floor(std::max(vp.y, vp.y + vp.height)))));
        return vk::Rect2D{{left, top},
                          {u32(std::max(right - left, 0)), u32(std::max(bottom - top, 0))}};
    };
    if (spatial_ao->UpscalePending()) {
        const auto gather = spatial_ao->GatherTarget();
        s32 depth_index = -1;
        bool reads_gather = false;
        // bound_images lists the render target first, then the sampled images in binding order.
        if (ps_info && cb_descs[0].first && state.num_color_attachments == 1 &&
            state.num_layers == 1 && ps_info->images.size() == 2 &&
            ps_info->buffers.size() == 2 && dc.bound_images.size() == 3 &&
            dc.bound_images[0] == cb_descs[0].first && dc.image_infos.size() >= 2 &&
            dc.buffer_infos.size() >= 2) {
            for (s32 i = 0; i < 2; ++i) {
                const auto id = dc.bound_images[i + 1];
                if (id == gather) {
                    reads_gather = true;
                } else if (texture_cache.GetImage(id).info.pixel_format ==
                           vk::Format::eR32Sfloat) {
                    depth_index = i;
                }
            }
        }
        const auto region = draw_region();
        if (reads_gather && depth_index >= 0 && region && region->offset.x == 0 &&
            region->offset.y == 0 && region->extent.width == state.width &&
            region->extent.height == state.height) {
            const float k = std::clamp(
                BbSettings::Get().graphics_ao_strength.load(std::memory_order_relaxed), 0.0f,
                1.0f);
            const u32 offsets = u32(dc.push_data.buf_offsets[0]) | (u32(dc.push_data.buf_offsets[1]) << 8);
            spatial_ao->FullResolution(cb_descs[0].first, cb_descs[0].second.view_info,
                                       dc.image_infos[depth_index], dc.buffer_infos[0],
                                       dc.buffer_infos[1], offsets, k);
        } else {
            spatial_ao->SkipUpscale(fmt::format(
                "next draw: colors={} ps_images={} ps_buffers={} bound={} gather={} depth={} "
                "region={}",
                state.num_color_attachments, ps_info ? ps_info->images.size() : 0,
                ps_info ? ps_info->buffers.size() : 0, dc.bound_images.size(), reads_gather,
                depth_index,
                region ? fmt::format("{},{} {}x{} of {}x{}", region->offset.x, region->offset.y,
                                     region->extent.width, region->extent.height, state.width,
                                     state.height)
                       : std::string{"none"}));
        }
    }
    if (!ps_info || ps_info->pgm_hash != EffectShaders::SsaoHash || !EffectShaders::GtaoActive()) {
        return;
    }
    // Descriptors are appended per stage with the fragment stage first, so its Cb0 and normals
    // stay at the front while other stages may append their own buffers.
    if (cb_descs[0].first && state.num_color_attachments == 1 && state.num_layers == 1 &&
        ps_info->buffers.size() == 3 && ps_info->images.size() == 3 &&
        dc.buffer_infos.size() >= 3 && dc.image_infos.size() >= 6 && dynamic.scissors.size() == 1 &&
        dynamic.viewports.size() == 1) {
        const auto region = *draw_region();
        if (region.extent.width && region.extent.height) {
            spatial_ao->Filter(cb_descs[0].first, cb_descs[0].second.view_info, dc.image_infos[1],
                               dc.buffer_infos[0], dc.push_data.buf_offsets[0], dc.push_data.scene_size,
                               state.width, state.height, region);
            spatial_ao->NoteGather(cb_descs[0].first, dc.image_infos[1]);
        } else {
            spatial_ao->WarnUnsupported(fmt::format("empty region {},{} {}x{}", region.offset.x,
                                                    region.offset.y, region.extent.width,
                                                    region.extent.height));
        }
    } else {
        spatial_ao->WarnUnsupported(fmt::format(
            "cb={} colors={} layers={} ps_buffers={} ps_images={} images={} buffers={} "
            "scissors={} viewports={}",
            bool(cb_descs[0].first), state.num_color_attachments, state.num_layers,
            ps_info->buffers.size(), ps_info->images.size(), dc.image_infos.size(),
            dc.buffer_infos.size(), dynamic.scissors.size(), dynamic.viewports.size()));
    }
}

void Rasterizer::EffectsAfterDraw(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline, bool is_indexed,
                                  u32 num_indices, u32 num_instances, u32 first_vertex) {
    auto& dc = Dc();
    if (!effects_wanted) {
        return;
    }
    const auto* ps_info = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    if (!ps_info) {
        return;
    }
    const auto& vs_info = pipeline->GetStage(Shader::SwStage::Vertex);
    const u64 hash = ps_info->pgm_hash;
    if (hash == ShadowResolveHash && cb_descs[0].first && dc.buffer_infos.size() >= 2 &&
        dc.image_infos.size() >= 2) {
        volumetric_light->Integrate(cb_descs[0].first, dc.image_infos[0],
                                    {.constants = dc.buffer_infos[0].buffer,
                                     .constants_offset = dc.buffer_infos[0].offset,
                                     .constants_range = dc.buffer_infos[0].range,
                                     .uniforms = dc.buffer_infos[1].buffer,
                                     .uniforms_offset = dc.buffer_infos[1].offset,
                                     .uniforms_range = dc.buffer_infos[1].range,
                                     .shadow_map = dc.image_infos[1].imageView,
                                     .shadow_layout = dc.image_infos[1].imageLayout,
                                     .constants_offset_word = PackedOffsets(dc.push_data)});
    } else if (hash == DirectionalTableHash && !dc.buffer_infos.empty()) {
        volumetric_light->Tint(dc.buffer_infos[0], dc.push_data.buf_offsets[0] & 255u);
    } else if (const u32 count = PointLightCount(hash);
               count != 0 && (pipeline->GetGraphicsKey().mrt_mask & 3) == 3 && cb_descs[0].first &&
               cb_descs[1].first && dc.buffer_infos.size() >= 2) {
        if (vs_info.pgm_hash != PointGridVertexHash || ps_info->buffers.size() < 2 ||
            ps_info->buffers[0].IsSpecial() || ps_info->buffers[1].IsSpecial()) {
            return;
        }
        const VAddr constants = ps_info->buffers[0].GetSharp(*ps_info).base_address;
        const VAddr lights = ps_info->buffers[1].GetSharp(*ps_info).base_address;
        const u64 light_bytes = u64(count) * 64;
        if (memory->IsValidGpuMapping(constants, 0) && memory->ClampRangeSize(constants, 64) == 64 &&
            memory->IsValidGpuMapping(lights, 0) &&
            memory->ClampRangeSize(lights, light_bytes) == light_bytes) {
            volumetric_light->AddPointLights(reinterpret_cast<const u32*>(constants),
                                             reinterpret_cast<const u32*>(lights), count);
        }
    } else if (hash == SceneTargetHash && cb_descs[0].first) {
        volumetric_light->Scene(cb_descs[0].first);
    }
}

void Rasterizer::LogWaterDraw(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline, u64 hash) {
    const auto& dc = Dc();
    const auto ssr_target = rt_reflections->SsrTarget();
    s32 ssr_slot = -1;
    for (std::size_t i = 0; i < dc.bound_images.size(); ++i) {
        if (ssr_target && dc.bound_images[i] == ssr_target) {
            ssr_slot = s32(i);
        }
    }
    const bool named = std::ranges::find(RtReflect::WaterLogHashes, hash) != std::end(RtReflect::WaterLogHashes);
    if (!named && (ssr_slot < 0 || hash == EffectShaders::SsrHash || hash == EffectShaders::SsrCompositeHash)) {
        return;
    }
    std::array<RtReflections::WaterImage, Shader::NUM_IMAGES> images{};
    std::size_t count = 0;
    for (const auto id : dc.bound_images) {
        if (count == images.size()) {
            break;
        }
        if (!id) {
            images[count++] = {};
            continue;
        }
        const auto& image = texture_cache.GetImage(id);
        images[count++] = {id, image.info.size.width, image.info.size.height, image.info.pixel_format};
    }
    const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
    RtReflections::WaterDraw draw{
        .hash = hash,
        .vertex_hash = vs.pgm_hash,
        .mrt_mask = pipeline->GetGraphicsKey().mrt_mask,
        .depth_test = regs.depth_control.depth_enable != 0,
        .depth_write = regs.depth_control.depth_enable && regs.depth_control.depth_write_enable,
        .blend = regs.blend_control[0].enable != 0,
        .ssr_slot = ssr_slot,
    };
    for (const auto& resource : vs.buffers) {
        if (resource.IsSpecial()) {
            continue;
        }
        if (draw.vs_buffers < draw.vs_buffer_sizes.size()) {
            draw.vs_buffer_sizes[draw.vs_buffers] = resource.GetSharp(vs).GetSize();
        }
        ++draw.vs_buffers;
    }
    rt_reflections->LogWaterDraw(draw, std::span(images).first(count));
}

}
