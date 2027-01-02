// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#ifndef _WIN32
#include <dlfcn.h>
#endif
#include "bbport_platform.h"
#include "lantern_meter.h"
#include "video_core/renderer_vulkan/vk_gpu_busy.h"
#include "engine/gx_trace.h"
#include "engine/image_bounds.h"
#include "engine/scissor_area.h"
#include "engine/gx_records.h"
#include "engine/gx_whole_route.h"
#include "engine/proof_capture.h"
#include "engine/proof_digest.h"
#include "engine/const_census.h"
#include "engine/ring_constants.h"
#include "engine/gx_objects.h"
#include "engine/gx_stream_plan.h"
#include "engine/torn_vsharps.h"
#include "engine/vertex_census.h"
#include "engine/pipe_census.h"
#include "engine/dynamic_state_skip.h"
#include "engine/gx_fill_runs.h"
#include "inactive_switches.h"
#include "lantern_steps.h"
#include <bit>
#include <filesystem>
#include <fstream>
#include <map>
#include <thread>
#include <unordered_set>
#include <xxhash.h>
#include "video_core/renderer_vulkan/ui_composition.h"
#include "bbport_timeline.h"
#include "bbport_sections.h"
#include "bbport_settings.h"
#include "bbport_copy.h"
#include "bbport_ce_stats.h"
#include "bbport_toggles.h"
#include "bbport_write_log.h"
#include "bbport_free_check.h"
#include "bbport_guest_memory.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "common/hash.h"
#include "common/path_util.h"
#include "common/debug.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/pm4_cmds.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/pipeline_compile_queue.h"
#include "video_core/renderer_vulkan/vk_gpu_savings.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_occlusion.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "lantern_switches.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "bbport_threads.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_hle.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/host_shaders/indirect_clamp_comp.h"
#include "video_core/texture_cache/image_view.h"
#include "video_core/texture_cache/overlap_diagnostics.h"
#include "video_core/texture_cache/texture_cache.h"

namespace Vulkan {

static Shader::PushData MakeUserData(const AmdGpu::Regs& regs) {
    // TODO(roamic): Add support for multiple viewports and geometry shaders when ViewportIndex
    // is encountered and implemented in the recompiler.
    Shader::PushData push_data{};
    push_data.xoffset = regs.viewport_control.xoffset_enable ? regs.viewports[0].xoffset : 0.f;
    push_data.xscale = regs.viewport_control.xscale_enable ? regs.viewports[0].xscale : 1.f;
    push_data.yoffset = regs.viewport_control.yoffset_enable ? regs.viewports[0].yoffset : 0.f;
    push_data.yscale = regs.viewport_control.yscale_enable ? regs.viewports[0].yscale : 1.f;
    return push_data;
}

Rasterizer::Rasterizer(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                       AmdGpu::Liverpool* liverpool_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, page_manager{this},
      buffer_cache{instance, scheduler, runtime, liverpool_, texture_cache, page_manager},
      texture_cache{instance, scheduler, runtime, liverpool_, buffer_cache, page_manager},
      liverpool{liverpool_}, memory{Core::Memory::Instance()},
      pipeline_cache{instance, scheduler, liverpool, buffer_cache.GetSparsePageShift()},
      host_markers_enabled{EmulatorSettings.IsVkHostMarkersEnabled()},
      guest_markers_enabled{EmulatorSettings.IsVkGuestMarkersEnabled()} {
    const_census = BbEngine::ConstCensus::Start();
    ring_constants = BbEngine::RingConstants::Start(
        static_cast<BbEngine::RingConstants::Mode>(Lantern::Switches::Get().ring_constants), const_census);
    ring_counting = BbEngine::RingConstants::g_totals.counting.load(std::memory_order_relaxed);
    ring_watch = ring_constants != BbEngine::RingConstants::Off || ring_counting;
    if (ring_constants == BbEngine::RingConstants::Compare) {
        ring_writes = std::make_unique<BbEngine::RingConstants::QueuedWrites<BbEngine::RingConstants::kQueuedWrites>>();
    }
    const_skip = BbEngine::ConstSkip::Mode(BbEngine::Batch::Switch("LANTERN_CONST_SKIP"));
    BbEngine::ConstSkip::g_mode = const_skip;
    if (const_skip != BbEngine::ConstSkip::Off) {
        const_skip_memos = std::make_unique<std::array<BbEngine::ConstSkip::Memo, BbEngine::ConstSkip::kMemos>>();
        if (const_skip == BbEngine::ConstSkip::Compare) {
            const_skip_step = BbEngine::Batch::Register(
                "constant skip (unchanged GX constants: kept ring slot vs fresh copy)", BbEngine::Batch::Compare);
            BbEngine::Batch::Box(const_skip_step);
        }
        std::printf("Constant skip: LANTERN_CONST_SKIP=%d, %s\n", int(const_skip),
                    ring_constants == BbEngine::RingConstants::On
                        ? "constants with a GX version reuse their ring slot while it lives"
                        : "inactive: it serves the ring constants path, which LANTERN_RING_CONSTANTS=1 turns on");
    }
    own_buffers_mode = BbEngine::Batch::Switch("LANTERN_GX_OWN_BUFFERS");
    if (own_buffers_mode != BbEngine::Batch::Off) {
        own_buffers_step = BbEngine::Batch::Register("vertex buffers from sealed GX buffers", own_buffers_mode);
        own_buffers_share = BbEngine::Batch::Register(
            "draws whose vertex buffers are all sealed GX buffers (differ = not covered)", own_buffers_mode);
        own_streams_share = BbEngine::Batch::Register(
            "vertex streams that are sealed GX buffers (differ = not sealed)", own_buffers_mode);
    }
    stageb_counts = Lantern::DrawDiag();
    pipeline_ready_counts = Lantern::Switches::Load().frame_stats;
    readbacks_precise = EmulatorSettings.GetReadbacksMode() == GpuReadbacksMode::Precise;
    if (stageb_counts) {
        const_share_a = std::make_unique<BbEngine::StageBCounts::ShareTable>();
    }
    fill_runs_mode = BbEngine::Batch::Switch("LANTERN_GX_FILL_RUNS");
    if (fill_runs_mode == BbEngine::Batch::Compare) {
        fill_runs_step = BbEngine::Batch::Register("GX record flat fill as copy runs (gx-fill-runs)", fill_runs_mode);
    }
    texset_light = BbEngine::TexsetLight::Mode(BbEngine::Batch::Switch("LANTERN_TEXSET_LIGHT"));
    if (texset_light == BbEngine::TexsetLight::Compare) {
        texset_light_step = BbEngine::Batch::Register(
            "texture-set hits: settled images without Transit (texset-light)", BbEngine::Batch::Compare);
    }
    if (texset_light != BbEngine::TexsetLight::Off) {
        std::printf("Texture-set hits: LANTERN_TEXSET_LIGHT=%d, %s\n", int(texset_light),
                    texset_light == BbEngine::TexsetLight::On
                        ? "images already read-only for shaders skip Transit"
                        : "every image judged settled still goes through Transit and is checked");
    }
    target_run = BbEngine::TargetRun::Mode(BbEngine::Batch::Switch("LANTERN_TARGET_RUN"));
    if (target_run == BbEngine::TargetRun::Compare) {
        target_run_step = BbEngine::Batch::Register(
            "render targets shared in a run (target-run: shared answer vs lookup)", BbEngine::Batch::Compare);
        BbEngine::Batch::Box(target_run_step);
    }
    if (target_run != BbEngine::TargetRun::Off) {
        std::printf("Target runs: LANTERN_TARGET_RUN=%d, %s\n", int(target_run),
                    target_run == BbEngine::TargetRun::On
                        ? "a draw whose target inputs and image registry equal the draw before's takes its targets"
                        : "every draw that would take the draw before's targets looks them up and compares");
    }
    const_submit = BbEngine::ConstSubmit::Mode(BbEngine::Batch::Switch("LANTERN_CONST_SUBMIT"));
    if (const_submit != BbEngine::ConstSubmit::Off) {
        const_submit_entries =
            std::make_unique<std::array<BbEngine::ConstSubmit::Entry, BbEngine::ConstSubmit::kSlots>>();
        if (const_submit == BbEngine::ConstSubmit::Compare) {
            const_submit_step = BbEngine::Batch::Register(
                "constants copied once per submission (const-submit: first copy vs copy again)", BbEngine::Batch::Compare);
            BbEngine::Batch::Box(const_submit_step);
        }
        std::printf("Constants per submission: LANTERN_CONST_SUBMIT=%d, %s\n", int(const_submit),
                    const_submit == BbEngine::ConstSubmit::On
                        ? "a constant buffer copied for a draw is bound again from that copy for the rest of its submission"
                        : "every constant buffer bound again in its submission is copied again and compared byte for byte");
    }
    if (const auto mode = (Lantern::Steps::StartOnce(), Lantern::Steps::Get(Lantern::StepId::gx_texture_bind));
        mode != Lantern::Mode::Off) {
        texture_objects = std::make_unique<TextureObjects>();
        if (mode == Lantern::Mode::Compare) {
            texture_bind_step = BbEngine::Batch::Register(
                "texture binds by GX object (gx-texture-bind: object view vs old path)", BbEngine::Batch::Compare);
            BbEngine::Batch::Box(texture_bind_step);
        }
        std::printf("GX texture binds: LANTERN_GX_TEXTURE_BIND=%d, %s%s\n", int(mode),
                    mode == Lantern::Mode::On ? "covered stages bind from their GX texture objects"
                                              : "covered stages are judged from their objects and still bound the old way, every binding compared",
                    BbEngine::GxObjects::TexturesOwned() ? ""
                                                         : "; inactive: needs LANTERN_GX_TEXTURES=1, every binding is refused as not held");
    }
    texture_views_mode = BbEngine::GxTextureViews::ModeOf(static_cast<int>(Lantern::Switches::Get().gx_texture_views));
    if (texture_views_mode != BbEngine::GxTextureViews::Off) {
        if (!texture_objects) {
            std::printf("Texture view entries: LANTERN_GX_TEXTURE_VIEWS=%d inactive: needs LANTERN_GX_TEXTURE_BIND=1 or 2\n",
                        int(texture_views_mode));
            texture_views_mode = BbEngine::GxTextureViews::Off;
        } else {
            texture_views = std::make_unique<TextureViews>();
            if (texture_views_mode == BbEngine::GxTextureViews::Compare) {
                texture_view_proofs = std::make_unique<TextureViewProofs>();
            }
            std::printf("Texture view entries: LANTERN_GX_TEXTURE_VIEWS=%d, %s\n", int(texture_views_mode),
                        texture_views_mode == BbEngine::GxTextureViews::On
                            ? "a GX texture whose entry stands (no change moved the epoch, same GC period) binds from its entry "
                              "without reading its image"
                            : "every entry that would bind is checked against the object path, and one in 8 against a hash of "
                              "its guest bytes");
        }
    }
    range_by_object = BbEngine::RangeByObject::Mode(BbEngine::Batch::Switch("LANTERN_RANGE_BY_OBJECT"));
    BbEngine::RangeByObject::g_mode = range_by_object;
    if (range_by_object != BbEngine::RangeByObject::Off) {
        range_by_object_entries =
            std::make_unique<std::array<BbEngine::RangeByObject::Entry, BbEngine::RangeByObject::kSlots>>();
        if (range_by_object == BbEngine::RangeByObject::Compare) {
            range_by_object_step = BbEngine::Batch::Register(
                "vertex and index ranges by GX version (range-by-object: kept buffer vs address path)",
                BbEngine::Batch::Compare);
            BbEngine::Batch::Box(range_by_object_step);
        }
        std::printf("Ranges by object: LANTERN_RANGE_BY_OBJECT=%d, %s\n", int(range_by_object),
                    range_by_object == BbEngine::RangeByObject::On
                        ? "ranges whose streams all carry a GX version keep their buffer while the versions and "
                          "the buffer layout hold; only misses take the address path"
                        : "every kept range is obtained again by address and compared");
    }
    dispatch_bind = BbEngine::GxDispatchBind::Mode(BbEngine::Batch::Switch("LANTERN_GX_DISPATCH_BIND"));
    if (dispatch_bind != BbEngine::GxDispatchBind::Off) {
        dispatch_bind_step = BbEngine::Batch::Register(
            "dispatch images by GX object (gx-dispatch-bind: held image vs lookup)", BbEngine::Batch::Mode(dispatch_bind));
        BbEngine::Batch::Box(dispatch_bind_step);
        std::printf("Dispatch binds by GX object: LANTERN_GX_DISPATCH_BIND=%d, %s\n", int(dispatch_bind),
                    dispatch_bind == BbEngine::GxDispatchBind::On
                        ? "a dispatch image whose GX object still holds it is bound without the lookup (one in 64 checked)"
                        : "every dispatch image its GX object holds is looked up as well and compared");
    }
    index_handle = BbEngine::GxIndexHandle::Mode(BbEngine::Batch::Switch("LANTERN_GX_INDEX_HANDLE"));
    if (index_handle != BbEngine::GxIndexHandle::Off) {
        index_handle_entries =
            std::make_unique<std::array<BbEngine::GxIndexHandle::Entry, BbEngine::GxIndexHandle::kSlots>>();
        index_handle_step = BbEngine::Batch::Register(
            "index buffers by handle from sealed GX buffers (gx-index-handle: handle vs address path)",
            BbEngine::Batch::Mode(index_handle));
        BbEngine::Batch::Box(index_handle_step);
        std::printf("Index by handle: LANTERN_GX_INDEX_HANDLE=%d, %s\n", int(index_handle),
                    index_handle == BbEngine::GxIndexHandle::On
                        ? "index ranges in a live sealed GX buffer bind the whole buffer's place by handle, without a "
                          "stream copy (first use and one reuse in 64 checked against the address path)"
                        : "index ranges bind by handle and every use is checked against the address path");
    }
    buffer_handles = BbEngine::GxBufferHandles::Mode(BbEngine::Batch::Switch("LANTERN_GX_BUFFER_HANDLES"));
    if (buffer_handles != BbEngine::GxBufferHandles::Off && !BbEngine::GxObjects::BufferHandlesOn()) {
        std::printf("Buffers by handle: LANTERN_GX_BUFFER_HANDLES=%d asked, but GX objects did not install the handles; the address path stays\n",
                    int(buffer_handles));
        buffer_handles = BbEngine::GxBufferHandles::Off;
    }
    if (buffer_handles != BbEngine::GxBufferHandles::Off) {
        buffer_handle_table = std::make_unique<BbEngine::GxBufferHandles::Table>();
        buffer_handles_step = BbEngine::Batch::Register(
            "vertex and index buffers by GX object handle (gx-buffer-handles: seal bytes hashed at first sight vs now)",
            BbEngine::Batch::Mode(buffer_handles));
        BbEngine::Batch::Box(buffer_handles_step);
        std::printf("Buffers by handle: LANTERN_GX_BUFFER_HANDLES=%d, %s\n", int(buffer_handles),
                    buffer_handles == BbEngine::GxBufferHandles::On
                        ? "vertex streams and index ranges whose GX record carries a live seal's handle bind its buffer by id "
                          "(first reuse and one in 64 hashed against the seal's bytes at first sight)"
                        : "vertex streams and index ranges bind by handle and every reuse hashes the seal's bytes");
    }
    constant_homes = BbEngine::GxConstantHomes::Mode(BbEngine::Batch::Switch("LANTERN_GX_CONSTANT_HOMES"));
    homes = BbEngine::GxObjects::HomesTable();
    if (constant_homes != BbEngine::GxConstantHomes::Off && !homes) {
        std::printf("Constant homes: LANTERN_GX_CONSTANT_HOMES=%d asked, but GX objects did not make the homes; today's path stays\n",
                    int(constant_homes));
        constant_homes = BbEngine::GxConstantHomes::Off;
    }
    if (constant_homes != BbEngine::GxConstantHomes::Off) {
        if (constant_homes == BbEngine::GxConstantHomes::Compare) {
            home_mirrors = std::make_unique<BbEngine::GxConstantHomes::ByIndex<BbEngine::GxConstantHomes::Mirror>>();
        } else {
            home_uploads = std::make_unique<BbEngine::GxConstantHomes::ByIndex<BbEngine::GxConstantHomes::Upload>>();
        }
        constant_homes_step = BbEngine::Batch::Register(
            "constant buffers in device-local homes by GX handle (gx-constant-homes: home bytes after the copy-backs vs today's bytes)",
            BbEngine::Batch::Mode(constant_homes));
        BbEngine::Batch::Box(constant_homes_step);
        std::printf("Constant homes: LANTERN_GX_CONSTANT_HOMES=%d, %s\n", int(constant_homes),
                    constant_homes == BbEngine::GxConstantHomes::On
                        ? "a constant buffer whose GX record carries its home's handle binds its device-local home; copy-backs mark "
                          "it written and it is filled again from its memory outside a render pass"
                        : "today's path is bound; each home is mirrored through its copy-backs and the mirror's bytes are hashed "
                          "against the bytes today's path binds");
    }
    const bool proof_window = BbEngine::GxRecords::WholeRequested() == BbEngine::GxWhole::Mode::Compare ||
                              constant_homes == BbEngine::GxConstantHomes::Compare ||
                              const_skip == BbEngine::ConstSkip::Compare || range_by_object == BbEngine::RangeByObject::Compare ||
                              dispatch_bind == BbEngine::GxDispatchBind::Compare || index_handle == BbEngine::GxIndexHandle::Compare ||
                              buffer_handles == BbEngine::GxBufferHandles::Compare;
    if (Lantern::Switches::Get().proof_capture && BbEngine::ProofCapture::Begin(proof_window)) {
        BbEngine::GxWholeRoute::DescribeCapture();
    }
    if (BbStats::enabled || proof_window) {
        dispatch_census = std::make_unique<BbEngine::DispatchCensus::Table>();
    }
    vertex_memo_mode = BbEngine::Batch::Switch("LANTERN_VERTEX_MEMO");
    if (vertex_memo_mode != BbEngine::Batch::Off) {
        vertex_memo_step = BbEngine::Batch::Register("buffer bind memo (S4)", vertex_memo_mode);
        vertex_memo_races = BbEngine::Batch::Register(
            "buffer bind memo (S4), uploads after a guest write landed between the memo's check and the general lookup",
            vertex_memo_mode);
    }
    // Before the rasterizer is bound: Liverpool enqueues buffers only once it sees it.
    draw_prep = std::make_unique<DrawPreparation>(pipeline_cache);
    scene_targets = std::make_unique<SceneTargets>(instance, scheduler, runtime, texture_cache);
    // Allocation is independent of shader compilation, including constructor-time precache.
    object_motion = std::make_unique<ObjectMotion>(instance, scheduler);
    pipeline_cache.SetObjectMotionEnabled(object_motion->Enabled());
    camera_motion = std::make_unique<CameraMotion>(instance, scheduler, texture_cache, runtime);
    camera_motion->SetObjectMotion(object_motion.get());
    // bbport: native HDR output's passes run at points of the frame the upscaler finds.
    hdr_native = std::make_unique<HdrNative>(instance, scheduler, texture_cache, runtime);
    rt_shadow = std::make_unique<RtShadow>(instance, scheduler, *camera_motion, *object_motion);
    FollowRayScene();
    Lantern::Inactive::PrintAtStart({.ray_tracing = rt_shadow->Capturing(), .low_latency = BbSettings::LowLatency()});
    ssgi = std::make_unique<ScreenSpaceGI>(instance, scheduler, texture_cache, runtime,
                                           *scene_targets, *camera_motion, *rt_shadow);
    spatial_ao = std::make_unique<SpatialAo>(instance, scheduler, runtime, *scene_targets,
                                             texture_cache);
    ssr_temporal = std::make_unique<SsrTemporal>(instance, scheduler, texture_cache, runtime,
                                                 *scene_targets, *camera_motion);
    rt_reflections = std::make_unique<RtReflections>(instance, scheduler, texture_cache, runtime, *scene_targets,
                                                     *camera_motion, *rt_shadow);
    contact_shadow = std::make_unique<ContactShadow>(instance, scheduler, texture_cache, runtime,
                                                     *scene_targets, *camera_motion, *rt_shadow);
    point_shadow = std::make_unique<PointShadow>(instance, scheduler, texture_cache, runtime,
                                                 *scene_targets, *camera_motion, *rt_shadow);
    volumetric_light = std::make_unique<VolumetricLight>(instance, scheduler, texture_cache,
                                                         runtime, *scene_targets);
    upscaler = std::make_unique<TemporalUpscaler>(instance, scheduler, texture_cache, runtime,
                                                  *camera_motion, *scene_targets, *hdr_native);
    if (!EmulatorSettings.IsNullGPU()) {
        liverpool->BindRasterizer(this);
    }
    BbGuestMemory::Install(instance); // bbport: before the runtime maps direct memory
    // bbport: copy threads working for the GPU command or draw recording thread handle their
    // faults as it would (BbCopy::ForGpuSide).
    static Rasterizer* gpu_side_rasterizer = nullptr;
    gpu_side_rasterizer = this;
    BbCopy::SetGpuSideQuery([] { return gpu_side_rasterizer->IsGpuSideThread(); });
    memory->SetRasterizer(this);

    GpuProfiler::Init(instance, scheduler);
    GpuBusy::Init(instance, scheduler);
    if (Lantern::Meter::SplitOn()) {
        BbSections::a_timing.store(true, std::memory_order_relaxed);
    }
    occlusion = Occlusion::Create(instance, scheduler, *this);
    if (DrawPipeWanted()) {
        constant_ring = std::make_unique<ConstantRing>(instance, scheduler);
        StartPresolve();
        draw_pipe = std::make_unique<DrawPipe>(&RunDrawPacket, this);
        Breadcrumbs::WatchStageB(&draw_pipe->busy_cycles);
        Lantern::Meter::WatchPipe(&draw_pipe->busy_cycles, &draw_pipe->waited_cycles);
        // bbport: the lookahead thread (docs/parallel-stageb.md), off unless asked for.
        if (LookaheadWanted()) {
            lookahead_thread = std::jthread([this](std::stop_token stop) { LookaheadLoop(stop); });
            std::printf("Draw pipe: lookahead thread prefetching for stage B, %u packets ahead "
                        "(BB_DRAWREC_WORKERS=1, BB_DRAWREC_LOOKAHEAD, BB_DRAWREC_IDLE)\n",
                        LookaheadWindow());
        }
        if (presolve_mode != BbEngine::Presolve::Off) {
            presolve_thread = std::jthread([this](std::stop_token stop) { PresolveLoop(stop); });
        }
    }
    // bbport (docs/pipeline_compiles.md): which of the waits for compiles, drains and the texture
    // cache's lock run, once at start.
    LogPipelineCompileMode(instance, scheduler.IsRecordingDeferred());
    std::printf("Waits: GPU command thread drains %s; write faults on pages no image watches %s "
                "(BB_DRAIN_SLEEP, BB_FAULT_SKIP_TEXTURES)\n",
                DrawPipe::SleepEnabled() ? "sleep after a spin (stage B wakes them)" : "spin",
                FaultSkipsTextureCache() ? "leave the texture cache alone"
                                         : "take the texture cache's lock");
    // bbport: this thread joins the texture binding helper before it changes image state.
    runtime.SetImageAccessHook(&JoinBindHelper, this);
    scheduler.SetSubmitCallback([this](Vulkan::SubmitInfo& info) {
        object_motion->Sync();
        runtime.FlushBarriers();
        buffer_cache.SubmitPendingArenaBinds(info);
    });
    if (Lantern::Switches::Get().image_holders) {
        namespace IH = BbEngine::ImageHolders;
        image_holders.emplace_back(true, "render targets", [this](const IH::Freed& f, char* d, std::size_t n) {
            return TargetsHold(f, d, n);
        });
        image_holders.emplace_back(true, "camera motion", [this](const IH::Freed& f, char* d, std::size_t n) {
            return camera_motion && camera_motion->HoldsImage(f, d, n);
        });
        image_holders.emplace_back(true, "scene targets", [this](const IH::Freed& f, char* d, std::size_t n) {
            return scene_targets && scene_targets->HoldsImage(f, d, n);
        });
        image_holders.emplace_back(true, "volumetric light", [this](const IH::Freed& f, char* d, std::size_t n) {
            return volumetric_light && volumetric_light->HoldsImage(f, d, n);
        });
        image_holders.emplace_back(true, "point shadow", [this](const IH::Freed& f, char* d, std::size_t n) {
            return point_shadow && point_shadow->HoldsImage(f, d, n);
        });
        std::printf("Image holders: on (LANTERN_IMAGE_HOLDERS=1), %zu holders asked before a freed image is "
                    "destroyed\n",
                    BbEngine::ImageHolders::Global().Count());
    }
}

bool Rasterizer::TargetsHold(const BbEngine::ImageHolders::Freed& freed, char* detail, std::size_t size) const {
    for (u32 cb = 0; cb < cb_descs.size(); ++cb) {
        const auto id = cb_descs[cb].first;
        if (id && freed.IsSlot(id.index, cb == 0 ? cb0_uid : 0)) {
            std::snprintf(detail, size, "colour slot %u holds image slot %u%s", cb, id.index,
                          cb == 0 ? ", the one NotifyUiDraw may reuse" : "");
            return true;
        }
    }
    if (db_desc.first && freed.IsSlot(db_desc.first.index, 0)) {
        std::snprintf(detail, size, "depth slot holds image slot %u", db_desc.first.index);
        return true;
    }
    return false;
}

Rasterizer::~Rasterizer() {
    if (presolve_thread.joinable()) {
        presolve_thread.request_stop();
        presolve_thread.join();
        PrintPresolve();
    }
    Breadcrumbs::WatchStageB(nullptr);
    Lantern::Meter::Detach();
    GpuBusy::Shutdown();
}

bool Rasterizer::HonestLabels() {
    static const bool on = [] {
        const char* env = std::getenv("BB_HONEST_LABELS");
        const bool enabled = (env && env[0] == '1') || VideoCore::GuestInPlace();
        if (enabled) {
            std::printf("GPU: fences written when the GPU has finished the work before them "
                        "(BB_HONEST_LABELS=1)\n");
        }
        return enabled;
    }();
    return on;
}

void Rasterizer::PublishSignals() {
    // Only the recording thread, or the GPU command thread while it is idle (drained), touches
    // them; other threads (a guest thread reading back) leave them to those.
    const bool on_b = DrawPipe::OnStageB();
    if (!(on_b || (OnStageA() && DrawPipeIdle()))) {
        return;
    }
    // Fences of the packets before this one (stage B), or of all (stage A, drained).
    const u64 upto = draw_pipe ? (on_b ? draw_pipe->Consumed() : draw_pipe->Head()) : 0;
    if (local_signals.empty()) {
        signals_published_upto.store(upto, std::memory_order_release);
        return;
    }
    bool was_empty;
    {
        std::scoped_lock lk{gpu_signals_mutex};
        if (!gpu_signal_started) {
            gpu_signal_thread =
                std::jthread([this](std::stop_token token) { GpuSignalLoop(token); });
            gpu_signal_started = true;
        }
        was_empty = gpu_signals.empty();
        for (auto& pending : local_signals) {
            gpu_signals.push_back(std::move(pending));
        }
    }
    local_signals.clear();
    local_signal_count.store(0, std::memory_order_release);
    signals_published_upto.store(upto, std::memory_order_release);
    if (was_empty) {
        gpu_signals_cv.notify_one();
    }
}

void Rasterizer::SignalAfterGpu(std::function<void()> signal, VAddr label, u64 value) {
    if (DrawPipe::OnStageB()) {
        // Kept here until the end of the guest submission or the next flush (in tick order).
        local_signals.push_back({scheduler.CurrentTick(), std::move(signal), label, value});
        local_signal_count.store(u32(local_signals.size()), std::memory_order_release);
        return;
    }
    if (OnStageA() && DrawPipeIdle()) {
        PublishSignals(); // the recording thread's come first (it is idle)
    }
    bool was_empty;
    {
        std::scoped_lock lk{gpu_signals_mutex};
        if (!gpu_signal_started) {
            gpu_signal_thread =
                std::jthread([this](std::stop_token token) { GpuSignalLoop(token); });
            gpu_signal_started = true;
        }
        was_empty = gpu_signals.empty();
        gpu_signals.push_back({scheduler.CurrentTick(), std::move(signal), label, value});
    }
    // The signal thread waits on the condition only with nothing queued (else it waits for the
    // GPU and takes the rest when it gets back): no notify per fence (~60 a frame).
    if (was_empty) {
        gpu_signals_cv.notify_one();
    }
}

void Rasterizer::RequestSignalFlush() {
    if (signal_flush_requested.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    static constexpr u8 none = 0;
    RunInOrder(
        [](Rasterizer& self, const u8*) {
            self.signal_flush_requested.store(false, std::memory_order_release);
            self.PublishSignals();
            if (self.HasUnsubmittedSignals()) {
                self.Flush();
            }
        },
        &none, 0, BbToggle::PipelinedTasks, false, "SignalFlush");
}

void Rasterizer::NoteFenceBarrier() {
    if (BbStats::enabled) {
        BbStats::fence_barriers.fetch_add(1, std::memory_order_relaxed);
    }
    // Recorded whenever BB_FENCE_ORDER=ordered may be in effect (also while experiment bit 8 is
    // off: switched on later, the barriers before are known).
    if (!Scheduler::FenceOrderPossible()) {
        return;
    }
    static constexpr u8 none = 0;
    RunInOrder([](Rasterizer& self, const u8*) { self.scheduler.NoteSignalBarrier(); }, &none,
               0, BbToggle::PipelinedTasks, false, "FenceBarrier");
}

bool Rasterizer::SignalsPublished(u64 position) const {
    return !draw_pipe || !HonestLabels() ||
           signals_published_upto.load(std::memory_order_acquire) >= position;
}

bool Rasterizer::HasUnsubmittedSignals() {
    if (local_signal_count.load(std::memory_order_acquire) != 0) {
        return true; // for the current tick, held by the recording thread
    }
    std::scoped_lock lk{gpu_signals_mutex};
    return !gpu_signals.empty() && gpu_signals.back().tick >= scheduler.CurrentTick();
}

bool Rasterizer::WriteGuestMemory(VAddr address, const void* data, u32 size) {
    if (!VideoCore::GuestInPlace() || size == 0 || (address | size) % 4 != 0) {
        return false;
    }
    const auto [buffer, offset] = buffer_cache.ObtainBuffer(address, size, true);
    if (!buffer_cache.IsInPlace(address, size)) {
        return false;
    }
    runtime.UpdateBuffer(buffer, offset, {static_cast<const u8*>(data), size});
    return true;
}

bool Rasterizer::WriteDataOnGpu(VAddr address, const void* data, u32 size) {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_GPU_COMMAND_WRITES");
        return !env || env[0] != '0';
    }();
    if (!enabled || !VideoCore::GuestInPlace() || size == 0 || (address | size) % 4 != 0) {
        return false;
    }
    const auto target = buffer_cache.CommandWriteTarget(address, size);
    if (!target) {
        return false;
    }
    runtime.UpdateBuffer(target->first, target->second, {static_cast<const u8*>(data), size});
    if (size <= sizeof(u64) && HonestLabels()) {
        u64 value = 0;
        std::memcpy(&value, data, size);
        SignalAfterGpu([] {}, address, value);
    }
    return true;
}

bool Rasterizer::PipeSignals() const {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_PIPE_SIGNALS");
        return !env || env[0] != '0';
    }();
    return enabled && HonestLabels() && UseDrawPipe() && OnStageA();
}

void Rasterizer::SubmitForSignals() {
    if (!HonestLabels()) {
        return;
    }
    if (PipeSignals()) {
        // Decided (and submitted) on the recording thread after this submission's draws and
        // fences: here they may not even be recorded yet.
        static constexpr u8 none = 0;
        RunInOrder([](Rasterizer& self, const u8*) { self.SubmitForSignalsNow(); }, &none, 0,
                   BbToggle::PipelinedTasks, false, "SubmitForSignals");
        return;
    }
    SubmitForSignalsNow();
}

void Rasterizer::SubmitForSignalsNow() {
    PublishSignals(); // the end of a guest submission
    static const auto interval = std::chrono::microseconds([] {
        const char* env = std::getenv("BB_HONEST_FLUSH_US");
        return env ? std::strtoll(env, nullptr, 10) : 2000ll;
    }());
    if (!HasUnsubmittedSignals()) {
        return;
    }
    // Batched (one submission per BB_HONEST_FLUSH_US) while the GPU still has work; at once when it
    // has finished everything submitted: holding the work back then only leaves it idle. Not at
    // once while draws are queued for this thread (BB_HONEST_IDLE_BACKLOG bytes, default 64 KiB):
    // it is then what the GPU waits for, and a submission costs it ~65 us (heavy scenes: 13 a
    // frame; 95 -> 100 FPS with half as many).
    static const bool idle_flush = [] {
        const char* env = std::getenv("BB_HONEST_IDLE_FLUSH");
        return !env || env[0] != '0';
    }();
    static const u64 idle_backlog = [] {
        const char* env = std::getenv("BB_HONEST_IDLE_BACKLOG");
        return env ? std::strtoull(env, nullptr, 10) : u64(64 * 1024);
    }();
    const bool gpu_idle =
        idle_flush &&
        (!draw_pipe || !DrawPipe::OnStageB() || draw_pipe->Backlog() < idle_backlog) &&
        scheduler.IsFree(scheduler.CurrentTick() - 1);
    const auto since_flush = std::chrono::nanoseconds(
        std::chrono::steady_clock::now().time_since_epoch().count() -
        last_flush_ns.load(std::memory_order_relaxed));
    if (!gpu_idle && since_flush < interval) {
        return;
    }
    if (gpu_idle) {
        BbStats::idle_flushes.fetch_add(1, std::memory_order_relaxed);
    }
    Flush();
}

bool Rasterizer::PendingSignalValue(VAddr address, u64& value) {
    std::scoped_lock lk{gpu_signals_mutex};
    for (auto it = gpu_signals.rbegin(); it != gpu_signals.rend(); ++it) {
        if (it->label == address) {
            value = it->value;
            return true;
        }
    }
    return false;
}

void Rasterizer::GpuSignalLoop(std::stop_token token) {
    Common::SetCurrentThreadName("bb:GpuSignals");
    auto* semaphore = scheduler.GetWorkSemaphore();
    const vk::Semaphore handle = semaphore->Handle();
    while (!token.stop_requested()) {
        u64 tick = 0;
        {
            std::unique_lock lk{gpu_signals_mutex};
            if (!gpu_signals_cv.wait(lk, token, [this] { return !gpu_signals.empty(); })) {
                return;
            }
            tick = gpu_signals.front().tick;
        }
        // Bounded waits: the tick may not be submitted yet (the GPU command thread submits it
        // when it runs out of work), and a stop request must be seen.
        const vk::SemaphoreWaitInfo wait_info = {
            .semaphoreCount = 1,
            .pSemaphores = &handle,
            .pValues = &tick,
        };
        // bbport: a lost device ends the wait with a report (it spun here forever: the game froze
        // with its sound playing, Steam Deck); 10 s without progress prints what is stuck once.
        const auto wait_start = std::chrono::steady_clock::now();
        bool watched = false;
        while (!token.stop_requested()) {
            const vk::Result result = instance.GetDevice().waitSemaphores(&wait_info, 5'000'000);
            if (result == vk::Result::eSuccess) {
                break;
            }
            if (result == vk::Result::eErrorDeviceLost) {
                Breadcrumbs::ReportDeviceLost("waiting for the GPU");
                ASSERT_MSG(false, "Device lost while waiting for the GPU");
            }
            if (!watched && std::chrono::steady_clock::now() - wait_start > std::chrono::seconds(10)) {
                watched = true;
                GpuWatchdog(tick);
            }
            if (watched && std::chrono::steady_clock::now() - wait_start > std::chrono::seconds(60)) {
                std::printf("GPU watchdog: no progress for 60 s: the game ends (exit code 24)\n");
                std::fflush(nullptr);
                BbPlatform::TerminateProcessNow(24);
            }
        }
        semaphore->Refresh();
        BbTimeline::Note(BbTimeline::GpuDone, semaphore->KnownGpuTick());
        while (true) {
            std::function<void()> signal;
            {
                std::scoped_lock lk{gpu_signals_mutex};
                if (gpu_signals.empty() || !semaphore->IsFree(gpu_signals.front().tick)) {
                    break;
                }
                signal = std::move(gpu_signals.front().signal);
                // Kept queued while it runs: PendingSignalValue still sees the fence.
            }
            signal();
            std::scoped_lock lk{gpu_signals_mutex};
            gpu_signals.pop_front();
        }
    }
}

void Rasterizer::GpuWatchdog(u64 tick) {
    auto* semaphore = scheduler.GetWorkSemaphore();
    semaphore->Refresh();
    const u64 done = semaphore->KnownGpuTick(), recording = scheduler.CurrentTick();
    if (tick < recording) {
        std::printf("GPU watchdog: submission %llu not finished after 10 s (the GPU finished %llu, "
                    "recording %llu): the GPU is stuck\n",
                    (unsigned long long)tick, (unsigned long long)done, (unsigned long long)recording);
        Breadcrumbs::ReportStuck("submitted work not finished in 10 s");
        // bbport: the PC memory model hung GPUs of every vendor in player logs, right after a
        // copy pass: the next start leaves it off on this PC (bbport_guest_memory_win.cpp).
        const char* in_place = std::getenv("BB_GUEST_IN_PLACE");
        const std::filesystem::path user = Common::FS::EnvPath("BB_GPU_USER_DIR");
        if (in_place && in_place[0] == '1' && !user.empty()) {
            if (std::ofstream mark(user / "pc-model-hung", std::ios::binary); mark) {
                mark << "[2] The GPU stopped answering with the PC memory model on. Delete this file to try it again.\n";
                mark.close();
                std::printf("Guest memory: the next start leaves the PC memory model off on this PC "
                            "(delete user\\pc-model-hung to try it again)\n");
            }
        }
    } else {
        std::printf("GPU watchdog: waited 10 s for submission %llu, not submitted yet (the GPU finished "
                    "%llu, recording %llu, draw pipe backlog %llu bytes): the port's threads are "
                    "waiting for each other\n",
                    (unsigned long long)tick, (unsigned long long)done, (unsigned long long)recording,
                    (unsigned long long)(draw_pipe ? draw_pipe->Backlog() : 0));
    }
    std::fflush(stdout);
}

const AmdGpu::Regs& Rasterizer::Regs() const {
    return stage_regs ? *stage_regs : liverpool->regs;
}

void Rasterizer::BuildDrawState() const {
    static const bool on = BbEngine::GxDrawState::StartMode() != BbEngine::GxDrawState::Mode::Off;
    if (on) BbEngine::GxDrawState::Build(Regs(), draw_state);
}

const BbEngine::GxDrawState::State* Rasterizer::DrawFields(BbEngine::GxDrawState::Reader reader) const {
    static const auto mode = BbEngine::GxDrawState::StartMode();
    if (mode == BbEngine::GxDrawState::Mode::Off) return nullptr;
    if (mode == BbEngine::GxDrawState::Mode::Compare) BbEngine::GxDrawState::Note(reader, draw_state, Regs());
    return &draw_state;
}

inline AmdGpu::CbDbExtent Rasterizer::CbExtent(u32 index) const {
    auto& dc = Dc();
    return stage_regs ? dc.pipe_cb_extent[index] : liverpool->last_cb_extent[index];
}

inline const AmdGpu::ComputeProgram& Rasterizer::CsRegs() const {
    return stage_cs ? *stage_cs : liverpool->GetCsRegs();
}

inline AmdGpu::CbDbExtent Rasterizer::DbExtent() const {
    auto& dc = Dc();
    return stage_regs ? dc.pipe_db_extent : liverpool->last_db_extent;
}

namespace {
/// magic_enum::enum_contains, from a table: it scans every enumerator (per texture per draw).
bool IsKnownFormat(AmdGpu::DataFormat data_fmt, AmdGpu::NumberFormat num_fmt) {
    static const auto tables = [] {
        std::pair<std::array<bool, 256>, std::array<bool, 256>> t{};
        for (const auto value : magic_enum::enum_values<AmdGpu::DataFormat>()) {
            if (static_cast<u32>(value) < 256) {
                t.first[static_cast<u32>(value)] = true;
            }
        }
        for (const auto value : magic_enum::enum_values<AmdGpu::NumberFormat>()) {
            if (static_cast<u32>(value) < 256) {
                t.second[static_cast<u32>(value)] = true;
            }
        }
        return t;
    }();
    const u32 d = static_cast<u32>(data_fmt), n = static_cast<u32>(num_fmt);
    return d < 256 && n < 256 && tables.first[d] && tables.second[n];
}
} // namespace

bool Rasterizer::FilterDraw() {
    const auto& regs = Regs();
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::EliminateFastClear) {
        // Clears the render target if FCE is launched before any draws
        EliminateFastClear();
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::FmaskDecompress) {
        // TODO: check for a valid MRT1 to promote the draw to the resolve pass.
        LOG_TRACE(Render_Vulkan, "FMask decompression pass skipped");
        ScopedMarkerInsert("FmaskDecompress");
        return false;
    }
    if (regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Resolve) {
        LOG_TRACE(Render_Vulkan, "Resolve pass");
        Resolve();
        return false;
    }
    const auto* fields = DrawFields(BbEngine::GxDrawState::Reader::FilterDraw);
    if ((fields ? fields->primitive_type : regs.primitive_type) == AmdGpu::PrimitiveType::None) {
        LOG_TRACE(Render_Vulkan, "Primitive type 'None' skipped");
        ScopedMarkerInsert("PrimitiveTypeNone");
        return false;
    }

    const bool cb_disabled =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    const auto depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    const auto stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    if (cb_disabled && (depth_copy || stencil_copy)) {
        // Games may disable color buffer and enable force depth/stencil dirty and valid to
        // do a copy from one depth-stencil surface to another, without a pixel shader.
        // We need to detect this case and perform the copy, otherwise it will have no effect.
        LOG_TRACE(Render_Vulkan, "Performing depth-stencil override copy");
        DepthStencilCopy(depth_copy, stencil_copy);
        return false;
    }

    return true;
}

template <typename Memo>
bool Rasterizer::RevalidateTarget(Memo& memo, u64 generation) {
    // Images were (un)registered since: an exact match still registered is what FindImage
    // would find again (TextureCache::IsExactMatch). ~0: invalidated, never revalidated.
    if (!memo.exact || memo.generation == ~0ULL || !MemoRevalidation() ||
        !texture_cache.IsRegisteredImage(memo.image_id, memo.uid)) {
        return false;
    }
    memo.generation = generation;
    ++target_lookups_revalidated;
    return true;
}

template <typename... Parts>
VideoCore::ImageId Rasterizer::FindTargetMemoized(VideoCore::TextureCache::ImageDesc& desc,
                                                  LastTarget& last, auto&& make_desc,
                                                  const Parts&... parts) {
    static_assert((sizeof(Parts) + ...) <= 256, "target memo key too large");
    std::array<u8, 256> key{};
    u32 key_size = 0;
    const auto append = [&](const auto& part) {
        std::memcpy(key.data() + key_size, &part, sizeof(part));
        key_size += sizeof(part);
    };
    (append(parts), ...);
    const u64 generation = texture_cache.RegistryGeneration();
    const bool memo_enabled = !BbToggle::Disabled(BbToggle::TextureBindingMemo);
    if (memo_enabled && last.key_size == key_size &&
        std::memcmp(last.key.data(), key.data(), key_size) == 0 &&
        (last.generation == generation || RevalidateTarget(last, generation))) {
        texture_cache.MarkFound(last.image_id);
        return last.image_id;
    }
    const auto remember = [&](VideoCore::ImageId image_id, bool exact, u64 uid) {
        last.key = key;
        last.key_size = key_size;
        last.generation = generation;
        last.image_id = image_id;
        last.exact = exact;
        last.uid = uid;
    };
    u64 hash = 0xCBF29CE484222325ull;
    for (u32 i = 0; i < key_size; i += 8) {
        u64 word;
        std::memcpy(&word, key.data() + i, 8);
        hash = (hash ^ word) * 0x100000001B3ull;
        hash ^= hash >> 29;
    }
    auto& memo = target_memo[hash % target_memo.size()];
    if (memo_enabled && memo.key_size == key_size &&
        std::memcmp(memo.key.data(), key.data(), key_size) == 0 &&
        (memo.generation == generation || RevalidateTarget(memo, generation))) {
        desc = memo.desc;
        texture_cache.MarkFound(memo.image_id);
        remember(memo.image_id, memo.exact, memo.uid);
        return memo.image_id;
    }
    make_desc();
    const auto range = desc.view_info.range;
    const VideoCore::ImageId image_id = texture_cache.FindImage(desc);
    if (generation == texture_cache.RegistryGeneration()) {
        // FindImage moved no view into another image's mips or layers, and found the
        // registered image of exactly this description.
        const bool exact =
            desc.view_info.range == range && texture_cache.IsExactMatch(image_id, desc.info);
        memo.key = key;
        memo.key_size = key_size;
        memo.generation = generation;
        memo.image_id = image_id;
        memo.exact = exact;
        memo.uid = texture_cache.ImageUid(image_id);
        memo.desc = desc;
        remember(image_id, exact, memo.uid);
    } else {
        last.generation = ~0ULL;
    }
    return image_id;
}

namespace {
bool DepthTargetWanted(const AmdGpu::Regs& regs) {
    return (regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
           (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid());
}

template <typename T> u32 RawWord(const T& reg) {
    static_assert(sizeof(T) == sizeof(u32) && std::is_trivially_copyable_v<T>);
    return std::bit_cast<u32>(reg);
}
}

void Rasterizer::FindTargets(const GraphicsPipeline* pipeline) {
    BbEngine::GxWholeTargets::NotePrepare(whole_t.chain);
    if (target_run == BbEngine::TargetRun::Off) [[likely]] {
        LookUpTargets(pipeline);
        return;
    }
    RunTargets(pipeline);
}

BbEngine::TargetRun::Answer Rasterizer::TargetAnswer(u32 colors) {
    BbEngine::TargetRun::Answer answer;
    const auto fill = [this](BbEngine::TargetRun::Slot& slot, VideoCore::ImageId id,
                             const VideoCore::TextureCache::ImageDesc& desc) {
        if (!id) return;
        const auto& image = texture_cache.GetImage(id);
        const auto& range = desc.view_info.range;
        slot.present = true;
        slot.uid = texture_cache.ImageUid(id);
        slot.format = u32(image.info.pixel_format);
        slot.width = image.info.size.width;
        slot.height = image.info.size.height;
        slot.depth = image.info.size.depth;
        slot.base_level = range.base.level;
        slot.levels = range.extent.levels;
        slot.base_layer = range.base.layer;
        slot.layers = range.extent.layers;
    };
    for (u32 cb = 0; cb < colors; ++cb) {
        fill(answer.slots[cb], cb_descs[cb].first, cb_descs[cb].second);
    }
    fill(answer.slots[BbEngine::TargetRun::kDepthSlot], db_desc.first, db_desc.second);
    return answer;
}

void Rasterizer::TakeRunTargets(u32 colors) {
    auto& dc = Dc();
    const auto take = [&](VideoCore::ImageId id) {
        if (!id) return;
        dc.bound_images.emplace_back(id);
        texture_cache.MarkFound(id);
        texture_cache.GetImage(id).binding.is_target = 1u;
    };
    for (u32 cb = 0; cb < colors; ++cb) {
        take(cb_descs[cb].first);
    }
    take(db_desc.first);
}

void Rasterizer::RunTargets(const GraphicsPipeline* pipeline) {
    namespace Run = BbEngine::TargetRun;
    static_assert(sizeof(AmdGpu::ColorBuffer) % sizeof(u32) == 0);
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = Regs();
    const u32 colors = std::min<u32>(std::bit_width(u32(key.mrt_mask)), Run::kColorSlots);
    const bool depth = DepthTargetWanted(regs);
    Run::Header header;
    header.mrt_mask = u32(key.mrt_mask);
    header.color_control = RawWord(regs.color_control);
    header.target_mask = RawWord(regs.color_target_mask);
    header.depth_control = RawWord(regs.depth_control);
    header.depth_used = depth;
    for (u32 cb = 0; cb < colors; ++cb) {
        header.extents[cb] = CbExtent(cb).raw;
    }
    if (depth) {
        header.extents[Run::kDepthSlot] = DbExtent().raw;
    }
    std::array<Run::Part, 5> parts{};
    u32 count = 0;
    parts[count++] = {&header, u32(sizeof header)};
    parts[count++] = {regs.color_buffers, u32(colors * sizeof(regs.color_buffers[0]))};
    if (depth) {
        parts[count++] = {&regs.depth_buffer, u32(sizeof regs.depth_buffer)};
        parts[count++] = {&regs.depth_view, u32(sizeof regs.depth_view)};
        parts[count++] = {&regs.depth_htile_data_base, u32(sizeof regs.depth_htile_data_base)};
    }
    const std::span<const Run::Part> inputs(parts.data(), count);
    const bool memo_on = !BbToggle::Disabled(BbToggle::TextureBindingMemo);
    const u64 generation = texture_cache.RegistryGeneration();
    const Run::Miss miss = Run::Classify(target_run_saved, inputs, generation, memo_on);
    const Run::Use use = Run::Judge(BbEngine::ProofBox::Live(target_run), miss);
    target_run_tally.Note(miss, use);
    if (use == Run::Use::Share) {
        TakeRunTargets(colors);
    } else {
        Run::Answer shared;
        if (use == Run::Use::LookupAndCheck) {
            shared = TargetAnswer(colors);
        }
        LookUpTargets(pipeline);
        if (use == Run::Use::LookupAndCheck) {
            const Run::Answer fresh = TargetAnswer(colors);
            const Run::Contrast contrast = Run::Differences(shared, fresh, colors);
            target_run_tally.NoteCheck(contrast);
            if (target_run_step) {
                BbEngine::Batch::Note(target_run_step, contrast.slots == 0);
            }
            if (contrast.slots && !target_run_first_shown) {
                target_run_first_shown = true;
                char line[768];
                Run::FormatDifference(line, sizeof line, shared, fresh, contrast);
                std::printf("%s\n", line);
            }
        }
        Run::Settle(target_run_saved, inputs, memo_on, generation, texture_cache.RegistryGeneration());
    }
    if (target_run_tally.Due()) {
        Run::Publish(target_run_tally, Run::g_totals);
    }
}

void Rasterizer::LookUpTargets(const GraphicsPipeline* pipeline) {
    auto& dc = Dc();
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = Regs();
    const auto* fields = DrawFields(BbEngine::GxDrawState::Reader::FindTargets);
    const auto& target_masks = fields ? fields->color_target_mask : regs.color_target_mask;
    const auto& depth = fields ? fields->depth_control : regs.depth_control;
    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;
    for (s32 cb = 0; cb < std::bit_width(key.mrt_mask); ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask = target_masks.GetMask(cb);
        if (skip_cb_binding || !col_buf || !target_mask || (key.mrt_mask & (1 << cb)) == 0) {
            image_id = {};
            if (cb == 0) {
                cb0_uid = 0;
            }
            continue;
        }
        const auto& hint = CbExtent(cb);
        const u32 tag = 1;
        image_id = dc.bound_images.emplace_back(FindTargetMemoized(
            desc, last_targets[cb], [&] { std::construct_at(&desc, col_buf, hint); }, tag,
            col_buf, hint));
        auto& image = texture_cache.GetImage(image_id);
        BbEngine::GxTextureViews::Moved(image.view_entry);
        image.binding.is_target = 1u;
        if (cb == 0) {
            cb0_uid = image.image_uid;
        }
    }

    if ((depth.depth_enable && regs.depth_buffer.DepthValid()) ||
        (depth.stencil_enable && regs.depth_buffer.StencilValid())) {
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& hint = DbExtent();
        auto& [image_id, desc] = db_desc;
        const u32 tag = 2;
        image_id = dc.bound_images.emplace_back(FindTargetMemoized(
            desc, last_targets[AmdGpu::NUM_COLOR_BUFFERS],
            [&] {
                std::construct_at(&desc, regs.depth_buffer, regs.depth_view, depth,
                                  htile_address, hint);
            },
            tag, regs.depth_buffer, regs.depth_view, depth, htile_address, hint));
        auto& image = texture_cache.GetImage(image_id);
        BbEngine::GxTextureViews::Moved(image.view_entry);
        image.binding.is_target = 1u;
    } else {
        db_desc.first = {};
    }
}

void Rasterizer::PrepareRenderState(const GraphicsPipeline* pipeline) {
    BB_SECTION(PrepareRenderState);
    // Prefetch render targets to handle overlaps with bound textures (e.g. mipgen)
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = Regs();
    const auto* fields = DrawFields(BbEngine::GxDrawState::Reader::PrepareRenderState);
    EffectsBeforeTargets(pipeline);
    if (regs.color_control.degamma_enable) {
        LOG_WARNING(Render_Vulkan, "Color buffers require gamma correction");
    }

    if (whole_b.draw_carried) [[unlikely]] {
        WholeTargets(pipeline);
    } else {
        FindTargets(pipeline);
    }
    // bbport: the G-buffer pass (5+ color targets) holds the scene depth, and its constants the
    // main camera (shadow passes bind the same layout with the light's camera).
    gbuffer_draw = camera_motion->Enabled() && std::popcount(key.mrt_mask) >= 5 && db_desc.first;
    if (gbuffer_draw) {
        const auto& vp = fields ? fields->viewports0 : regs.viewports[0];
        camera_motion->OnGBufferPass(db_desc.first, vp.xscale < 0.0f ? -1.0f : 1.0f,
                                     vp.yscale < 0.0f ? -1.0f : 1.0f);
    }
    EffectsAfterTargets(pipeline);
    if (upscaler->Enabled() && cb_descs[0].first) {
        upscaler->OnColorTarget(cb_descs[0].first);
    }
    // bbport: scene color: a full-size RGBA16F target drawn with the scene depth.
    if (upscaler->Enabled() && db_desc.first && db_desc.first == camera_motion->Depth() &&
        cb_descs[0].first && std::popcount(key.mrt_mask) <= 2) {
        const auto& color = texture_cache.GetImage(cb_descs[0].first);
        const auto& depth = texture_cache.GetImage(db_desc.first);
        if (color.info.pixel_format == vk::Format::eR16G16B16A16Sfloat &&
            color.info.size.width == depth.info.size.width &&
            color.info.size.height == depth.info.size.height) {
            upscaler->OnSceneColor(cb_descs[0].first);
            // Blended geometry without depth writes (not full-screen passes): transparents and
            // effects start. Blended layers writing depth (decals, wet/blood ground) are
            // surfaces and stay in the history.
            const auto& blend0 = fields ? fields->blend_control[0] : regs.blend_control[0];
            const auto& depth_ctl = fields ? fields->depth_control : regs.depth_control;
            if (blend0.enable && !regs.color_buffers[0].info.blend_bypass && !depth_ctl.depth_write_enable &&
                (regs.num_indices > 6 || regs.num_instances.NumInstances() > 1)) {
                EffectsBlendedScene();
                upscaler->OnBlendedSceneDraw();
            } else if (regs.num_indices <= 6 && regs.num_instances.NumInstances() <= 1) {
                // A full-screen pass over the scene (the fog composite): the transparents are in.
                upscaler->OnSceneComposite();
            }
        }
    }
}

void Rasterizer::NotifyUiDraw(const GraphicsPipeline* pipeline) {
    if (!upscaler->Enabled()) return;
    const auto& key = pipeline->GetGraphicsKey();
    const auto vs_hash = pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash;
    const auto& regs = Regs();
    const auto* fields = DrawFields(BbEngine::GxDrawState::Reader::NotifyUiDraw);
    const auto& depth = fields ? fields->depth_control : regs.depth_control;
    if (key.mrt_mask != 0) {
        upscaler->NoteProbeDraw(cb_descs[0].first, vs_hash, pipeline->GetStage(Shader::SwStage::Fragment).pgm_hash);
    }
    if (!UiComposition::ObserveDraw(key.mrt_mask, vs_hash, depth.stencil_enable))
        return;
    auto color = cb_descs[0].first;
    // A stencil-only pipeline does not resolve colour bindings. Reuse a previous
    // colour only if it is still the engine's bound target, never another pass's.
    if (key.mrt_mask == 0 && color) {
        const auto* image = cb0_uid ? texture_cache.TryGetImage(color, cb0_uid) : nullptr;
        if (!image || False(image->flags & VideoCore::ImageFlagBits::Registered) || !regs.color_buffers[0] ||
            image->info.guest_address != regs.color_buffers[0].Address()) {
            color = {};
        }
    }
    const auto& viewport = fields ? fields->viewports0 : regs.viewports[0];
    upscaler->OnDraw(vs_hash, color, db_desc.first,
                     UiComposition::NativeViewport(viewport.xscale * 2, viewport.yscale * 2),
                     UiComposition::WidenedUiViewport(viewport.xscale * 2, viewport.yscale * 2));
}

static std::pair<u32, u32> GetDrawOffsets(
    const AmdGpu::Regs& regs, const Shader::Info& info,
    const std::optional<Shader::Gcn::FetchShaderData>& fetch_shader) {
    u32 vertex_offset = regs.index_offset;
    u32 instance_offset = 0;
    if (fetch_shader) {
        if (vertex_offset == 0 && fetch_shader->vertex_offset_sgpr != -1) {
            vertex_offset = info.UserData()[fetch_shader->vertex_offset_sgpr];
        }
        if (fetch_shader->instance_offset_sgpr != -1) {
            instance_offset = info.UserData()[fetch_shader->instance_offset_sgpr];
        }
    }
    return {vertex_offset, instance_offset};
}

void Rasterizer::EliminateFastClear() {
    auto& col_buf = Regs().color_buffers[0];
    if (!col_buf || !col_buf.info.fast_clear) {
        return;
    }
    VideoCore::TextureCache::ImageDesc desc(col_buf, CbExtent(0));
    const auto image_id = texture_cache.FindImage(desc);
    const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
    if (!texture_cache.IsMetaCleared(col_buf.CmaskAddress(), col_buf.view.slice_start)) {
        return;
    }
    for (u32 slice = col_buf.view.slice_start; slice <= col_buf.view.slice_max; ++slice) {
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);
    }
    auto& image = texture_cache.GetImage(image_id);
    const auto clear_value = LiverpoolToVK::ColorBufferClearValue(col_buf);

    ScopeMarkerBegin(fmt::format("EliminateFastClear:MRT={:#x}:M={:#x}", col_buf.Address(),
                                 col_buf.CmaskAddress()));
    runtime.ClearImage(&image, desc.view_info.range, clear_value);
    ScopeMarkerEnd();
}

// bbport: two-stage draw pipeline (vk_draw_pipe.h). Packet layout, 8-byte aligned parts:
// DrawPacket, u16 block indices, u32 block words (RegDirty::BlockWords each), then per stage a
// PacketStage with its user data and flattened user data, then (verification) the full file.
namespace {
enum class PacketKind : u32 { Draw, Task, Dispatch, Special, Indirect, IndirectDispatch, Registers };
struct TaskPacket {
    PacketKind kind;
    u32 size;
    Rasterizer::OrderedTask task;
};
struct DrawPacket {
    PacketKind kind;
    const Pipeline* pipeline;
    const PreparedDraw* prepared;
    u32 index_offset;
    u8 is_indexed;
    u8 regs_reset;
    u16 num_blocks;
    u32 num_stages;
    u32 verify;
    std::array<AmdGpu::CbDbExtent, AmdGpu::NUM_COLOR_BUFFERS> cb_extent;
    AmdGpu::CbDbExtent db_extent;
    u32 num_vsharps; ///< V#s of the vertex streams, after the indirect arguments
    u32 num_gx_registers;
    u64 index_key;
    u64 index_handle;
    u32 num_vhandles;
    u32 num_view_keys;
    u8 whole_cover;
    u8 whole_carried;
    u8 whole_withheld;
    u64 ring_end; ///< constant ring position after this packet's copies
};
struct PacketStage {
    const Shader::Info* info;
    VAddr pgm_base;
    u32 ud_size;
    u32 flat_size;
    u32 num_ring;
    u32 pad;
};
constexpr u32 AlignPacket(u32 size) {
    return (size + 7) & ~7u;
}
u32 VerifyInterval() {
    static const u32 interval = [] {
        const char* env = std::getenv("BB_PIPE_VERIFY");
        return env ? static_cast<u32>(std::strtoul(env, nullptr, 10)) : 0u;
    }();
    return interval;
}
} // namespace

bool Rasterizer::DrawPipeWanted() {
    const char* env = std::getenv("BB_DRAW_PIPE");
    if (env && env[0]) {
        return env[0] == '1';
    }
    // Stage B spins while draws flow. Measured ahead with 16 threads (+19%) and with 4 cores /
    // 8 threads (taskset, Steam Deck-like: +18%).
    return BbThreads::Available() >= 8;
}

bool Rasterizer::UseDrawPipe() const {
    return draw_pipe && !host_markers_enabled && !BbToggle::Disabled(BbToggle::DrawPipeline);
}

bool Rasterizer::OnStageA() const {
    return std::this_thread::get_id() == liverpool->GetGpuCommandProcessorThread();
}

namespace {
/// Stage A: cycles waited per drain site (BB_FRAME_STATS), keyed by function name and line.
std::unordered_map<const char*, std::unordered_map<u32, u64>> drain_sites;
} // namespace

void Rasterizer::DrainDrawPipe(u32 reason, u32 line, const char* function) {
    if (!draw_pipe || !OnStageA()) {
        return;
    }
    const bool stats = Lantern::Switches::Get().frame_stats;
    if (!stats) {
        draw_pipe->Drain(reason);
        return;
    }
    const u64 before = draw_pipe->drain_cycles;
    draw_pipe->Drain(reason);
    if (const u64 waited = draw_pipe->drain_cycles - before) {
        drain_sites[function][line] += waited;
        static const bool pipe_census = BbEngine::PipeCensus::On();
        if (pipe_census) {
            BbEngine::PipeCensus::NoteStageAWait(waited);
        }
    }
}

bool Rasterizer::IsGpuSideThread() const {
    // bbport: a copy thread working for one of them (BbCopy::ForGpuSide) too.
    return OnStageA() || DrawPipe::OnStageB() || BbCopy::ForGpuSide();
}

bool Rasterizer::IsGpuSideThreadId(u32 tid) const {
    // The userfaultfd thread handles the fault while the faulting thread waits: without locks
    // only if that thread owns the caches. The GPU command thread does not while the draw
    // recording thread may be running, so its faults take the locked path of guest threads.
    if (draw_pipe) {
        return tid == draw_pipe->StageBThreadId();
    }
    return tid == liverpool->GetGpuCommandProcessorThreadId();
}

void Rasterizer::NotePendingGpuWrite(VAddr address, u64 size, u8 writer) {
    NoteConstantsWritten();
    if (!draw_pipe || !size) {
        return;
    }
    BbEngine::GxObjects::NoteGpuWrite(address, size);
    if (ring_writes && !gx_ring.Known()) {
        u64 bytes = 0;
        BbEngine::GxObjects::UploadArena(&gx_ring.base, &bytes);
        gx_ring.end = gx_ring.base + bytes;
    }
    if (ring_writes && gx_ring.Known() &&
        BbEngine::RingConstants::Overlaps(address, size, gx_ring.base, gx_ring.end - gx_ring.base) &&
        ring_writes->Push({address, size, draw_pipe->NextPacket(), static_cast<BbEngine::RingConstants::Writer>(writer)},
                          [this](u64 packet) { return draw_pipe->ReachedPacket(packet); })) {
        ring_tally.Add(BbEngine::RingConstants::QueueOverwritten);
    }
    // Numbered by packet (a position, the packet's start, counted as reached once the packet
    // before it had run, while this one was not recorded yet), in hashed granules: a lookup per
    // constant binding instead of a scan of the writes (a list scan was ~5% of this thread).
    newest_pending_write = draw_pipe->NextPacket();
    pending_write_table.Note(address, size, newest_pending_write);
    const u64 first = address >> 20, last = (address + size - 1) >> 20;
    for (u64 g = first; g <= last && g - first < 64; ++g) {
        const u64 at = std::min<u64>(g, gpu_written_granules.size() * 64 - 1);
        gpu_written_granules[at >> 6] |= u64(1) << (at & 63);
    }
}

bool Rasterizer::ReadTrackingFiltered() {
    static const bool filtered = [] {
        const char* env = std::getenv("LANTERN_READ_FILTER");
        return !env || env[0] == '1';
    }();
    return filtered;
}

bool Rasterizer::WaitedOnBefore(VAddr address, u64 size) const {
    const u64 first = address >> WaitedGranuleShift, last = (address + size - 1) >> WaitedGranuleShift;
    if (last - first >= WaitedScanLimit) {
        return true;
    }
    for (u64 granule = first; granule <= last; ++granule) {
        if (waited_on[(granule >> 6) & (waited_on.size() - 1)] & (1ull << (granule & 63))) {
            return true;
        }
    }
    return false;
}

bool Rasterizer::NoteWaitedOn(VAddr address, u64 size) {
    bool fresh = false;
    for (u64 granule = address >> WaitedGranuleShift; granule <= (address + size - 1) >> WaitedGranuleShift; ++granule) {
        u64& word = waited_on[(granule >> 6) & (waited_on.size() - 1)];
        const u64 bit = 1ull << (granule & 63);
        fresh |= (word & bit) == 0;
        word |= bit;
    }
    return fresh;
}

void Rasterizer::NotePendingRead(VAddr address, u64 size) {
    if (draw_pipe && size && OnStageA()) {
        if (ReadTrackingFiltered() && !WaitedOnBefore(address, size)) {
            return;
        }
        pending_reads.Note(address, size, draw_pipe->NextPacket());
    }
}

void Rasterizer::WaitForPendingReads(VAddr address, u64 size) {
    NoteConstantsWritten();
    static const bool enabled = [] {
        const char* env = std::getenv("BB_CONSTRAM_PIPE");
        return !env || env[0] != '0';
    }();
    if (!draw_pipe || !OnStageA()) {
        return;
    }
    if (!enabled || !UseDrawPipe() || size == 0) {
        DrainDrawPipe(DrawPipe::ReasonConstRam);
        return;
    }
    if (ReadTrackingFiltered() && NoteWaitedOn(address, size)) {
        DrainDrawPipe(DrawPipe::ReasonConstRam);
        return;
    }
    const u64 packet = std::max(untracked_reads_packet, pending_reads.Newest(address, size));
    if (draw_pipe->ReachedPacket(packet)) {
        ++constram_waits_skipped;
        return;
    }
    static const bool pipe_census = BbEngine::PipeCensus::On();
    const u64 before = pipe_census ? draw_pipe->drain_cycles : 0;
    draw_pipe->WaitForPacket(packet, DrawPipe::ReasonConstRam);
    if (pipe_census && draw_pipe->drain_cycles != before) {
        BbEngine::PipeCensus::NoteStageAWait(draw_pipe->drain_cycles - before);
    }
}

void Rasterizer::NoteCommandWriteInOrder(VAddr addr, const void* data, u64 size) {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_CONSTRAM_PIPE");
        return !env || env[0] != '0';
    }();
    if (VideoCore::WriteTracking() || !IsMapped(addr, size)) {
        return;
    }
    if (!enabled || !UseDrawPipe() || !OnStageA() || size > 1_MB) {
        NoteCommandWrite(addr, data, size, false);
        return;
    }
    // The caches belong to the recording thread while it has packets: it updates them in order
    // (later packets see the new bytes there; the memory already holds them for this thread).
    struct Header {
        VAddr addr;
        u64 size;
    };
    thread_local std::vector<u8> payload;
    payload.resize(sizeof(Header) + size);
    const Header header{addr, size};
    std::memcpy(payload.data(), &header, sizeof(header));
    std::memcpy(payload.data() + sizeof(header), data, size);
    RunInOrder(
        [](Rasterizer& self, const u8* bytes) {
            Header write;
            std::memcpy(&write, bytes, sizeof(write));
            self.NoteCommandWrite(write.addr, bytes + sizeof(write), write.size, true);
        },
        payload.data(), static_cast<u32>(payload.size()), BbToggle::PipelinedTasks, false,
        "CommandWrite");
}

bool Rasterizer::PendingWriteOverlaps(VAddr address, u64 size) {
    if (!draw_pipe || size == 0) {
        return false;
    }
    if (ReadTrackingFiltered() && draw_pipe->ReachedPacket(newest_pending_write)) {
        return false;
    }
    const u64 packet = pending_write_table.Newest(address, size);
    return packet != 0 && !draw_pipe->ReachedPacket(packet);
}

void Rasterizer::CompareRingCopy(VAddr address, u64 size) {
    namespace Ring = BbEngine::RingConstants;
    const u64 clamped = memory->ClampRangeSize(address, size);
    const bool gpu_modified = buffer_cache.IsRegionGpuModified(address, clamped);
    const bool pending = PendingWriteOverlaps(address, clamped);
    u32 exact = 0;
    if (pending && ring_writes) {
        const auto reached = [this](u64 packet) { return draw_pipe->ReachedPacket(packet); };
        ring_writes->DropReached(reached);
        exact = ring_writes->ExactWriters(address, size, reached);
    }
    thread_local std::array<u8, VideoCore::BufferCache::STREAM_THRESHOLD> fast, general;
    Ring::Copy(fast.data(), address, size);
    memory->CopySparseMemory(address, general.data(), clamped);
    const u64 at = Ring::FirstDiffering(fast.data(), general.data(), clamped);
    const u8 reasons = Ring::Judge(clamped != size, gpu_modified, exact != 0, at != clamped);
    ring_tally.NoteCheck(reasons, pending && !exact, exact);
    if (reasons) {
        Ring::Difference difference{address, size, clamped, draw_pipe->NextPacket(), at, reasons, 0, 0, exact};
        if (at < clamped) {
            difference.fast_byte = fast[at];
            difference.general_byte = general[at];
        }
        Ring::RecordFirst(Ring::g_totals, difference);
    }
}

namespace {
template <class CopyFn>
struct ConstSkipRing {
    ConstantRing& ring;
    const CopyFn& copy;
    bool Live(u64 at) const {
        return ring.Reusable(at);
    }
    void Hold(u64 at) {
        ring.Hold(at);
    }
    bool Copy(u64 address, u64 size, u64& offset) {
        return copy(address, size, offset);
    }
    u64 LastAt() const {
        return ring.LastAbsolute();
    }
    const u8* Data(u64 offset) {
        return ring.Data(offset);
    }
};
}

void Rasterizer::CollectRingBindings(const Shader::Info& stage, const PreparedDraw* prepared,
                           boost::container::static_vector<RingBinding, Shader::NUM_BUFFERS>& out) {
    const PreparedStage* prepared_stage = nullptr;
    if (prepared && !BbToggle::Disabled(BbToggle::PreparedResources)) {
        for (u32 i = 0; i < prepared->num_stages; ++i) {
            const auto& candidate = prepared->stages[i];
            if (&candidate.program->info == &stage &&
                candidate.num_buffers == stage.buffers.size()) {
                prepared_stage = &candidate;
                break;
            }
        }
    }
    const u64 alignment = std::max<u64>(instance.StorageMinAlignment(),
                                        instance.UniformMinAlignment());
    const auto* gx = static_cast<const BbEngine::GxBindings::State*>(gx_state);
    const u32 gx_stage = stage.sw_stage == Shader::SwStage::Vertex     ? 0
                         : stage.sw_stage == Shader::SwStage::Fragment ? 1
                                                                       : 2;
    const bool tracked = gx && gx_stage < 2 && BbEngine::GxRecords::ConstantsTracked();
    const bool skip_versions = const_skip != BbEngine::ConstSkip::Off && gx && gx_stage < 2 &&
                               BbEngine::GxRecords::KeysCaptured();
    std::array<std::pair<VAddr, u32>, 16> versions{};
    u32 num_versions = 0;
    if (tracked || skip_versions) {
        const auto& gs = gx->stages[gx_stage];
        for (u32 slot = 0; slot < 16; ++slot) {
            const u8 at = gs.constants[slot];
            if (at == BbEngine::GxBindings::kUnbound || at >= gx->descriptors) {
                continue;
            }
            const u32* words = gx->words[at];
            versions[num_versions++] = {VAddr(words[0]) | (VAddr(words[1] & 0xfff) << 32),
                                        gs.constant_versions[slot]};
        }
        if (!BbEngine::GxRecords::Intact()) {
            num_versions = 0;
        }
    }
    std::array<std::pair<VAddr, u32>, 16> home_slots{};
    u32 num_homes = 0;
    if (homes && constant_homes != BbEngine::GxConstantHomes::Off && gx && gx_stage < 2 && BbEngine::GxRecords::Intact()) {
        const auto& gs = gx->stages[gx_stage];
        for (u32 slot = 0; slot < 16; ++slot) {
            const u8 at = gs.constants[slot];
            if (!gs.constant_homes[slot] || at == BbEngine::GxBindings::kUnbound || at >= gx->descriptors) {
                continue;
            }
            const u32* words = gx->words[at];
            home_slots[num_homes++] = {VAddr(words[0]) | (VAddr(words[1] & 0xfff) << 32), gs.constant_homes[slot]};
        }
    }
    const auto version_of = [&](VAddr address, u32& version) {
        for (u32 i = 0; i < num_versions; ++i) {
            if (versions[i].first == address) {
                version = versions[i].second;
                return true;
            }
        }
        return false;
    };
    const auto written_by_gpu = [&](VAddr address, u64 size) {
        const u64 first = address >> 20, last = (address + size - 1) >> 20;
        for (u64 g = first; g <= last; ++g) {
            const u64 at = std::min<u64>(g, gpu_written_granules.size() * 64 - 1);
            if (gpu_written_granules[at >> 6] >> (at & 63) & 1) {
                return true;
            }
        }
        return false;
    };
    const auto copy_slot = [&](VAddr address, u64 size) -> ConstantCopy& {
        const u64 key = (address >> 4) ^ (size << 40);
        return constant_copies[(key * 0x9E3779B97F4A7C15ull) >> 52];
    };
    const auto reuse = [&](u32 index, VAddr address, u64 size) {
        u32 version;
        if (!tracked || !num_versions || !version_of(address, version)) {
            return false;
        }
        auto& memo = copy_slot(address, size);
        const bool known = memo.address == address && memo.size == size && memo.version == version &&
                           constant_ring->Reusable(memo.at) && !written_by_gpu(address, size);
        if (!known) {
            BbEngine::GxRecords::NoteConstant(false, false, true, address, u32(size));
            return false;
        }
        const bool check = memo.hash != 0;
        bool same = true;
        if (check && memory->IsValidGpuMapping(address, size)) {
            same = (XXH3_64bits(reinterpret_cast<const void*>(address), size) | 1) == memo.hash;
            if (same && !BbEngine::GxRecords::Compared()) {
                memo.hash = 0;
            }
        }
        BbEngine::GxRecords::NoteConstant(same, check, same, address, u32(size));
        if (!same) {
            memo.address = 0;
            return false;
        }
        constant_ring->Hold(memo.at);
        out.push_back({index, static_cast<u32>(size), memo.offset, address});
        return true;
    };
    const auto timed_upload = [&](auto&& body, const void* source, u64 size) {
        const u64 start = __rdtsc();
        const bool done = body();
        if (done) {
            NoteConstUpload(*const_share_a, BbEngine::StageBCounts::g_totals.share_a, source, size,
                            __rdtsc() - start);
        }
        return done;
    };
    const auto copy_plain = [&](u32 index, const void* source, VAddr address, u64 size) {
        const auto offset = constant_ring->Allocate(size, alignment);
        if (!offset) {
            return false;
        }
        u8* dst = constant_ring->Data(*offset);
        if (source) {
            std::memcpy(dst, source, size);
        } else {
            memory->CopySparseMemory(address, dst, size);
        }
        constant_ring->Flush(*offset, size);
        out.push_back({index, static_cast<u32>(size), *offset, address});
        if (const_census && !source) {
            BbEngine::ConstCensus::Range ring;
            BbEngine::GxObjects::UploadArena(&ring.base, &ring.bytes);
            BbEngine::ConstCensus::Count(
                BbEngine::ConstCensus::Classify(address, ring, BbEngine::GxObjects::BufferAt), size);
        }
        u32 version;
        if (!source && tracked && num_versions && version_of(address, version)) {
            const bool hashed = (BbEngine::GxRecords::Compared() || (++constant_checks & 63) == 0) &&
                                memory->IsValidGpuMapping(address, size);
            copy_slot(address, size) = {
                address, static_cast<u32>(size), version, constant_ring->LastAbsolute(), *offset,
                hashed ? XXH3_64bits(reinterpret_cast<const void*>(address), size) | 1 : 0};
        }
        return true;
    };
    const auto copy = [&](u32 index, const void* source, VAddr address, u64 size) {
        if (!stageb_counts) {
            return copy_plain(index, source, address, size);
        }
        const void* bytes = source ? source : GuestHashSource(address, size);
        return timed_upload([&] { return copy_plain(index, source, address, size); }, bytes, size);
    };
    // Compute stages may run as HLE copy shaders, which read their buffers on the recording
    // thread whether or not they were copied here.
    const bool hle_candidate = stage.sw_stage == Shader::SwStage::Compute;
    if (hle_candidate) {
        ++const_submission;
    }
    const auto copy_once = [&](u32 index, VAddr address, u64 size) {
        namespace Sub = BbEngine::ConstSubmit;
        if (const_submit == Sub::Off || hle_candidate) {
            return copy(index, nullptr, address, size);
        }
        Sub::Entry& entry = (*const_submit_entries)[Sub::SlotOf(address, size)];
        const Sub::Now now{const_submission, const_gpu_writes.load(std::memory_order_relaxed)};
        const Sub::Miss miss =
            Sub::Classify(entry, address, size, now, [this](u64 at) { return constant_ring->Reusable(at); });
        const Sub::Use use = Sub::Judge(BbEngine::ProofBox::Live(const_submit), miss);
        const_submit_tally.Note(miss, use);
        if (const_submit_tally.Due()) {
            Sub::Publish(const_submit_tally, Sub::g_totals);
        }
        if (use == Sub::Use::Share) {
            constant_ring->Hold(entry.at);
            out.push_back({index, static_cast<u32>(size), entry.offset, address});
            return true;
        }
        if (!copy(index, nullptr, address, size)) {
            return false;
        }
        const u64 fresh = out.back().offset;
        if (use == Sub::Use::CopyAndCheck) {
            const u8* first = constant_ring->Data(entry.offset);
            const u8* now_bytes = constant_ring->Data(fresh);
            const u64 at = Sub::FirstDiffering(first, now_bytes, size);
            const_submit_tally.NoteCheck(size, at);
            if (const_submit_step) {
                BbEngine::Batch::Note(const_submit_step, at >= size);
            }
            if (at < size && !const_submit_first_shown) {
                const_submit_first_shown = true;
                char line[384];
                Sub::FormatDifference(line, sizeof line,
                                      Sub::Difference{address, size, const_submission, at, first[at], now_bytes[at]});
                std::printf("%s\n", line);
            }
        } else {
            Sub::Remember(entry, address, size, now, constant_ring->LastAbsolute(), fresh);
        }
        return true;
    };
    for (u32 index = 0; index < stage.buffers.size(); ++index) {
        const auto& desc = stage.buffers[index];
        if (desc.IsSpecial()) {
            if (desc.buffer_type == Shader::BufferType::Flatbuf &&
                !stage.flattened_ud_buf.empty()) {
                copy(index, stage.flattened_ud_buf.data(), 0,
                     stage.flattened_ud_buf.size() * sizeof(u32));
            }
            continue;
        }
        const auto vsharp = prepared_stage ? prepared_stage->buffer_sharps[index]
                                           : desc.GetSharp(stage);
        const VAddr address = vsharp.base_address;
        if (address == 0 || vsharp.GetSize() == 0) {
            continue;
        }
        if (num_homes) {
            u32 home = 0;
            for (u32 i = 0; i < num_homes && !home; ++i) {
                home = home_slots[i].first == address ? home_slots[i].second : 0;
            }
            if (home) {
                const u64 raw = vsharp.GetSize();
                const bool plain = !desc.is_written && !hle_candidate && raw <= VideoCore::BufferCache::STREAM_THRESHOLD &&
                                   !buffer_cache.IsRegionGpuModified(address, raw) && !PendingWriteOverlaps(address, raw);
                if (constant_homes == BbEngine::GxConstantHomes::On && plain) {
                    out.push_back({index, static_cast<u32>(raw), BbEngine::GxConstantHomes::RingOffset(home), address});
                    NotePendingRead(address, raw);
                    continue;
                }
                if (constant_homes == BbEngine::GxConstantHomes::Compare) {
                    CheckHome(home, address, raw, plain);
                }
            }
        }
        if (ring_watch) {
            namespace Ring = BbEngine::RingConstants;
            if (!gx_ring.Known()) {
                u64 bytes = 0;
                BbEngine::GxObjects::UploadArena(&gx_ring.base, &bytes);
                gx_ring.end = gx_ring.base + bytes;
            }
            const u64 raw = vsharp.GetSize();
            const Ring::Route route = Ring::Decide(Ring::Mode(ring_constants), ring_counting,
                                                   !desc.is_written && !hle_candidate, gx_ring, address, raw,
                                                   VideoCore::BufferCache::STREAM_THRESHOLD);
            ring_tally.Note(route);
            const auto publish_due = [&] {
                if (ring_tally.Due()) {
                    Ring::Publish(ring_tally, Ring::g_totals, Ring::Mode(ring_constants));
                }
            };
            if (route == Ring::Route::Fast && const_skip != BbEngine::ConstSkip::Off) {
                namespace Skip = BbEngine::ConstSkip;
                const auto skip_copy = [&](u64 from, u64 bytes, u64& offset) {
                    const auto body = [&] {
                        const auto at = constant_ring->Allocate(bytes, alignment);
                        if (!at) {
                            return false;
                        }
                        Ring::Copy(constant_ring->Data(*at), from, bytes);
                        constant_ring->Flush(*at, bytes);
                        offset = *at;
                        return true;
                    };
                    return !stageb_counts ? body() : timed_upload(body, GuestHashSource(from, bytes), bytes);
                };
                ConstSkipRing<decltype(skip_copy)> skip_ring{*constant_ring, skip_copy};
                u32 version = 0;
                const bool versioned = num_versions && version_of(address, version);
                const Skip::Outcome got =
                    Skip::Serve(BbEngine::ProofBox::Live(const_skip), (*const_skip_memos)[Skip::SlotOf(address, raw)], const_skip_tally, skip_ring,
                                address, raw, versioned, version, versioned && written_by_gpu(address, raw));
                if (got.served != Skip::Served::Full) {
                    if (got.checked) {
                        if (const_skip_step) {
                            BbEngine::Batch::Note(const_skip_step, !got.differ);
                        }
                        if (got.differ) {
                            Skip::RecordFirst(Skip::g_totals, got.difference);
                        }
                    }
                    if (const_skip_tally.Due()) {
                        Skip::Publish(const_skip_tally, Skip::g_totals);
                    }
                    out.push_back({index, static_cast<u32>(raw), got.offset, address});
                    if (got.served == Skip::Served::Copied) {
                        ring_tally.Add(Ring::Fast);
                    }
                    publish_due();
                    continue;
                }
                ring_tally.Add(Ring::RingFull);
            } else if (route == Ring::Route::Fast) {
                const auto fast = [&] {
                    const auto offset = constant_ring->Allocate(raw, alignment);
                    if (!offset) {
                        return false;
                    }
                    Ring::Copy(constant_ring->Data(*offset), address, raw);
                    constant_ring->Flush(*offset, raw);
                    out.push_back({index, static_cast<u32>(raw), *offset, address});
                    return true;
                };
                if (!stageb_counts ? fast() : timed_upload(fast, GuestHashSource(address, raw), raw)) {
                    ring_tally.Add(Ring::Fast);
                    publish_due();
                    continue;
                }
                ring_tally.Add(Ring::RingFull);
            } else if (route == Ring::Route::Checked) {
                CompareRingCopy(address, raw);
            }
            publish_due();
        }
        const u64 size = memory->ClampRangeSize(address, vsharp.GetSize());
        if (desc.is_written) {
            NotePendingGpuWrite(address, size);
            continue;
        }
        if (BbCeStats::Enabled()) {
            BbCeStats::Check(size <= VideoCore::BufferCache::STREAM_THRESHOLD
                                 ? BbCeStats::RingConstants
                                 : BbCeStats::LargeBuffer,
                             address, size);
        }
        // The stream path of BufferCache::ObtainBuffer, taken here: small, read-only, not
        // written by the GPU (now or by work still queued for the recording thread). What is not
        // copied is read on the recording thread: a CPU write over these bytes on this thread
        // waits for the packet (WaitForPendingReads).
        if (!hle_candidate && size != 0 && size <= VideoCore::BufferCache::STREAM_THRESHOLD &&
            reuse(index, address, size)) {
            continue;
        }
        if (size == 0 || size > VideoCore::BufferCache::STREAM_THRESHOLD ||
            buffer_cache.IsRegionGpuModified(address, size) || PendingWriteOverlaps(address, size) ||
            !copy_once(index, address, size) || hle_candidate) {
            NotePendingRead(address, size);
        }
    }
}

void Rasterizer::PostDraw(const Pipeline* pipeline, const PreparedDraw* used_prepared,
                          bool is_indexed, u32 index_offset, const AmdGpu::ComputeProgram* cs,
                          const IndirectDraw* indirect) {
    auto& dirty = liverpool->pipe_dirty;
    if (!pipe_synced) {
        // Stage B has not run yet: its register copy starts as this one.
        pipe_regs = liverpool->regs;
        dirty.Clear();
        pipe_synced = true;
        if (BbEngine::GxRecords::WholeMode() != BbEngine::GxWhole::Mode::Off) {
            whole_sent = std::make_unique<AmdGpu::Regs>(liverpool->regs);
            whole_coverage = std::make_unique<BbEngine::GxWholeOwedBlocks::Coverage>(AmdGpu::Regs::NumRegs);
        }
    }
    namespace OB = BbEngine::GxWholeOwedBlocks;
    const u32 interval = VerifyInterval();
    const bool verify = interval && (draw_pipe->packets % interval) == 0;
    const BbEngine::GxWhole::Mode whole_mode = BbEngine::GxRecords::WholeMode();
    const bool will_carry = pipeline && !cs && !indirect && whole_cover == u8(BbEngine::GxWholeStageB::Cover::Carried) &&
                            whole_mode != BbEngine::GxWhole::Mode::Off;
    const bool judge = whole_sent && OB::Eligible(true, will_carry, dirty.reset,
                                                  whole_withhold_off.load(std::memory_order_seq_cst) ||
                                                      BbEngine::GxWholeRoute::Disabled());
    bool withhold = judge && whole_mode == BbEngine::GxWhole::Mode::Feed;
    u8 withheld_kind = u8(OB::Withheld::None);
    if (withhold && OB::SampleDraw(whole_judged++)) {
        withhold = false;
        withheld_kind = u8(OB::Withheld::Sample);
        ++whole_owed.samples;
    }
    bool covered_built = false;
    const auto build_coverage = [&] {
        thread_local std::array<BbEngine::GxWhole::Value, BbEngine::GxWholeStageB::kMaxValues> owed_values;
        thread_local std::array<OB::PreWrite, 160> owed_pre;
        const u32 value_count = BbEngine::GxWholeStageB::StageBOverlayValues(whole_carried, is_indexed, owed_values);
        const u32 pre_count = std::min<u32>(num_gx_registers, u32(owed_pre.size()));
        for (u32 i = 0; i < pre_count; ++i) {
            owed_pre[i] = {AmdGpu::Regs::ContextRegWordOffset + gx_registers[i].index, gx_registers[i].value};
        }
        whole_coverage->Build(std::span<const OB::PreWrite>(owed_pre.data(), pre_count),
                              std::span<const BbEngine::GxWhole::Value>(owed_values.data(), value_count));
        covered_built = true;
    };
    if (whole_sent) {
        ++whole_owed.packets;
        whole_owed.carried += will_carry;
        whole_owed.eligible += judge;
    }
    std::array<u16, AmdGpu::RegDirty::NumBlocks> blocks;
    auto& withheld = whole_withheld_blocks;
    u32 num_blocks = 0, num_withheld = 0;
    for (size_t block = dirty.blocks._Find_first(); block < dirty.blocks.size();
         block = dirty.blocks._Find_next(block)) {
        if (judge) {
            const u32 at = u32(block) * AmdGpu::RegDirty::BlockWords;
            OB::Verdict verdict = OB::Verdict::Withhold;
            if (std::memcmp(liverpool->regs.reg_array.data() + at, whole_sent->reg_array.data() + at,
                            AmdGpu::RegDirty::BlockWords * sizeof(u32)) != 0) {
                if (!covered_built) {
                    build_coverage();
                }
                verdict = whole_coverage->Judge(liverpool->regs.reg_array, whole_sent->reg_array, u32(block));
            }
            ++whole_owed.dirty_blocks;
            if (verdict == OB::Verdict::Withhold) {
                ++whole_owed.withheld_blocks;
                if (withhold) {
                    withheld[num_withheld++] = u32(block);
                    continue;
                }
            } else {
                ++whole_owed.sent[static_cast<std::size_t>(verdict)];
            }
        }
        blocks[num_blocks++] = static_cast<u16>(block);
    }
    whole_owed.withheld_draws += num_withheld != 0;
    const auto stages =
        pipeline ? pipeline->GetStages() : std::span<const Shader::Info* const>{};
    if (stageb_counts) {
        BbEngine::StageBCounts::NewDraw(*const_share_a);
        BbEngine::StageBCounts::MaybePublish(*const_share_a, BbEngine::StageBCounts::g_totals.share_a);
    }
    // Constants: copied here into the ring, the recording thread only binds them.
    thread_local std::array<boost::container::static_vector<RingBinding, Shader::NUM_BUFFERS>,
                            Shader::MaxStageTypes>
        rings;
    u32 num_stages = 0;
    u32 size = sizeof(DrawPacket) + AlignPacket(num_blocks * sizeof(u16)) +
               num_blocks * AmdGpu::RegDirty::BlockWords * sizeof(u32);
    for (const auto* stage : stages) {
        if (stage) {
            auto& ring = rings[num_stages];
            if (BbCeStats::Enabled()) {
                const auto ud = stage->UserData();
                for (size_t i = 0; i + 1 < ud.size(); ++i) {
                    const u64 value = u64(ud[i]) | u64(ud[i + 1]) << 32;
                    if (value >= 0x100000000ull && value < (1ull << 40)) {
                        BbCeStats::Check(BbCeStats::UserDataPointer, value, 64);
                    }
                }
                BbCeStats::Get().checks[BbCeStats::DmaStage]++;
                BbCeStats::Get().hits[0][BbCeStats::DmaStage] += stage->uses_dma ? 1 : 0;
            }
            ring.clear();
            if (constant_ring && !BbToggle::Disabled(BbToggle::ConstantRing)) {
                BbSections::ScopeA ring_scope{BbSections::ARing};
                CollectRingBindings(*stage, used_prepared, ring);
            } else {
                untracked_reads_packet = draw_pipe->NextPacket(); // bindings not listed
            }
            ++num_stages;
            size += sizeof(PacketStage) +
                    AlignPacket(u32(stage->user_data.size() + stage->flattened_ud_buf.size()) *
                                sizeof(u32)) +
                    u32(ring.size() * sizeof(RingBinding));
        }
    }
    if (cs) {
        size += AlignPacket(sizeof(AmdGpu::ComputeProgram));
    }
    if (indirect) {
        size += AlignPacket(sizeof(IndirectDraw));
        // The arguments are read on the recording thread.
        const u64 args_size = u64(std::max(indirect->stride, 4u)) * std::max(indirect->max_count, 1u);
        if (args_size <= 16_MB) {
            NotePendingRead(indirect->args, args_size);
        } else {
            untracked_reads_packet = draw_pipe->NextPacket();
        }
        if (indirect->count) {
            NotePendingRead(indirect->count, sizeof(u32));
        }
    }
    // bbport: the V#s of the vertex streams, read here from the tables the user data points to:
    // those tables are what the game's constant engine dumps (a ring of ~25 pages rewritten
    // ~14000 times a second). Read on the recording thread instead, a later dump had often
    // replaced them by then: depth of field drew its passes with another draw's vertices (a
    // flipped copy of the scene, streaks and blocks in the sky; issue #44). The streams' data and
    // the index buffer are still read there: a DumpConstRam over them waits for this packet.
    thread_local boost::container::static_vector<AmdGpu::Buffer, Shader::NUM_BUFFERS> vsharps;
    vsharps.clear();
    thread_local boost::container::static_vector<u64, Shader::NUM_BUFFERS> vkeys;
    vkeys.clear();
    thread_local boost::container::static_vector<u64, Shader::NUM_BUFFERS> vhandles;
    vhandles.clear();
    const bool handles = buffer_handles != BbEngine::GxBufferHandles::Off && gx_state;
    u64 index_handle = 0;
    const bool by_object = BbEngine::GxRecords::BindsByObject() && gx_state;
    const bool keyed = BbEngine::GxRecords::KeysCaptured() && gx_state;
    u64 index_key = 0;
    BbSections::ScopeA inputs_scope{BbSections::AInputs};
    if (pipeline && !pipeline->IsCompute()) {
        const auto* graphics = static_cast<const GraphicsPipeline*>(pipeline);
        if (const auto& fetch = graphics->GetFetchShader();
            fetch && fetch->attributes.size() <= vsharps.capacity()) {
            const auto& vs = graphics->GetStage(Shader::SwStage::Vertex);
            const auto* gx = static_cast<const BbEngine::GxBindings::State*>(gx_state);
            for (const auto& attrib : fetch->attributes) {
                u32 words[4];
                const bool recorded = gx && BbEngine::GxBindings::VertexWords(*gx, attrib.dword_offset, words);
                AmdGpu::Buffer buffer{};
                if (recorded) {
                    std::memcpy(&buffer, words, sizeof words);
                    buffer.base_address += attrib.inst_offset;
                    if (attrib.data_format) {
                        buffer.data_format = attrib.data_format;
                        buffer.num_format = attrib.num_format;
                    }
                }
                if (!recorded || BbEngine::GxRecords::Compared() || (draw_pipe->packets & 63) == 0) {
                    const auto old = attrib.GetSharp(vs);
                    if (recorded) {
                        for (u32 w = 0; w < 4; ++w) {
                            BbEngine::GxRecords::NoteWord(2, attrib.dword_offset + w,
                                                          reinterpret_cast<const u32*>(&buffer)[w],
                                                          reinterpret_cast<const u32*>(&old)[w], vs.pgm_hash);
                        }
                    }
                    if (!recorded || BbEngine::GxRecords::Compared()) {
                        buffer = old;
                    }
                }
                vsharps.push_back(buffer);
                vkeys.push_back(recorded && keyed
                                    ? BbEngine::GxBindings::VertexKey(
                                          *static_cast<const BbEngine::GxBindings::State*>(gx_state),
                                          attrib.dword_offset)
                                    : 0);
                if (handles) {
                    vhandles.push_back(recorded ? BbEngine::GxBindings::VertexHandle(
                                                      *static_cast<const BbEngine::GxBindings::State*>(gx_state),
                                                      attrib.dword_offset)
                                                : 0);
                }
                if (buffer.base_address != 0 && buffer.GetSize() > 0) {
                    if (BbCeStats::Enabled()) {
                        BbCeStats::Check(BbCeStats::Vertex, buffer.base_address, buffer.GetSize());
                    }
                    NotePendingRead(buffer.base_address, buffer.GetSize());
                }
            }
            if (gx && !vsharps.empty()) {
                const bool intact = BbEngine::GxRecords::Intact();
                if (!intact) {
                    torn_vsharps.fetch_add(1, std::memory_order_relaxed);
                }
                BbEngine::TornVsharps::Repair(
                    intact, vsharps.data(), vkeys.data(), vsharps.size(),
                    [&](std::size_t i) { return fetch->attributes[i].GetSharp(vs); },
                    [&](const AmdGpu::Buffer& table) {
                        if (table.base_address != 0 && table.GetSize() > 0) {
                            NotePendingRead(table.base_address, table.GetSize());
                        }
                    });
            }
        }
        if (is_indexed) {
            const auto& regs = liverpool->regs;
            const auto* fields = stage_regs ? nullptr : DrawFields(BbEngine::GxDrawState::Reader::PostDraw);
            const auto& index_buffer_type = fields ? fields->index_buffer_type : regs.index_buffer_type;
            const auto& index_base = fields ? fields->index_base_address : regs.index_base_address;
            const u32 index_size =
                index_buffer_type.index_type == AmdGpu::IndexType::Index16 ? 2 : 4;
            const VAddr index_address =
                index_base.Address<VAddr>() + u64(index_offset) * index_size;
            const u64 index_bytes = u64(regs.num_indices) * index_size;
            if (BbCeStats::Enabled()) {
                BbCeStats::Check(BbCeStats::Index, index_address, index_bytes);
            }
            NotePendingRead(index_address, index_bytes);
        }
    }
    inputs_scope.End();
    size += AlignPacket(u32(vsharps.size() * sizeof(AmdGpu::Buffer)));
    size += AlignPacket(u32(vsharps.size() * sizeof(u64)));
    size += AlignPacket(u32(vhandles.size() * sizeof(u64)));
    if (handles && is_indexed && !cs && !indirect) {
        const auto* gx = static_cast<const BbEngine::GxBindings::State*>(gx_state);
        if (gx->render.index_known && gx->render.index_base == liverpool->regs.index_base_address.Address<VAddr>()) {
            index_handle = gx->index_handle;
        }
    }
    if (keyed && is_indexed && !cs && !indirect) {
        const auto* gx = static_cast<const BbEngine::GxBindings::State*>(gx_state);
        const auto* fields = stage_regs ? nullptr : DrawFields(BbEngine::GxDrawState::Reader::PostDraw);
        const auto& index_base = fields ? fields->index_base_address : liverpool->regs.index_base_address;
        if (gx->render.index_known && gx->render.index_base == index_base.Address<VAddr>()) {
            index_key = gx->index_key;
        }
    }
    u32 num_view_keys = 0;
    thread_local std::array<u64, 2 * BbEngine::GxBindings::kMaxViewKeys> view_keys;
    if (by_object && !cs && !indirect) {
        const auto* gx = static_cast<const BbEngine::GxBindings::State*>(gx_state);
        num_view_keys = std::min(gx->num_view_keys, BbEngine::GxBindings::kMaxViewKeys);
        std::memcpy(view_keys.data(), gx->view_keys, num_view_keys * 2 * sizeof(u64));
    }
    if (handles && !BbEngine::GxRecords::Intact()) {
        std::fill(vhandles.begin(), vhandles.end(), 0);
        index_handle = 0;
    }
    if (keyed && !BbEngine::GxRecords::Intact()) {
        std::fill(vkeys.begin(), vkeys.end(), 0);
        index_key = 0;
        num_view_keys = 0;
    }
    size += AlignPacket(num_view_keys * 2 * u32(sizeof(u64)));
    const u32 gx_count = pipeline && !cs && !indirect ? num_gx_registers : 0;
    size += AlignPacket(u32(gx_count * sizeof(GxRegister)));
    const bool plain_draw = pipeline && !cs && !indirect;
    const u8 cover = whole_cover == WholeNotCounted || cs ? WholeNotCounted
                     : plain_draw                        ? whole_cover
                                                         : u8(BbEngine::GxWholeStageB::Cover::NotDraw);
    whole_cover = WholeNotCounted;
    const bool carried = plain_draw && cover == u8(BbEngine::GxWholeStageB::Cover::Carried) &&
                         BbEngine::GxRecords::WholeMode() != BbEngine::GxWhole::Mode::Off;
    if (carried) {
        size += AlignPacket(u32(sizeof(BbEngine::GxWholeStageB::Carried)));
    }
    if (verify) {
        size += sizeof(AmdGpu::Regs) * (whole_sent ? 2 : 1);
    }

    BbSections::ScopeA packet_scope{BbSections::APacket};
    u8* out = draw_pipe->Begin(size);
    u8* const start = out;
    auto& packet = *reinterpret_cast<DrawPacket*>(out);
    packet.kind = cs         ? (indirect ? PacketKind::IndirectDispatch : PacketKind::Dispatch)
                  : indirect ? PacketKind::Indirect
                  : pipeline ? PacketKind::Draw
                             : PacketKind::Special;
    packet.pipeline = pipeline;
    packet.prepared = used_prepared;
    packet.index_offset = index_offset;
    packet.is_indexed = is_indexed;
    packet.regs_reset = dirty.reset;
    packet.num_blocks = static_cast<u16>(num_blocks);
    packet.num_stages = num_stages;
    packet.verify = verify ? (whole_sent ? 2 : 1) : 0;
    packet.cb_extent = liverpool->last_cb_extent;
    packet.db_extent = liverpool->last_db_extent;
    packet.ring_end = constant_ring ? constant_ring->Position() : 0;
    packet.num_vsharps = static_cast<u32>(vsharps.size());
    packet.index_key = index_key;
    packet.index_handle = index_handle;
    packet.num_vhandles = static_cast<u32>(vhandles.size());
    packet.num_view_keys = num_view_keys;
    packet.num_gx_registers = gx_count;
    packet.whole_cover = cover;
    packet.whole_carried = carried;
    packet.whole_withheld = num_withheld ? u8(OB::Withheld::Blocks) : withheld_kind;
    out += sizeof(DrawPacket);
    std::memcpy(out, blocks.data(), num_blocks * sizeof(u16));
    out += AlignPacket(num_blocks * sizeof(u16));
    for (u32 i = 0; i < num_blocks; ++i) {
        std::memcpy(out,
                    liverpool->regs.reg_array.data() + blocks[i] * AmdGpu::RegDirty::BlockWords,
                    AmdGpu::RegDirty::BlockWords * sizeof(u32));
        out += AmdGpu::RegDirty::BlockWords * sizeof(u32);
    }
    u32 stage_index = 0;
    for (const auto* stage : stages) {
        if (!stage) {
            continue;
        }
        const auto& ring = rings[stage_index++];
        auto& header = *reinterpret_cast<PacketStage*>(out);
        header = {stage,
                  stage->pgm_base,
                  static_cast<u32>(stage->user_data.size()),
                  static_cast<u32>(stage->flattened_ud_buf.size()),
                  static_cast<u32>(ring.size()),
                  0};
        out += sizeof(PacketStage);
        std::memcpy(out, ring.data(), ring.size() * sizeof(RingBinding));
        out += ring.size() * sizeof(RingBinding);
        std::memcpy(out, stage->user_data.data(), stage->user_data.size_bytes());
        std::memcpy(out + stage->user_data.size_bytes(), stage->flattened_ud_buf.data(),
                    stage->flattened_ud_buf.size() * sizeof(u32));
        out += AlignPacket(u32(stage->user_data.size() + stage->flattened_ud_buf.size()) *
                           sizeof(u32));
    }
    if (cs) {
        std::memcpy(out, cs, sizeof(AmdGpu::ComputeProgram));
        out += AlignPacket(sizeof(AmdGpu::ComputeProgram));
    }
    if (indirect) {
        std::memcpy(out, indirect, sizeof(IndirectDraw));
        out += AlignPacket(sizeof(IndirectDraw));
    }
    std::memcpy(out, vsharps.data(), vsharps.size() * sizeof(AmdGpu::Buffer));
    out += AlignPacket(u32(vsharps.size() * sizeof(AmdGpu::Buffer)));
    std::memcpy(out, vkeys.data(), vkeys.size() * sizeof(u64));
    out += AlignPacket(u32(vsharps.size() * sizeof(u64)));
    std::memcpy(out, vhandles.data(), vhandles.size() * sizeof(u64));
    out += AlignPacket(u32(vhandles.size() * sizeof(u64)));
    std::memcpy(out, view_keys.data(), num_view_keys * 2 * sizeof(u64));
    out += AlignPacket(num_view_keys * 2 * u32(sizeof(u64)));
    std::memcpy(out, gx_registers.data(), gx_count * sizeof(GxRegister));
    out += AlignPacket(u32(gx_count * sizeof(GxRegister)));
    if (carried) {
        std::memcpy(out, &whole_carried, sizeof(whole_carried));
        out += AlignPacket(u32(sizeof(whole_carried)));
    }
    if (whole_sent) {
        if (dirty.reset) {
            whole_sent->SetDefaults();
        }
        for (u32 i = 0; i < num_blocks; ++i) {
            const u32 at = blocks[i] * AmdGpu::RegDirty::BlockWords;
            std::memcpy(whole_sent->reg_array.data() + at, liverpool->regs.reg_array.data() + at,
                        AmdGpu::RegDirty::BlockWords * sizeof(u32));
        }
    }
    if (verify) {
        std::memcpy(out, &liverpool->regs, sizeof(AmdGpu::Regs));
        out += sizeof(AmdGpu::Regs);
        if (whole_sent) {
            std::memcpy(out, whole_sent.get(), sizeof(AmdGpu::Regs));
            out += sizeof(AmdGpu::Regs);
        }
    }
    if (num_withheld) {
        OB::AfterPacket(dirty.blocks, std::span<const u32>(withheld.data(), num_withheld));
        dirty.reset = false;
    } else {
        dirty.Clear();
    }
    whole_withheld_count = num_withheld;
    draw_pipe->Commit(static_cast<u32>(out - start));
    packet_scope.End();
    PrintPipeStats();
}

void Rasterizer::RetireSubmission() {
    if (stageb_counts && OnStageA()) {
        BbEngine::StageBCounts::NewSubmission(*const_share_a);
    }
    if (!draw_pipe || !OnStageA()) {
        return;
    }
    while (!pipe_keepalive.empty() && draw_pipe->Reached(pipe_keepalive.front().first)) {
        pipe_keepalive.pop_front();
    }
    if (!draw_pipe->Idle()) {
        pipe_keepalive.emplace_back(draw_pipe->Head(), draw_prep->KeepCurrent());
    }
}

namespace {
// BB_SECTIONS: ordered tasks by function (cycles, count), stage B only.
constexpr std::size_t TaskKinds = 16;
std::array<void*, TaskKinds> task_kinds{};
std::array<u64, TaskKinds> task_cycles{}, task_counts{};
/// bbport: the names RunInOrder's callers give their tasks (written by stage A, read with the
/// statistics: racy, diagnostics only).
std::array<std::pair<void*, const char*>, 2 * TaskKinds> task_names{};

void NoteTaskName(void* task, const char* name) {
    for (auto& entry : task_names) {
        if (entry.first == task) {
            return;
        }
        if (!entry.first) {
            entry = {task, name};
            return;
        }
    }
}

const char* TaskName(void* task) {
    for (const auto& entry : task_names) {
        if (entry.first == task) {
            return entry.second;
        }
    }
    return nullptr;
}
} // namespace

bool Rasterizer::RunInOrder(OrderedTask task, const void* data, u32 size, u64 toggle,
                            bool reads_guest_memory, const char* name) {
    if (name && BbSections::Enabled()) {
        NoteTaskName(reinterpret_cast<void*>(task), name);
    }
    if (!UseDrawPipe() || BbToggle::Disabled(toggle)) {
        DrainDrawPipe(DrawPipe::ReasonRasterizer);
        task(*this, static_cast<const u8*>(data));
        return false;
    }
    if (whole_withheld_count) {
        FlushOwedBlocks();
    }
    if (whole_withheld_count) [[unlikely]] {
        if (whole_owed.owed_at_task++ == 0) {
            std::printf("GX whole packets: register blocks a draw left out reached an ordered task unsent\n");
        }
    }
    if (reads_guest_memory) {
        untracked_reads_packet = draw_pipe->NextPacket();
    }
    const u32 total = sizeof(TaskPacket) + AlignPacket(size);
    u8* out = draw_pipe->Begin(total);
    *reinterpret_cast<TaskPacket*>(out) = {PacketKind::Task, size, task};
    std::memcpy(out + sizeof(TaskPacket), data, size);
    draw_pipe->Commit(total);
    return true;
}

void Rasterizer::FlushOwedBlocks() {
    auto& dirty = liverpool->pipe_dirty;
    std::array<u16, AmdGpu::RegDirty::NumBlocks> blocks;
    u32 num_blocks = 0;
    if (dirty.reset) {
        for (size_t block = dirty.blocks._Find_first(); block < dirty.blocks.size();
             block = dirty.blocks._Find_next(block)) {
            blocks[num_blocks++] = static_cast<u16>(block);
        }
    } else {
        for (u32 i = 0; i < whole_withheld_count; ++i) {
            blocks[num_blocks++] = static_cast<u16>(whole_withheld_blocks[i]);
        }
    }
    const u32 size = sizeof(DrawPacket) + AlignPacket(num_blocks * sizeof(u16)) +
                     num_blocks * AmdGpu::RegDirty::BlockWords * sizeof(u32);
    u8* out = draw_pipe->Begin(size);
    u8* const start = out;
    auto& packet = *reinterpret_cast<DrawPacket*>(out);
    packet = {};
    packet.kind = PacketKind::Registers;
    packet.regs_reset = dirty.reset;
    packet.num_blocks = static_cast<u16>(num_blocks);
    packet.whole_cover = WholeNotCounted;
    packet.ring_end = constant_ring ? constant_ring->Position() : 0;
    out += sizeof(DrawPacket);
    std::memcpy(out, blocks.data(), num_blocks * sizeof(u16));
    out += AlignPacket(num_blocks * sizeof(u16));
    if (dirty.reset) {
        whole_sent->SetDefaults();
    }
    for (u32 i = 0; i < num_blocks; ++i) {
        const u32 at = blocks[i] * AmdGpu::RegDirty::BlockWords;
        std::memcpy(out, liverpool->regs.reg_array.data() + at, AmdGpu::RegDirty::BlockWords * sizeof(u32));
        std::memcpy(whole_sent->reg_array.data() + at, out, AmdGpu::RegDirty::BlockWords * sizeof(u32));
        out += AmdGpu::RegDirty::BlockWords * sizeof(u32);
    }
    if (dirty.reset) {
        dirty.Clear();
    } else {
        thread_local std::array<u32, AmdGpu::RegDirty::NumBlocks> keep;
        u32 kept = 0;
        for (size_t block = dirty.blocks._Find_first(); block < dirty.blocks.size();
             block = dirty.blocks._Find_next(block)) {
            bool owed = false;
            for (u32 i = 0; i < whole_withheld_count && !owed; ++i) {
                owed = whole_withheld_blocks[i] == block;
            }
            if (!owed) {
                keep[kept++] = u32(block);
            }
        }
        dirty.blocks.reset();
        for (u32 i = 0; i < kept; ++i) {
            dirty.blocks.set(keep[i]);
        }
    }
    whole_withheld_count = 0;
    ++whole_owed.flushes;
    whole_owed.flushed_blocks += num_blocks;
    draw_pipe->Commit(static_cast<u32>(out - start));
}

bool Rasterizer::NextPacketIsTask(OrderedTask task) const {
    if (!draw_pipe || !DrawPipe::OnStageB()) {
        return false;
    }
    const u8* next = draw_pipe->PeekNext();
    if (!next) {
        return false;
    }
    const auto& packet = *reinterpret_cast<const TaskPacket*>(next);
    return packet.kind == PacketKind::Task && packet.task == task;
}

void Rasterizer::RunDrawPacket(void* context, const u8* data, u32 size) {
    BB_SECTION(Packet);
    auto& self = *static_cast<Rasterizer*>(context);
    auto& dc = self.Dc();
    const bool census_on = CensusWanted();
    struct PresolveScope {
        Rasterizer* noting = nullptr;
        u64 position = 0;
        ~PresolveScope() {
            if (noting) noting->PresolveCompare(position);
        }
    } presolve_scope;
    if (self.presolve_mode != BbEngine::Presolve::Off) [[unlikely]] {
        const u64 position = self.draw_pipe->Consumed();
        self.PresolveTake(position);
        if (self.presolve_mode == BbEngine::Presolve::Compare &&
            *reinterpret_cast<const PacketKind*>(data) == PacketKind::Draw &&
            !self.presolve_off.load(std::memory_order_relaxed)) {
            self.presolve_stage_b.Clear();
            self.presolve_noting = true;
            presolve_scope.noting = &self;
            presolve_scope.position = position;
        }
    }
    if (*reinterpret_cast<const PacketKind*>(data) == PacketKind::Task) {
        BB_SECTION(Task);
        if (census_on) {
            self.CensusEndRun(RunCensus::CutTask);
        }
        self.buffer_cache.NewPacket();
        const auto& task = *reinterpret_cast<const TaskPacket*>(data);
        if (BbSections::Enabled()) {
            const u64 t0 = __rdtsc();
            task.task(self, data + sizeof(TaskPacket));
            void* fn = reinterpret_cast<void*>(task.task);
            for (std::size_t k = 0; k < TaskKinds; ++k) {
                if (task_kinds[k] == fn || !task_kinds[k]) {
                    task_kinds[k] = fn;
                    task_cycles[k] += __rdtsc() - t0;
                    ++task_counts[k];
                    break;
                }
            }
            return;
        }
        task.task(self, data + sizeof(TaskPacket));
        return;
    }
    const auto& packet = *reinterpret_cast<const DrawPacket*>(data);
    const u8* in = data + sizeof(DrawPacket);
    const auto* blocks = reinterpret_cast<const u16*>(in);
    in += AlignPacket(packet.num_blocks * sizeof(u16));
    auto& regs = self.pipe_regs;
    if (packet.regs_reset) {
        regs.SetDefaults();
    }
    for (u32 i = 0; i < packet.num_blocks; ++i) {
        std::memcpy(regs.reg_array.data() + blocks[i] * AmdGpu::RegDirty::BlockWords, in,
                    AmdGpu::RegDirty::BlockWords * sizeof(u32));
        in += AmdGpu::RegDirty::BlockWords * sizeof(u32);
    }
    if (packet.kind == PacketKind::Registers) {
        ASSERT(static_cast<u32>(in - data) == size);
        return;
    }
    ASSERT(packet.num_stages <= Shader::Info::MaxUdSnapshots);
    for (u32 i = 0; i < packet.num_stages; ++i) {
        const auto& stage = *reinterpret_cast<const PacketStage*>(in);
        in += sizeof(PacketStage);
        dc.ring_stages[i] = {stage.info, reinterpret_cast<const RingBinding*>(in),
                               stage.num_ring};
        in += stage.num_ring * sizeof(RingBinding);
        const auto* words = reinterpret_cast<const u32*>(in);
        Shader::Info::ud_snapshots[i] = {stage.info, words, stage.ud_size, words + stage.ud_size,
                                         stage.flat_size, stage.pgm_base};
        in += AlignPacket((stage.ud_size + stage.flat_size) * sizeof(u32));
    }
    Shader::Info::num_ud_snapshots = packet.num_stages;
    dc.num_ring_stages = packet.num_stages;
    const AmdGpu::ComputeProgram* cs = nullptr;
    if (packet.kind == PacketKind::Dispatch || packet.kind == PacketKind::IndirectDispatch) {
        cs = reinterpret_cast<const AmdGpu::ComputeProgram*>(in);
        in += AlignPacket(sizeof(AmdGpu::ComputeProgram));
    }
    const IndirectDraw* indirect = nullptr;
    if (packet.kind == PacketKind::Indirect || packet.kind == PacketKind::IndirectDispatch) {
        indirect = reinterpret_cast<const IndirectDraw*>(in);
        in += AlignPacket(sizeof(IndirectDraw));
    }
    dc.packet_vsharps = {reinterpret_cast<const AmdGpu::Buffer*>(in), packet.num_vsharps};
    in += AlignPacket(u32(packet.num_vsharps * sizeof(AmdGpu::Buffer)));
    dc.packet_vkeys = {reinterpret_cast<const u64*>(in), packet.num_vsharps};
    in += AlignPacket(u32(packet.num_vsharps * sizeof(u64)));
    dc.packet_vhandles = {reinterpret_cast<const u64*>(in), packet.num_vhandles};
    in += AlignPacket(u32(packet.num_vhandles * sizeof(u64)));
    dc.packet_index_handle = packet.index_handle;
    dc.packet_view_keys = {reinterpret_cast<const u64*>(in), packet.num_view_keys * 2};
    in += AlignPacket(packet.num_view_keys * 2 * u32(sizeof(u64)));
    dc.packet_index_key = packet.index_key;
    thread_local std::array<GxRegister, 160> gx_swapped;
    const u32 gx_count = std::min<u32>(packet.num_gx_registers, gx_swapped.size());
    const u8* const gx_list = in;
    std::memcpy(gx_swapped.data(), in, gx_count * sizeof(GxRegister));
    in += AlignPacket(u32(packet.num_gx_registers * sizeof(GxRegister)));
    const AmdGpu::Regs* verify_live = nullptr;
    const AmdGpu::Regs* verify_sent = nullptr;
    const u8* whole_carried = nullptr;
    if (packet.whole_carried) {
        whole_carried = in;
        in += AlignPacket(u32(sizeof(BbEngine::GxWholeStageB::Carried)));
    }
    if (packet.verify) {
        // The resource tables the GPU thread walked must read the same now: else a write
        // still queued here (WriteData, DMA) changed them after that thread read them.
        static u32 flat_reports = 0;
        for (u32 i = 0; i < packet.num_stages && flat_reports < 32; ++i) {
            const auto& snapshot = Shader::Info::ud_snapshots[i];
            const auto& srt = snapshot.info->srt_info;
            const auto& plan = snapshot.info->table_plan;
            // bbport: the tables are read again the way RefreshFlatBuf read them (BB_NATIVE_TABLES).
            const bool by_plan = Shader::Native::TablePlan::GetMode() !=
                                     Shader::Native::TablePlan::Mode::Walker &&
                                 plan.valid && Shader::Native::TablePlan::guest_readable;
            // Stages the pipeline selection did not refresh (no user data) keep their tables.
            if ((!srt.walker_func && !by_plan) || snapshot.flat_size == 0 ||
                snapshot.user_data_size == 0) {
                continue;
            }
            std::vector<u32> flat(snapshot.flat_size);
            std::memcpy(flat.data(), snapshot.user_data,
                        std::min(snapshot.user_data_size, snapshot.flat_size) * sizeof(u32));
            if (by_plan && plan.flat_dwords == snapshot.flat_size) {
                // Every read checked: stale pointers read as zeros, nothing to recover from.
                plan.Run(snapshot.user_data, flat.data(), Shader::Native::TablePlan::guest_readable);
            } else {
                if (!srt.walker_func) {
                    continue;
                }
                // Pointers in the tables may be stale by now: a fault only skips the check.
                BbRecoverBuf recover;
                if (BB_RECOVER_SET(recover)) {
                    runtime_fault_recover = nullptr;
                    continue;
                }
                runtime_fault_recover = &recover;
                srt.walker_func(snapshot.user_data, flat.data());
                runtime_fault_recover = nullptr;
            }
            if (std::memcmp(flat.data(), snapshot.flat, snapshot.flat_size * sizeof(u32)) != 0) {
                u32 first = 0, count = 0;
                for (u32 w = 0; w < snapshot.flat_size; ++w) {
                    if (flat[w] != snapshot.flat[w]) {
                        first = count++ ? first : w;
                    }
                }
                std::printf("Draw pipe: resource tables of shader %016llx changed after the GPU "
                            "thread read them (%u of %u words, first %u: %#x -> %#x, user data "
                            "%u words)\n",
                            static_cast<unsigned long long>(snapshot.info->pgm_hash), count,
                            snapshot.flat_size, first, snapshot.flat[first], flat[first],
                            snapshot.user_data_size);
                ++flat_reports;
            }
        }
        const auto* live = reinterpret_cast<const AmdGpu::Regs*>(in);
        in += sizeof(AmdGpu::Regs);
        verify_live = live;
        if (packet.verify == 2) {
            verify_sent = reinterpret_cast<const AmdGpu::Regs*>(in);
            in += sizeof(AmdGpu::Regs);
        }
        static u32 reports = 0;
        for (u32 block = 0; block < AmdGpu::RegDirty::NumBlocks && reports < 32; ++block) {
            const u32 at = block * AmdGpu::RegDirty::BlockWords;
            const u32 bytes = AmdGpu::RegDirty::BlockWords * sizeof(u32);
            if (verify_sent && std::memcmp(regs.reg_array.data() + at, verify_sent->reg_array.data() + at, bytes) != 0) {
                for (u32 w = at; w < at + AmdGpu::RegDirty::BlockWords; ++w) {
                    if (regs.reg_array[w] != verify_sent->reg_array[w]) {
                        std::printf("Draw pipe: stage A's copy of the registers stage B holds differs at word %#x "
                                    "(%#x vs %#x)\n",
                                    w, regs.reg_array[w], verify_sent->reg_array[w]);
                        ++reports;
                        break;
                    }
                }
            }
            const bool owed = verify_sent && std::memcmp(verify_sent->reg_array.data() + at, live->reg_array.data() + at,
                                                         bytes) != 0;
            if (!owed && std::memcmp(regs.reg_array.data() + at, live->reg_array.data() + at, bytes) != 0) {
                for (u32 w = at; w < at + AmdGpu::RegDirty::BlockWords; ++w) {
                    if (regs.reg_array[w] != live->reg_array[w]) {
                        std::printf("Draw pipe: register copy differs at word %#x (%#x vs %#x)\n",
                                    w, regs.reg_array[w], live->reg_array[w]);
                        ++reports;
                        break;
                    }
                }
            }
        }
    }
    ASSERT(static_cast<u32>(in - data) == size);
    stage_regs = &regs;
    self.BuildDrawState();
    dc.pipe_cb_extent = packet.cb_extent;
    dc.pipe_db_extent = packet.db_extent;
    if (census_on && (packet.kind == PacketKind::Special || cs || indirect)) {
        self.CensusEndRun(cs ? RunCensus::CutDispatch : RunCensus::CutPacket);
    }
    if (packet.kind == PacketKind::Special) {
        // A draw FilterDraw handles (fast clear elimination, resolve, depth copy, skip).
        FrameCapture::Poll();
        self.scheduler.PopPendingOperations();
        if (packet.whole_cover != WholeNotCounted) [[unlikely]] {
            self.WholeBefore(regs, packet.whole_cover, nullptr, false, 0);
        }
        self.FilterDraw();
    } else if (cs) {
        stage_cs = cs;
        const auto* pipeline = static_cast<const ComputePipeline*>(packet.pipeline);
        if (indirect) {
            self.DispatchIndirectRecord(pipeline, indirect->args, indirect->stride);
        } else {
            self.DispatchRecord(pipeline);
        }
        stage_cs = nullptr;
    } else if (indirect) {
        self.DrawIndirectRecord(static_cast<const GraphicsPipeline*>(packet.pipeline),
                                packet.is_indexed, *indirect);
    } else {
        const auto record = [&] {
            if (census_on) {
                const auto mark = self.CensusBegin();
                self.DrawRecord(static_cast<const GraphicsPipeline*>(packet.pipeline), packet.prepared,
                                packet.is_indexed, packet.index_offset);
                self.CensusDraw(mark);
            } else {
                self.DrawRecord(static_cast<const GraphicsPipeline*>(packet.pipeline), packet.prepared,
                                packet.is_indexed, packet.index_offset);
            }
        };
        SwapGxRegisters(regs, gx_swapped.data(), gx_count);
        if (packet.whole_cover != WholeNotCounted) [[unlikely]] {
            BbEngine::GxWholeStageB::Carried carried;
            if (whole_carried) {
                std::memcpy(&carried, whole_carried, sizeof carried);
            }
            struct Restore {
                Rasterizer& rasterizer;
                AmdGpu::Regs& regs;
                u32 overlaid;
                ~Restore() {
                    rasterizer.WholeAfter(regs, overlaid);
                }
            };
            const Restore restore{self, regs,
                                  self.WholeBefore(regs, packet.whole_cover, whole_carried ? &carried : nullptr,
                                                   packet.is_indexed != 0, packet.whole_withheld)};
            if (verify_sent && whole_carried &&
                packet.whole_withheld == u8(BbEngine::GxWholeOwedBlocks::Withheld::Blocks)) [[unlikely]] {
                self.WholeVerifyWithheld(regs, *verify_live, *verify_sent, carried, packet.is_indexed != 0, gx_list,
                                         gx_count);
            }
            record();
        } else {
            record();
        }
        SwapGxRegisters(regs, gx_swapped.data(), gx_count);
    }
    Shader::Info::num_ud_snapshots = 0;
    dc.num_ring_stages = 0;
    dc.packet_vsharps = {};
    dc.packet_vkeys = {};
    dc.packet_vhandles = {};
    dc.packet_index_handle = 0;
    dc.packet_view_keys = {};
    dc.packet_index_key = 0;
    if (self.constant_ring) {
        self.constant_ring->Stamp(packet.ring_end);
    }
}

// bbport BB_DRAWREC_WORKERS (docs/parallel-stageb.md): the lookahead thread. Stage B's per-packet
// time is spread over cache misses on the structures a draw consults first (the texture set memo
// slot and its images, the page tracking words and the arena table of each buffer range). This
// thread walks the committed packets a few ahead of stage B and issues prefetches for exactly
// those lines, so that stage B finds them in the shared L3 (or in this core's cache) instead of
// memory. It changes no state and reads only: the packets (committed, below Published, not yet
// overwritten by stage A), their prepared draws (kept alive until stage B passes the packet) and
// the shader infos; every other address is computed and prefetched, never read. A packet stage B
// already passed may point at freed prepared data: that read is covered by the loader's fault
// recovery (BB_RECOVER_SET) and counted.
bool Rasterizer::LookaheadWanted() {
    static const bool wanted = [] {
        // bbport: on by default on CPUs with 8 or more hardware threads (it takes a core of its
        // own while stage B is busy); BB_DRAWREC_WORKERS=0 turns it off, =1 forces it on.
        const char* env = std::getenv("BB_DRAWREC_WORKERS");
        if (env && env[0]) {
            return env[0] != '0';
        }
        return std::thread::hardware_concurrency() >= 8;
    }();
    return wanted;
}

u32 Rasterizer::LookaheadWindow() {
    static const u32 window = [] {
        const char* env = std::getenv("BB_DRAWREC_LOOKAHEAD");
        const long value = env && env[0] ? std::strtol(env, nullptr, 10) : 8;
        return static_cast<u32>(std::clamp<long>(value, 1, 256));
    }();
    return window;
}

void Rasterizer::LookaheadLoop(std::stop_token stop) {
    Common::SetCurrentThreadName("bb:DrawAhead");
    if (const char* env = std::getenv("BB_DRAWREC_IDLE"); env && env[0] == '1') {
        BbThreads::MakeBackground(); // only idle cores; starved on a busy CPU
    }
    const u32 window = LookaheadWindow();
    u64 at = 0;       // ring position of the next packet to prefetch for
    u64 number = 0;   // its number in stage B's count (ConsumedPackets)
    bool synced = false;
    while (!stop.stop_requested()) {
        if (BbToggle::Experiment(16)) {
            // Paused for an A/B while the game runs: it follows stage B again when resumed.
            synced = false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        const u64 consumed = draw_pipe->Consumed();
        if (!synced || at < consumed) {
            if (synced) {
                BbStats::lookahead_behind.fetch_add(1, std::memory_order_relaxed);
            }
            at = consumed;
            number = draw_pipe->ConsumedPackets();
            synced = true;
        }
        if (number > draw_pipe->ConsumedPackets() + window) {
            // Far enough ahead: lines fetched now would be gone before stage B gets there.
            BbStats::lookahead_waits.fetch_add(1, std::memory_order_relaxed);
            const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(100);
            // bbport (BB_LOOKAHEAD_SLEEP=0: yields to the end, as before): stage B stuck on one
            // long packet (a compile, a wait for the GPU or for host copies) kept this thread
            // yielding on a core of its own; after 1 ms it sleeps in short steps (a prefetcher:
            // late, it only syncs to stage B again).
            static const bool sleep_on = GpuSavings::EnvOn("BB_LOOKAHEAD_SLEEP");
            const auto sleep_after = until + std::chrono::microseconds(900);
            for (u32 spins = 1; number > draw_pipe->ConsumedPackets() + window; ++spins) {
                if (stop.stop_requested()) {
                    return;
                }
                __builtin_ia32_pause();
                if (!(spins & 255)) {
                    const auto now = std::chrono::steady_clock::now();
                    if (sleep_on && now >= sleep_after) {
                        GpuSavings::Get().lookahead_sleeps.fetch_add(1, std::memory_order_relaxed);
                        std::this_thread::sleep_for(std::chrono::microseconds(250));
                    } else if (now >= until) {
                        std::this_thread::yield();
                    }
                }
            }
            continue;
        }
        if (at >= draw_pipe->Published()) {
            draw_pipe->WaitForCommit(at, stop);
            continue;
        }
        u32 payload = 0;
        u64 next = at;
        if (const u8* data = draw_pipe->PacketAt(at, payload, next)) {
            const u64 start = __rdtsc();
            const bool draw = PrefetchPacket(data, payload);
            BbStats::lookahead_busy_cycles.fetch_add(__rdtsc() - start, std::memory_order_relaxed);
            BbStats::lookahead_packets.fetch_add(1, std::memory_order_relaxed);
            if (draw) {
                BbStats::lookahead_draws.fetch_add(1, std::memory_order_relaxed);
                const u64 run = draw_pipe->ConsumedPackets();
                BbStats::lookahead_lead.fetch_add(number > run ? number - run : 0,
                                                  std::memory_order_relaxed);
            }
            ++number;
        }
        at = next;
    }
}

bool Rasterizer::PrefetchPacket(const u8* data, u32 size) {
    if (*reinterpret_cast<const PacketKind*>(data) != PacketKind::Draw) {
        return false; // tasks, dispatches, indirect and special draws bind without prepared sharps
    }
    // A packet stage B passed meanwhile may point at a retired submission's prepared draws:
    // a fault there only ends this packet's prefetch.
    BbRecoverBuf recover;
    if (BB_RECOVER_SET(recover)) {
        runtime_fault_recover = nullptr;
        BbStats::lookahead_recovered.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    runtime_fault_recover = &recover;
    const u32 lines = PrefetchDraw(data, size);
    runtime_fault_recover = nullptr;
    BbStats::lookahead_lines.fetch_add(lines, std::memory_order_relaxed);
    return lines != 0;
}

u32 Rasterizer::PrefetchDraw(const u8* data, u32 size) {
    const auto& packet = *reinterpret_cast<const DrawPacket*>(data);
    if (!packet.prepared || !packet.pipeline || packet.num_stages > Shader::Info::MaxUdSnapshots) {
        return 0;
    }
    u32 lines = 0;
    const auto touch = [&lines](const void* address, std::size_t bytes) {
        const auto* p = static_cast<const char*>(address);
        for (std::size_t offset = 0; offset < bytes; offset += 64) {
            __builtin_prefetch(p + offset);
            ++lines;
        }
    };
    // The layout of PostDraw: register blocks, then per stage its header, ring bindings and
    // user data, then (a direct draw) the vertex stream V#s.
    const u8* in = data + sizeof(DrawPacket);
    in += AlignPacket(packet.num_blocks * sizeof(u16));
    in += packet.num_blocks * AmdGpu::RegDirty::BlockWords * sizeof(u32);
    const PreparedDraw& prepared = *packet.prepared;
    for (u32 s = 0; s < packet.num_stages; ++s) {
        if (in + sizeof(PacketStage) > data + size) {
            return lines;
        }
        const auto& stage = *reinterpret_cast<const PacketStage*>(in);
        in += sizeof(PacketStage);
        const auto* rings = reinterpret_cast<const RingBinding*>(in);
        in += stage.num_ring * sizeof(RingBinding);
        in += AlignPacket((stage.ud_size + stage.flat_size) * sizeof(u32));
        if (!stage.info) {
            continue;
        }
        const Shader::Info& info = *stage.info;
        const PreparedStage* ps = FindPreparedStage(&prepared, info);
        if (!ps) {
            continue;
        }
        // Textures: the memoized set's slot (BindTexturesFromSet), then its images; a slot with
        // another key means the full lookup, which starts at the description cache's two ways.
        const u32 count = static_cast<u32>(info.images.size());
        namespace Bind = BbEngine::GxTextureBind;
        if (count != 0 && ps->image_hashes && Bind::PrefetchObjects(TextureObjectMode(info, ps, false))) {
            for (u32 i = 0; i < count; ++i) {
                const Bind::Object& object = (*texture_objects)[Bind::SlotOf(ps->image_hashes[i])];
                touch(&object, sizeof(object));
                if (__atomic_load_n(reinterpret_cast<const u8*>(&object.state), __ATOMIC_RELAXED) ==
                    u8(Bind::State::Served)) {
                    const VideoCore::ImageId id{__atomic_load_n(&object.image_index, __ATOMIC_RELAXED)};
                    if (const void* image = texture_cache.ImageSlotAddress(id)) {
                        touch(image, 192);
                    }
                }
            }
        } else if (count != 0 && count <= TextureSet::MaxImages && ps->image_hashes) {
            bool plain = true;
            for (const auto& image : info.images) {
                plain &= !image.is_written &&
                         image.mip_fallback_mode == Shader::MipStorageFallbackMode::None;
            }
            if (plain) {
                const bool point_native = scene_targets->Reduced() && PointReadsNative(info, ps);
                const u64 key = XXH3_64bits_withSeed(ps->image_hashes, count * sizeof(u64),
                                                     reinterpret_cast<u64>(&info) ^
                                                         (point_native ? 2 : 0)) |
                                1;
                const TextureSet& set = texture_sets[key % texture_sets.size()];
                touch(&set, static_cast<std::size_t>(
                                 reinterpret_cast<const char*>(set.entries.data()) -
                                 reinterpret_cast<const char*>(&set)));
                if (__atomic_load_n(&set.key, __ATOMIC_RELAXED) == key) {
                    touch(set.entries.data(), count * sizeof(TextureSetEntry));
                    for (u32 i = 0; i < count; ++i) {
                        VideoCore::ImageId id{__atomic_load_n(&set.entries[i].id.index,
                                                              __ATOMIC_RELAXED)};
                        if (id) {
                            if (const void* image = texture_cache.ImageSlotAddress(id)) {
                                touch(image, 192); // flags, binding, backing, ticks
                            }
                        }
                    }
                } else {
                    for (u32 i = 0; i < count; ++i) {
                        const u64 hash = ps->image_hashes[i];
                        const auto* ways = &image_desc_cache[(hash % (image_desc_cache.size() / 2)) * 2];
                        touch(ways, 64);
                        touch(ways + 1, 64);
                    }
                }
            }
        }
        // Buffers bound through the cache (BindBuffers): the arena table and the page state.
        if (ps->buffer_sharps) {
            for (u32 i = 0; i < info.buffers.size() && i < ps->num_buffers; ++i) {
                if (info.buffers[i].IsSpecial()) {
                    continue;
                }
                bool ring_bound = false;
                for (u32 r = 0; r < stage.num_ring; ++r) {
                    ring_bound |= rings[r].index == i;
                }
                if (ring_bound) {
                    continue; // copied into the constant ring by stage A: no cache lookup
                }
                const auto& vsharp = ps->buffer_sharps[i];
                if (vsharp.base_address != 0 && vsharp.GetSize() != 0) {
                    lines += buffer_cache.PrefetchBinding(vsharp.base_address, vsharp.GetSize());
                }
            }
        }
    }
    // The vertex streams (ResolveVertexBuffers obtains their merged ranges).
    if (in + packet.num_vsharps * sizeof(AmdGpu::Buffer) <= data + size) {
        const auto* vsharps = reinterpret_cast<const AmdGpu::Buffer*>(in);
        for (u32 i = 0; i < packet.num_vsharps; ++i) {
            if (vsharps[i].base_address != 0 && vsharps[i].GetSize() != 0) {
                lines += buffer_cache.PrefetchBinding(vsharps[i].base_address, vsharps[i].GetSize());
            }
        }
    }
    return lines;
}

void Rasterizer::StartPresolve() {
    namespace P = BbEngine::Presolve;
    presolve_mode = P::Mode(BbEngine::Batch::Switch("LANTERN_PRESOLVE"));
    if (presolve_mode == P::Off) {
        return;
    }
    if (P::ReaderThreads(BbThreads::Available()) == 0) {
        std::printf("Presolve: LANTERN_PRESOLVE=%d asked for, off: fewer than %u hardware threads\n",
                    int(presolve_mode), P::kMinHardwareThreads);
        presolve_mode = P::Off;
        return;
    }
    presolve_records = std::make_unique<P::Record[]>(P::kSlots);
    if (presolve_mode == P::Compare) {
        presolve_step = BbEngine::Batch::Register("presolve (the reader's samplers vs stage B's)", BbEngine::Batch::Compare);
        BbEngine::Batch::Box(presolve_step);
    }
    std::printf("Presolve: LANTERN_PRESOLVE=%d, a reader resolves each draw's samplers ahead of stage B%s\n",
                int(presolve_mode), presolve_mode == P::Compare ? " and stage B compares its own" : ", committing nothing");
}

void Rasterizer::PresolveLoop(std::stop_token stop) {
    namespace P = BbEngine::Presolve;
    Common::SetCurrentThreadName("bb:DrawPresolve");
    BbThreads::MakeCritical(true);
    constexpr auto kFarWait = std::chrono::microseconds(100);
    u64 at = 0;
    bool synced = false;
    while (!stop.stop_requested() && !presolve_off.load(std::memory_order_relaxed)) {
        const u64 consumed = draw_pipe->Consumed();
        if (!synced || at < consumed) {
            if (synced) {
                P::Bump(presolve_tally.behind);
            }
            at = consumed;
            synced = true;
        }
        if (at >= draw_pipe->Published()) {
            draw_pipe->WaitForCommit(at, stop, DrawPipe::Follower::Presolve);
            continue;
        }
        if (!P::InWindow(at, consumed)) {
            std::this_thread::sleep_for(kFarWait);
            continue;
        }
        if (!presolve_gate.TryPin(at)) {
            P::Bump(presolve_tally.late);
            synced = false;
            continue;
        }
        u32 payload = 0;
        u64 next = at;
        const u8* data = draw_pipe->PacketAt(at, payload, next);
        if (data && *reinterpret_cast<const PacketKind*>(data) == PacketKind::Draw) {
            P::Record& record = presolve_records[P::SlotOf(at)];
            record.sink.Clear();
            record.writes[P::Sampler] = texture_cache.SamplerWrites();
            PresolveDraw(data, payload, record.sink);
            record.id = P::IdOf(at);
            P::Bump(presolve_tally.looked);
            P::Bump(presolve_tally.entries, record.sink.n);
            P::Bump(presolve_tally.lost, record.sink.lost);
        }
        presolve_gate.Unpin();
        at = next;
    }
}

void Rasterizer::PresolveDraw(const u8* data, u32 size, BbEngine::Presolve::Sink& sink) {
    const auto& packet = *reinterpret_cast<const DrawPacket*>(data);
    if (!packet.prepared || !packet.pipeline || packet.pipeline->IsCompute() ||
        packet.num_stages > Shader::Info::MaxUdSnapshots) {
        return;
    }
    const auto* graphics = static_cast<const GraphicsPipeline*>(packet.pipeline);
    const bool scene = !BbToggle::Disabled(BbToggle::SceneMipBias) &&
                       std::popcount(graphics->GetGraphicsKey().mrt_mask & 0xff) >= 5;
    const float scene_bias =
        scene ? std::bit_cast<float>(presolve_scene_bias.load(std::memory_order_relaxed)) : 0.0f;
    const u8* in = data + sizeof(DrawPacket);
    in += AlignPacket(packet.num_blocks * sizeof(u16));
    in += packet.num_blocks * AmdGpu::RegDirty::BlockWords * sizeof(u32);
    for (u32 s = 0; s < packet.num_stages; ++s) {
        if (in + sizeof(PacketStage) > data + size) {
            return;
        }
        const auto& stage = *reinterpret_cast<const PacketStage*>(in);
        in += sizeof(PacketStage);
        in += stage.num_ring * sizeof(RingBinding);
        in += AlignPacket((stage.ud_size + stage.flat_size) * sizeof(u32));
        if (!stage.info) {
            continue;
        }
        const Shader::Info& info = *stage.info;
        const PreparedStage* ps = FindPreparedStage(packet.prepared, info);
        if (!ps || !ps->sampler_sharps) {
            continue;
        }
        for (u32 i = 0; i < info.samplers.size(); ++i) {
            const bool is_depth = info.samplers[i].is_depth;
            AmdGpu::Sampler sharp = ps->sampler_sharps[i];
            ApplyForcedAnisotropy(sharp, is_depth, false);
            const u64 key = VideoCore::TextureCache::SamplerKey(sharp, is_depth, is_depth ? 0.0f : scene_bias);
            sink.Add(BbEngine::Presolve::Sampler, key, texture_cache.PeekSampler(key).serial);
        }
    }
}

void Rasterizer::PresolveTake(u64 position) {
    namespace P = BbEngine::Presolve;
    if (presolve_gate.Take(position)) {
        P::Bump(presolve_tally.takes_waited);
    }
    P::Bump(presolve_tally.taken);
}

void Rasterizer::NotePresolveSampler(const AmdGpu::Sampler& sharp, bool is_depth, float lod_bias, u64 serial) {
    if (!DrawPipe::OnStageB()) {
        return;
    }
    presolve_stage_b.Add(BbEngine::Presolve::Sampler, VideoCore::TextureCache::SamplerKey(sharp, is_depth, lod_bias),
                         serial);
}

void Rasterizer::PresolveCompare(u64 position) {
    namespace P = BbEngine::Presolve;
    presolve_noting = false;
    const P::Record& record = presolve_records[P::SlotOf(position)];
    const auto written = [this](P::Kind kind, u64 writes) {
        return kind == P::Sampler && texture_cache.SamplerWrites() != writes;
    };
    const P::DrawResult result =
        P::CompareDraw(presolve_stage_b.Entries(), record, P::IdOf(position), written, presolve_tally);
    if (!result.compared) {
        return;
    }
    if (presolve_step) {
        BbEngine::Batch::Note(presolve_step, !result.bad);
    }
    if (result.bad && !presolve_off.exchange(true, std::memory_order_relaxed)) {
        char line[512];
        P::FormatDifference(line, sizeof line, result, position);
        std::printf("%s\n", line);
        std::fflush(stdout);
    }
}

void Rasterizer::PrintPresolve() const {
    if (presolve_mode == BbEngine::Presolve::Off) {
        return;
    }
    char line[1024];
    BbEngine::Presolve::Format(line, sizeof line, BbEngine::Presolve::Read(presolve_tally), presolve_mode);
    std::printf("%s\n", line);
}

namespace {
void CensusAdd(std::atomic<u64>& counter, u64 value) {
    counter.store(counter.load(std::memory_order_relaxed) + value, std::memory_order_relaxed);
}
}

bool Rasterizer::CensusWanted() {
    static const bool wanted = [] {
        const char* env = std::getenv("LANTERN_RUN_CENSUS");
        return env && env[0] ? env[0] != '0' : BbSections::Enabled();
    }();
    return wanted;
}

Rasterizer::CensusMark Rasterizer::CensusBegin() {
    auto& dc = Dc();
    const auto& paths = VideoCore::BufferCache::obtain_paths;
    dc.census_other = false;
    VideoCore::BufferCache::try_dirty = false;
    return {scheduler.PassesBegun(),
            paths[5],
            paths[1] + paths[4],
            paths[2],
            texture_set_misses + texture_set_revalidated,
            begin_memo_misses,
            __rdtsc()};
}

void Rasterizer::CensusEndRun(u32 cut) {
    auto& c = census;
    if (!c.run) {
        return;
    }
    CensusAdd(c.cuts[cut], 1);
    CensusAdd(c.runs, 1);
    CensusAdd(c.lengths[c.run < 8 ? 0 : c.run < 16 ? 1 : c.run < 64 ? 2 : 3], c.run);
    if (c.run >= 8) {
        CensusAdd(c.long_runs, 1);
        CensusAdd(c.long_draws, c.run);
        CensusAdd(c.long_cycles, c.run_cycles);
    }
    c.run = 0;
    c.run_cycles = 0;
}

void Rasterizer::CensusDraw(const CensusMark& mark) {
    auto& dc = Dc();
    const u64 spent = __rdtsc() - mark.start;
    const auto& paths = VideoCore::BufferCache::obtain_paths;
    auto& c = census;
    CensusAdd(c.draws, 1);
    u32 cut = RunCensus::CutCount;
    if (scheduler.PassesBegun() != mark.passes) {
        cut = RunCensus::CutPass;
    } else if (paths[5] != mark.uploads) {
        cut = RunCensus::CutUpload;
    } else if (texture_set_misses + texture_set_revalidated != mark.textures) {
        cut = RunCensus::CutTexture;
    } else if (begin_memo_misses != mark.targets) {
        cut = RunCensus::CutTarget;
    } else if (paths[1] + paths[4] != mark.written) {
        cut = RunCensus::CutWrite;
    } else if (dc.census_other) {
        cut = RunCensus::CutOther;
    } else if (VideoCore::BufferCache::try_dirty) {
        cut = RunCensus::CutLookup;
    }
    if (cut != RunCensus::CutCount) {
        CensusAdd(c.dirty_cycles, spent);
        CensusEndRun(cut);
        return;
    }
    CensusAdd(c.clean, 1);
    CensusAdd(c.clean_cycles, spent);
    CensusAdd(c.streamed, paths[2] != mark.streamed ? 1 : 0);
    ++c.run;
    c.run_cycles += spent;
}

void Rasterizer::PrintPipeStats() {
    const bool stats = Lantern::Switches::Get().frame_stats;
    if (!stats || (draw_pipe->packets & 1023) != 0) {
        return;
    }
    static auto window = std::chrono::steady_clock::now();
    static u64 last_packets = 0, last_drains = 0, last_drain_cycles = 0, last_busy = 0;
    static u64 last_tsc = __rdtsc();
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - window).count();
    if (seconds < 5.0) {
        return;
    }
    const u64 tsc = __rdtsc();
    const double cycles = double(tsc - last_tsc);
    const u64 busy = draw_pipe->busy_cycles.load(std::memory_order_relaxed);
    static u64 last_sleeps = 0;
    std::printf("Draw pipe: %.0f draws/s pipelined, %.0f drains/s that waited (%.1f/s slept), "
                "stage A waited %.1f%%, stage B busy %.1f%%\n",
                (draw_pipe->packets - last_packets) / seconds,
                (draw_pipe->drains - last_drains) / seconds,
                (draw_pipe->sleeps - last_sleeps) / seconds,
                100.0 * (draw_pipe->drain_cycles - last_drain_cycles) / cycles,
                100.0 * (busy - last_busy) / cycles);
    last_sleeps = draw_pipe->sleeps;
    PrintPresolve();
    if (whole_sent) {
        char owed_line[512];
        BbEngine::GxWholeOwedBlocks::FormatLine(owed_line, sizeof owed_line,
                                                BbEngine::GxRecords::WholeMode() == BbEngine::GxWhole::Mode::Feed,
                                                whole_owed);
        std::printf("%s\n", owed_line);
    }
    std::printf("  drains by reason/s:");
    for (u32 r = 0; r < DrawPipe::NumReasons; ++r) {
        if (const u64 n = draw_pipe->drains_by_reason[r]) {
            static constexpr const char* names[] = {"ConstRam", "commands", "compute",
                                                    "submission end", "draw", "rasterizer"};
            const double share = 100.0 * draw_pipe->cycles_by_reason[r] / cycles;
            draw_pipe->cycles_by_reason[r] = 0;
            if (r < 256) {
                std::printf(" %s=%.0f (%.1f%%)",
                            magic_enum::enum_name(AmdGpu::PM4ItOpcode(r)).data(), n / seconds,
                            share);
            } else {
                std::printf(" %s=%.0f (%.1f%%)", names[r - 256], n / seconds, share);
            }
        }
    }
    if (constram_waits_skipped) {
        std::printf(" ConstRam not waited=%.0f", constram_waits_skipped / seconds);
        constram_waits_skipped = 0;
    }
    if (BbSections::Enabled()) {
        static std::array<u64, BbSections::Count> last_sections{};
        const double packets = double(draw_pipe->packets - last_packets);
        const double tsc_hz = cycles / seconds;
        std::printf("\n  stage B us per packet:");
        for (u32 s = 0; s < BbSections::Count; ++s) {
            const u64 now_cycles = BbSections::cycles[s].load(std::memory_order_relaxed);
            if (packets > 0) {
                std::printf(" %s %.2f", BbSections::Names[s],
                            1e6 * double(now_cycles - last_sections[s]) / tsc_hz / packets);
            }
            last_sections[s] = now_cycles;
        }
        static std::array<u64, 6> last_paths{};
        if (packets > 0) {
            const auto& paths = VideoCore::BufferCache::obtain_paths;
            const auto per = [&](u32 i) { return double(paths[i] - last_paths[i]) / packets; };
            std::printf("\n  stage B buffers per packet: in place %.2f read %.2f written, stream %.2f, "
                        "VRAM %.2f read %.2f written, %.3f with uploads",
                        per(0), per(1), per(2), per(3), per(4), per(5));
            last_paths = paths;
        }
        static std::array<u64, BbSections::ACount> last_a{};
        static u64 last_a_draws = 0;
        const u64 a_draws = BbSections::a_draws.load(std::memory_order_relaxed);
        if (a_draws > last_a_draws) {
            std::printf("\n  stage A us per draw:");
            for (u32 s = 0; s < BbSections::ACount; ++s) {
                const u64 now_cycles = BbSections::a_cycles[s].load(std::memory_order_relaxed);
                std::printf(" %s %.2f", BbSections::ANames[s],
                            1e6 * double(now_cycles - last_a[s]) / tsc_hz /
                                double(a_draws - last_a_draws));
                last_a[s] = now_cycles;
            }
        }
        last_a_draws = a_draws;
        // bbport: the slow paths by shader (program hash): total ms in this window, calls, per call.
        const auto print_top = [&](const char* title, BbSections::ByKey& table) {
            std::printf("\n  %s:", title);
            table.Top(8, [&](const BbSections::ByKey::Entry& e) {
                const double ms = 1e3 * double(e.cycles) / tsc_hz;
                std::printf(" [%016llx %.1f ms %llu x %.1f us]",
                            static_cast<unsigned long long>(e.key & ~1ull), ms,
                            static_cast<unsigned long long>(e.calls), 1e3 * ms / double(e.calls));
            });
        };
        print_top("full texture lookups by shader", BbSections::tex_full_by_shader);
        print_top("dispatches by shader", BbSections::dispatch_by_shader);
        // Racy reads of stage B's counters: diagnostics only.
        std::printf("\n  stage B tasks (us per frame-second, count/s):");
        static std::array<u64, TaskKinds> last_task_cycles{}, last_task_counts{};
        for (std::size_t k = 0; k < TaskKinds && task_kinds[k]; ++k) {
            char name[96];
            if (const char* known = TaskName(task_kinds[k])) {
                std::snprintf(name, sizeof(name), "%s", known);
            } else {
#ifdef _WIN32
                BbPlatform::DescribeAddress(task_kinds[k], name, sizeof(name));
#else
                Dl_info info{};
                dladdr(task_kinds[k], &info);
                std::snprintf(name, sizeof(name), "+0x%llx",
                              (unsigned long long)(reinterpret_cast<u64>(task_kinds[k]) -
                                                   reinterpret_cast<u64>(info.dli_fbase)));
#endif
            }
            const u64 c = task_cycles[k], n = task_counts[k];
            std::printf(" [%s %.0f us/s %.0f/s]", name,
                        1e6 * double(c - last_task_cycles[k]) / tsc_hz / seconds,
                        double(n - last_task_counts[k]) / seconds);
            last_task_cycles[k] = c;
            last_task_counts[k] = n;
        }
    }
    std::printf("\n  fences handed over with the next one: %.0f/s",
                double(merged_fence_kicks.exchange(0, std::memory_order_relaxed)) / seconds);
    std::printf("\n  stage A waits over 0.5%%:");
    for (const auto& [function, lines] : drain_sites) {
        for (const auto& [line, waited] : lines) {
            if (waited * 200 > cycles) {
                std::printf(" %s:%u %.1f%%", function, line, 100.0 * waited / cycles);
            }
        }
    }
    std::printf("\n");
    if (stageb_counts) {
        namespace Counts = BbEngine::StageBCounts;
        auto& report = stageb_report;
        const u32 frame = BbStats::frame_number.load(std::memory_order_relaxed);
        const double frames = double(frame - report.last_frame);
        report.last_frame = frame;
        const double tsc_hz = cycles / seconds;
        char line[1024];
        Counts::FormatShare(line, sizeof(line), "stage A", Counts::Take(Counts::g_totals.share_a, report.share_a), frames, tsc_hz);
        std::printf("%s\n", line);
        Counts::FormatShare(line, sizeof(line), "stage B", Counts::Take(Counts::g_totals.share_b, report.share_b), frames, tsc_hz);
        std::printf("%s\n", line);
        Counts::FormatBinds(line, sizeof(line), Counts::Take(Counts::g_totals.binds, report.binds), frames, tsc_hz);
        std::printf("%s\n", line);
    }
    if (texset_light != BbEngine::TexsetLight::Off) {
        const auto& now_counts = texset_light_counts;
        auto& shown = texset_light_shown;
        std::printf("  texture-set images (LANTERN_TEXSET_LIGHT=%d): %.0f/s settled without Transit, %.0f/s "
                    "through Transit; checked %llu, differ %llu\n",
                    int(texset_light), (now_counts.skipped - shown.skipped) / seconds,
                    (now_counts.transits - shown.transits) / seconds,
                    static_cast<unsigned long long>(now_counts.checked - shown.checked),
                    static_cast<unsigned long long>(now_counts.differ - shown.differ));
        shown = now_counts;
    }
    if (target_run != BbEngine::TargetRun::Off) {
        namespace Run = BbEngine::TargetRun;
        const Run::Mode live = BbEngine::ProofBox::Live(target_run);
        const Run::Counts w = Run::Take(Run::g_totals, target_run_shown);
        char line[1024];
        Run::Format(line, sizeof(line), live, w, seconds);
        std::printf("  %s\n", line);
        if (const char* why = Run::Suspect(live, w)) {
            std::printf("  Target runs: INSTRUMENT SUSPECT (%s)\n", why);
        }
    }
    if (const_submit != BbEngine::ConstSubmit::Off) {
        namespace Sub = BbEngine::ConstSubmit;
        const Sub::Mode live = BbEngine::ProofBox::Live(const_submit);
        const Sub::Counts w = Sub::Take(Sub::g_totals, const_submit_shown);
        char line[1024];
        Sub::Format(line, sizeof(line), live, w, seconds);
        std::printf("  %s\n", line);
        if (const char* why = Sub::Suspect(live, w)) {
            std::printf("  Constants per submission: INSTRUMENT SUSPECT (%s)\n", why);
        }
    }
    if (texture_objects) {
        namespace Bind = BbEngine::GxTextureBind;
        const u32 frame = BbStats::frame_number.load(std::memory_order_relaxed);
        const Bind::Tally window = Bind::Since(texture_object_counts, texture_object_shown);
        char line[1536];
        Bind::Format(line, sizeof(line), window,
                     Bind::Mode(BbEngine::ProofBox::Live(Lantern::Steps::Get(Lantern::StepId::gx_texture_bind))),
                     frame - texture_object_frame);
        std::printf("%s\n", line);
        texture_object_shown = texture_object_counts;
        texture_object_frame = frame;
    }
    if (texture_views) {
        namespace Views = BbEngine::GxTextureViews;
        const u64 moves = Views::g_moves.load(std::memory_order_relaxed);
        char line[1024];
        Views::Format(line, sizeof(line), texture_views_mode, Views::Since(texture_view_counts, texture_view_shown),
                      moves - texture_view_moves_shown);
        std::printf("%s\n", line);
        texture_view_shown = texture_view_counts;
        texture_view_moves_shown = moves;
    }
    if (range_by_object != BbEngine::RangeByObject::Off) {
        namespace Range = BbEngine::RangeByObject;
        const Range::Counts w = Range::Take(Range::g_totals, range_by_object_shown);
        char line[1024];
        Range::Format(line, sizeof(line), BbEngine::ProofBox::Live(range_by_object), w, seconds);
        std::printf("  %s\n", line);
        if (const char* why = Range::Suspect(BbEngine::ProofBox::Live(range_by_object), w)) {
            std::printf("  Ranges by object: INSTRUMENT SUSPECT (%s)\n", why);
        }
        Range::Difference first;
        if (Range::TakeFirst(Range::g_totals, first)) {
            Range::FormatDifference(line, sizeof(line), first);
            std::printf("  %s\n", line);
        }
    }
    if (buffer_handles != BbEngine::GxBufferHandles::Off) {
        namespace Handles = BbEngine::GxBufferHandles;
        const Handles::Counts w = Handles::Take(Handles::g_totals, buffer_handle_shown);
        char line[1536];
        Handles::Format(line, sizeof(line), BbEngine::ProofBox::Live(buffer_handles), w, seconds);
        std::printf("  %s\n", line);
        if (const char* why = Handles::Suspect(BbEngine::ProofBox::Live(buffer_handles), w)) {
            std::printf("  Buffers by handle: INSTRUMENT SUSPECT (%s)\n", why);
        }
        Handles::Difference first;
        if (Handles::TakeFirst(Handles::g_totals, first)) {
            Handles::FormatDifference(line, sizeof(line), BbEngine::ProofBox::Live(buffer_handles), first);
            std::printf("  %s\n", line);
        }
    }
    if (constant_homes != BbEngine::GxConstantHomes::Off) {
        namespace Homes = BbEngine::GxConstantHomes;
        const Homes::Window w = Homes::Take(Homes::g_totals, homes_shown);
        char line[2048];
        Homes::Format(line, sizeof(line), constant_homes, w, seconds);
        std::printf("  %s\n", line);
        std::printf("  Constant homes: %u live, %llu KiB held (peak %llu KiB) in %u blocks; ended: released %llu, memory reused %llu, "
                    "unmapped %llu, CPU write %llu, GPU access %llu; taken back %llu\n",
                    homes->LiveCount(), (unsigned long long)(homes->Held() >> 10), (unsigned long long)(homes->HeldPeak() >> 10),
                    homes->Blocks(), (unsigned long long)homes->Ends(Homes::Gone), (unsigned long long)homes->Ends(Homes::Replaced),
                    (unsigned long long)homes->Ends(Homes::Unmapped), (unsigned long long)homes->Ends(Homes::CpuWrite),
                    (unsigned long long)homes->Ends(Homes::Edge), (unsigned long long)homes->Reclaimed());
        if (const char* why = Homes::Suspect(constant_homes, w)) {
            std::printf("  Constant homes: INSTRUMENT SUSPECT (%s)\n", why);
        }
        Homes::Difference first;
        if (Homes::TakeFirst(Homes::g_totals, first)) {
            Homes::FormatDifference(line, sizeof(line), first);
            std::printf("  %s\n", line);
        }
    }
    if (index_handle != BbEngine::GxIndexHandle::Off) {
        namespace Handle = BbEngine::GxIndexHandle;
        const Handle::Counts w = Handle::Take(Handle::g_totals, index_handle_shown);
        char line[1024];
        Handle::Format(line, sizeof(line), BbEngine::ProofBox::Live(index_handle), w, BbEngine::GxObjects::SealsRefreshed(), seconds);
        std::printf("  %s\n", line);
        if (const char* why = Handle::Suspect(BbEngine::ProofBox::Live(index_handle), w)) {
            std::printf("  Index by handle: INSTRUMENT SUSPECT (%s)\n", why);
        }
        Handle::Difference first;
        if (Handle::TakeFirst(Handle::g_totals, first)) {
            Handle::FormatDifference(line, sizeof(line), BbEngine::ProofBox::Live(index_handle), first);
            std::printf("  %s\n", line);
        }
    }
    if (lookahead_thread.joinable()) {
        // bbport: the lookahead thread (BB_DRAWREC_WORKERS); counters since the last window.
        const auto take = [](std::atomic<u64>& counter) {
            return double(counter.exchange(0, std::memory_order_relaxed));
        };
        const double walked = take(BbStats::lookahead_packets);
        const double draws = take(BbStats::lookahead_draws);
        const double lines = take(BbStats::lookahead_lines);
        const double lead = take(BbStats::lookahead_lead);
        const double busy = take(BbStats::lookahead_busy_cycles);
        std::printf("  lookahead: %.0f packets/s walked, %.0f draws/s prefetched, %.0f lines/draw, "
                    "%.1f packets ahead, behind stage B %.1f/s, waited for it %.0f/s, busy %.1f%%, "
                    "%.0f faults recovered\n",
                    walked / seconds, draws / seconds, draws > 0 ? lines / draws : 0.0,
                    draws > 0 ? lead / draws : 0.0, take(BbStats::lookahead_behind) / seconds,
                    take(BbStats::lookahead_waits) / seconds, 100.0 * busy / cycles,
                    take(BbStats::lookahead_recovered));
    }
    if (CensusWanted()) {
        auto& c = census;
        static std::array<u64, 32> last_census{};
        u32 slot = 0;
        const auto delta = [&](const std::atomic<u64>& counter) {
            const u64 value = counter.load(std::memory_order_relaxed);
            const u64 grown = value - last_census[slot];
            last_census[slot++] = value;
            return double(grown);
        };
        const double draws = delta(c.draws);
        const double clean = delta(c.clean);
        const double streamed = delta(c.streamed);
        const double clean_cycles = delta(c.clean_cycles);
        const double dirty_cycles = delta(c.dirty_cycles);
        const double long_runs = delta(c.long_runs);
        const double long_draws = delta(c.long_draws);
        const double long_cycles = delta(c.long_cycles);
        std::array<double, 4> lengths{};
        for (u32 i = 0; i < lengths.size(); ++i) {
            lengths[i] = delta(c.lengths[i]);
        }
        std::array<double, RunCensus::CutCount> cuts{};
        for (u32 i = 0; i < cuts.size(); ++i) {
            cuts[i] = delta(c.cuts[i]);
        }
        const double us = 1e6 * seconds / cycles;
        const double dirty = draws - clean;
        const double stage_b = double(busy - last_busy);
        const auto share = [&](double part) { return draws > 0 ? 100.0 * part / draws : 0.0; };
        std::printf("  runs for workers: %.0f%% of %.0f draws/s clean (%.2f us each, the others "
                    "%.2f us), %.0f%% in runs of 8 or more (%.0f runs/s, %.1f draws each, %.1f%% "
                    "of stage B's time: two workers would take up to %.1f%% off it); draws by run "
                    "length 1-7 %.0f%%, 8-15 %.0f%%, 16-63 %.0f%%, 64+ %.0f%%; runs ended by",
                    share(clean), draws / seconds, clean > 0 ? clean_cycles * us / clean : 0.0,
                    dirty > 0 ? dirty_cycles * us / dirty : 0.0, share(long_draws),
                    long_runs / seconds, long_runs > 0 ? long_draws / long_runs : 0.0,
                    stage_b > 0 ? 100.0 * long_cycles / stage_b : 0.0,
                    stage_b > 0 ? 100.0 * long_cycles * 2.0 / 3.0 / stage_b : 0.0,
                    share(lengths[0]), share(lengths[1]), share(lengths[2]), share(lengths[3]));
        static constexpr const char* cut_names[RunCensus::CutCount] = {
            "task", "dispatch", "other packet", "new pass", "upload",
            "texture lookup", "targets", "GPU-written buffer", "other",
            "a lookup the read-only path refuses"};
        for (u32 i = 0; i < cuts.size(); ++i) {
            std::printf(" %s %.0f/s", cut_names[i], cuts[i] / seconds);
        }
        std::printf("; clean draws streaming constants %.0f%%\n",
                    clean > 0 ? 100.0 * streamed / clean : 0.0);
        if (VideoCore::BufferCache::TryCompare()) {
            using Cache = VideoCore::BufferCache;
            static std::array<u64, static_cast<u32>(Cache::TryRead::Count)> last_counts{};
            static u64 last_differ = 0, last_uploaded = 0, last_rebound = 0, last_raced = 0, last_elsewhere = 0, last_neighbour = 0;
            static constexpr const char* names[] = {
                "clean", "configuration", "GPU write pending", "no arena", "demoted block",
                "not resident", "partly in place", "CPU-modified", "slice full"};
            u64 total = 0;
            for (u32 i = 0; i < last_counts.size(); ++i) {
                total += Cache::try_read_counts[i] - last_counts[i];
            }
            std::printf("  clean buffer lookups (compare): %.0f/s read binds, %llu differ from "
                        "the general lookup, %llu where the general lookup uploaded, %llu where "
                        "it changed what memory is bound (%llu uploads after a guest write between the two, "
                        "%llu residency changes elsewhere, %llu uploads of other bytes during the call):",
                        total / seconds,
                        static_cast<unsigned long long>(Cache::try_read_differ - last_differ),
                        static_cast<unsigned long long>(Cache::try_read_uploaded - last_uploaded),
                        static_cast<unsigned long long>(Cache::try_read_rebound - last_rebound),
                        static_cast<unsigned long long>(Cache::try_read_raced - last_raced),
                        static_cast<unsigned long long>(Cache::try_read_elsewhere - last_elsewhere),
                        static_cast<unsigned long long>(Cache::try_read_neighbour - last_neighbour));
            for (u32 i = 0; i < last_counts.size(); ++i) {
                const u64 count = Cache::try_read_counts[i] - last_counts[i];
                std::printf(" %s %.1f%%", names[i], total ? 100.0 * count / total : 0.0);
            }
            std::printf("\n");
            static std::array<u64, static_cast<u32>(TrySet::Count)> last_sets{};
            static u64 last_set_differ = 0;
            static constexpr const char* set_names[] = {"clean",       "not memoized", "memo miss",
                                                        "image check", "scene proxy",  "layout change"};
            u64 sets = 0;
            for (u32 i = 0; i < last_sets.size(); ++i) {
                sets += try_set_counts[i] - last_sets[i];
            }
            std::printf("  clean texture sets (compare): %.0f/s, %llu differ from the general "
                        "path:",
                        sets / seconds,
                        static_cast<unsigned long long>(try_set_differ - last_set_differ));
            for (u32 i = 0; i < last_sets.size(); ++i) {
                const u64 count = try_set_counts[i] - last_sets[i];
                std::printf(" %s %.1f%%", set_names[i], sets ? 100.0 * count / sets : 0.0);
            }
            std::printf("\n");
            last_sets = try_set_counts;
            last_set_differ = try_set_differ;
            last_counts = Cache::try_read_counts;
            last_differ = Cache::try_read_differ;
            last_uploaded = Cache::try_read_uploaded;
            last_rebound = Cache::try_read_rebound;
            last_raced = Cache::try_read_raced;
            last_elsewhere = Cache::try_read_elsewhere;
            last_neighbour = Cache::try_read_neighbour;
        }
    }
    drain_sites.clear();
    draw_pipe->drains_by_reason = {};
    window = now;
    last_tsc = tsc;
    last_packets = draw_pipe->packets;
    last_drains = draw_pipe->drains;
    last_drain_cycles = draw_pipe->drain_cycles;
    last_busy = busy;
}

bool Rasterizer::FilterDrawPasses() const {
    // FilterDraw's checks without its side effects: false when it would skip the draw or run
    // a pass of its own (fast clear elimination, resolve, depth/stencil copy).
    const auto& regs = Regs();
    using Mode = AmdGpu::ColorControl::OperationMode;
    const auto mode = regs.color_control.mode;
    const auto* fields = DrawFields(BbEngine::GxDrawState::Reader::FilterDrawPasses);
    const auto primitive = fields ? fields->primitive_type : regs.primitive_type;
    if (mode == Mode::EliminateFastClear || mode == Mode::FmaskDecompress ||
        mode == Mode::Resolve || primitive == AmdGpu::PrimitiveType::None) {
        return false;
    }
    const bool depth_copy =
        regs.depth_render_override.force_z_dirty && regs.depth_render_override.force_z_valid &&
        regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthWriteValid() &&
        regs.depth_buffer.DepthAddress() != regs.depth_buffer.DepthWriteAddress();
    const bool stencil_copy =
        regs.depth_render_override.force_stencil_dirty &&
        regs.depth_render_override.force_stencil_valid && regs.depth_buffer.StencilValid() &&
        regs.depth_buffer.StencilWriteValid() &&
        regs.depth_buffer.StencilAddress() != regs.depth_buffer.StencilWriteAddress();
    return !(mode == Mode::Disable && (depth_copy || stencil_copy));
}

void Rasterizer::Draw(bool is_indexed, u32 index_offset, const PreparedDraw* prepared,
                      u64 gx_record) {
    RENDERER_TRACE;
    BbSections::SampleA sample_a{Lantern::Meter::SampleStageA()};
    BbSections::ScopeA draw_scope{BbSections::ADraw};
    if (BbSections::Enabled()) {
        BbSections::a_draws.fetch_add(1, std::memory_order_relaxed);
    }
    BbStats::draws.fetch_add(1, std::memory_order_relaxed);
    BuildDrawState();
    whole_cover = WholeNotCounted;
    if (BbEngine::GxRecords::WholeCounting()) {
        BbEngine::GxRecords::NoteWhole(gx_record, is_indexed, liverpool->regs.reg_array);
        whole_cover = CarryWhole(gx_record);
    }
    if (occlusion) {
        occlusion->NoteIssued(); // before anything may drop the draw (vk_occlusion.h)
    }
    static const bool body_tokens = BbEngine::GxBody::StageAWanted();
    if (body_tokens &&
        BbEngine::GxBody::DropSkippedDraw(gx_record != 0, whole_cover == u8(BbEngine::GxWholeStageB::Cover::Carried))) [[unlikely]] {
        return;
    }
    // bbport debugging: BB_IMAGE_DUMP_TRIGGER=<file> holding hex guest addresses, one per line;
    // the images registered there are written to BB_CAPTURE_DIR (TextureCache::DumpImagesAt).
    if (static const char* trigger = std::getenv("BB_IMAGE_DUMP_TRIGGER"); trigger) {
        static u32 polls = 0;
        if ((++polls & 1023) == 0 && std::filesystem::exists(trigger)) {
            std::vector<VAddr> addresses;
            if (FILE* f = std::fopen(trigger, "r")) {
                unsigned long long address;
                while (std::fscanf(f, "%llx", &address) == 1) {
                    addresses.push_back(address);
                }
                std::fclose(f);
            }
            std::error_code ec;
            std::filesystem::remove(trigger, ec);
            DrainDrawPipe(DrawPipe::ReasonDraw);
            const char* dir = std::getenv("BB_CAPTURE_DIR");
            for (const VAddr address : addresses) {
                texture_cache.DumpImagesAt(address, dir ? dir : ".");
            }
        }
    }

    // bbport: with the draw pipeline this thread only selects the pipeline and hands the draw
    // to the recording thread (DrawRecord there); draws FilterDraw handles itself run here.
    const bool pipelined = UseDrawPipe();
    if (pipelined && !FilterDrawPasses() &&
        !BbToggle::Disabled(BbToggle::PipelinedMemoryWrites)) {
        PostDraw(nullptr, nullptr, false, 0);
        return;
    }
    if (!pipelined || !FilterDrawPasses()) {
        DrainDrawPipe(DrawPipe::ReasonDraw);
        FrameCapture::Poll();
        scheduler.PopPendingOperations();
        if (!FilterDraw()) {
            return;
        }
    }
    const u32 srt_faults = Shader::Info::srt_walk_faults;
    BbSections::ScopeA pipeline_scope{BbSections::APipeline};
    const GraphicsPipeline* pipeline =
        BbEngine::GxWholeRoute::On()
            ? BbEngine::GxWholeRoute::Select(pipeline_cache, liverpool->regs, prepared, gx_record, is_indexed)
            : pipeline_cache.GetGraphicsPipeline({}, prepared, gx_record);
    pipeline_scope.End();
    const PreparedDraw* used_prepared = pipeline_cache.UsedPrepared();
    if (prepared) {
        draw_prep->Count(pipeline_cache.PreparedReason());
    }
    if (!pipeline || Shader::Info::srt_walk_faults != srt_faults) {
        return;
    }
    num_gx_registers = 0;
    gx_state = nullptr;
    if (gx_record && (BbEngine::GxRecords::Compared() || BbEngine::GxRecords::Used())) {
        BbSections::ScopeA record_scope{BbSections::ARecord};
        ApplyGxRecord(pipeline, used_prepared, gx_record, is_indexed);
    }
    if (BbEngine::GxTrace::On()) {
        if (const void* sample = BbEngine::GxTrace::TakeSample()) {
            for (const auto* stage : pipeline->GetStages()) {
                if (!stage) {
                    continue;
                }
                for (const auto& resource : stage->images) {
                    const auto sharp = resource.GetSharp(*stage);
                    BbEngine::GxTrace::NoteResource(sample, BbEngine::GxTrace::ResourceImage, &sharp, resource.is_r128 == false);
                }
                for (const auto& resource : stage->buffers) {
                    if (resource.IsSpecial()) {
                        continue;
                    }
                    const auto sharp = resource.GetSharp(*stage);
                    BbEngine::GxTrace::NoteResource(sample, BbEngine::GxTrace::ResourceBuffer, &sharp, false);
                }
                for (const auto& resource : stage->samplers) {
                    const auto sharp = resource.GetSharp(*stage);
                    BbEngine::GxTrace::NoteResource(sample, BbEngine::GxTrace::ResourceSampler, &sharp, false);
                }
            }
        }
    }
    if (pipelined && FilterDrawPasses()) {
        PostDraw(pipeline, used_prepared, is_indexed, index_offset);
        num_gx_registers = 0;
        gx_state = nullptr;
        return;
    }
    const u32 gx_count = num_gx_registers;
    num_gx_registers = 0;
    gx_state = nullptr;
    SwapGxRegisters(liverpool->regs, gx_registers.data(), gx_count);
    DrawRecord(pipeline, used_prepared, is_indexed, index_offset);
    SwapGxRegisters(liverpool->regs, gx_registers.data(), gx_count);
}

void Rasterizer::SwapGxRegisters(AmdGpu::Regs& regs, GxRegister* list, u32 count) {
    for (u32 i = 0; i < count; ++i) {
        std::swap(regs.reg_array[AmdGpu::Regs::ContextRegWordOffset + list[i].index], list[i].value);
    }
}

u8 Rasterizer::CarryWhole(u64 gx_record) {
    namespace B = BbEngine::GxWholeStageB;
    if (!gx_record) {
        return u8(B::Cover::NotToken);
    }
    if (BbEngine::GxRecords::WholeMode() == BbEngine::GxWhole::Mode::Off) {
        return u8(B::CoverOf(true, true, true, true));
    }
    const auto* state = BbEngine::GxRecords::Taken(gx_record);
    const bool whole = state && state->whole.captured;
    if (whole) {
        whole_carried = B::Carry(*state);
    }
    return u8(B::CoverOf(true, state != nullptr, whole, whole && BbEngine::GxRecords::Intact()));
}

namespace {
void WriteWholeLine(const char* text, std::size_t length) {
    if (length == 0) {
        return;
    }
    if (std::fwrite(text, 1, length, stdout) != length) {
        return;
    }
    std::fflush(stdout);
}
}

void Rasterizer::WholeVerifyWithheld(const AmdGpu::Regs& regs, const AmdGpu::Regs& live, const AmdGpu::Regs& sent,
                                     const BbEngine::GxWholeStageB::Carried& carried, bool is_indexed,
                                     const u8* gx_list, u32 gx_count) {
    namespace OB = BbEngine::GxWholeOwedBlocks;
    if (!whole_verify_coverage) {
        whole_verify_coverage = std::make_unique<OB::Coverage>(AmdGpu::Regs::NumRegs);
    }
    std::array<BbEngine::GxWhole::Value, BbEngine::GxWholeStageB::kMaxValues> values;
    const u32 value_count = BbEngine::GxWholeStageB::StageBOverlayValues(carried, is_indexed, values);
    std::array<OB::PreWrite, 160> pre;
    const u32 pre_count = std::min<u32>(gx_count, u32(pre.size()));
    for (u32 i = 0; i < pre_count; ++i) {
        GxRegister entry;
        std::memcpy(&entry, gx_list + i * sizeof(GxRegister), sizeof entry);
        pre[i] = {AmdGpu::Regs::ContextRegWordOffset + entry.index, entry.value};
    }
    whole_verify_coverage->Build(std::span<const OB::PreWrite>(pre.data(), pre_count),
                                 std::span<const BbEngine::GxWhole::Value>(values.data(), value_count));
    for (u32 block = 0; block < AmdGpu::RegDirty::NumBlocks && whole_verify_reports < 32; ++block) {
        const u32 at = block * AmdGpu::RegDirty::BlockWords;
        if (std::memcmp(sent.reg_array.data() + at, live.reg_array.data() + at,
                        AmdGpu::RegDirty::BlockWords * sizeof(u32)) == 0) {
            continue;
        }
        for (u32 w = at; w < at + AmdGpu::RegDirty::BlockWords; ++w) {
            const u32 expected = whole_verify_coverage->Apply(w, live.reg_array[w]);
            if (regs.reg_array[w] != expected) {
                std::printf("GX whole packets: a draw with blocks left out reads word %#x as %#x, sent whole it reads "
                            "%#x\n",
                            w, regs.reg_array[w], expected);
                ++whole_verify_reports;
                break;
            }
        }
    }
}

u32 Rasterizer::WholeBefore(AmdGpu::Regs& regs, u8 cover, const BbEngine::GxWholeStageB::Carried* carried,
                            bool is_indexed, u8 withheld) {
    namespace B = BbEngine::GxWholeStageB;
    namespace W = BbEngine::GxWhole;
    auto& w = whole_b;
    auto& c = w.counts;
    const W::Mode mode = BbEngine::GxRecords::WholeMode();
    if (mode == W::Mode::Compare) {
        const std::thread::id self = std::this_thread::get_id();
        if (w.writer == std::thread::id{}) {
            w.writer = self;
        } else if (w.writer != self) {
            ++c.other_writers;
        }
    }
    ++c.draws;
    if (!w.take_off && mode == W::Mode::Feed &&
        B::TakeOffFollowing(false, BbEngine::GxWholeRoute::Disabled())) [[unlikely]] {
        WholeTakeOff("stage A's record route turned off");
    }
    ++c.by_cover[cover < B::kCovers ? cover : u8(B::Cover::NotDraw)];
    const bool covered = cover == u8(B::Cover::Carried);
    c.covered += covered;
    const bool has_record = covered && carried;
    namespace OB = BbEngine::GxWholeOwedBlocks;
    const bool blocks_left_out = withheld == u8(OB::Withheld::Blocks);
    const bool sample = withheld == u8(OB::Withheld::Sample);
    const B::Action decided = blocks_left_out && has_record ? B::Action::Take
                             : sample && has_record && mode == W::Mode::Feed && !w.take_off
                                 ? B::Action::TakeAndCompare
                                 : B::Decide(mode, has_record, w.take_off, w.covered_index);
    const B::Action action = BbEngine::GxBody::StageBAction(decided, has_record && carried->body_skipped != 0, mode == W::Mode::Off);
    w.covered_index += has_record && withheld == u8(OB::Withheld::None);
    if (blocks_left_out && w.take_off && draw_pipe && draw_pipe->Consumed() >= whole_takeoff_limit) [[unlikely]] {
        if (++whole_late_withheld == 2) {
            std::printf("GX whole packets: draws with blocks left out still reach stage B after the take-off\n");
        }
    }
    u32 overlaid = 0;
    if (action != B::Action::Register) {
        std::array<W::Value, B::kMaxValues> values;
        const u32 count = B::StageBValues(*carried, is_indexed, values);
        const std::span<const W::Value> list(values.data(), count);
        bool take = action == B::Action::Take || action == B::Action::TakeAndCompare;
        if (action == B::Action::Compare || action == B::Action::TakeAndCompare) {
            ++c.checked;
            std::array<B::Difference, B::kEvidencePerDraw> evidence;
            W::UnusedFound unused;
            const u32 differing = B::CompareValues(list, regs.reg_array, c, evidence, &carried->render, &unused);
            for (u32 u = 1; mode == W::Mode::Compare && u < W::kUnusedClasses; ++u) {
                if (!((unused.mask >> u) & 1) || w.unused_logged[u]) {
                    continue;
                }
                w.unused_logged[u] = true;
                const auto& d = unused.first[u];
                char line[256];
                const int length = std::snprintf(
                    line, sizeof line,
                    "GX whole stage B: first unread difference (%s) in %s at register %#x: record %08x, registers %08x, "
                    "not overlaid (covered draw %llu, LANTERN_GX_WHOLE=2)\n",
                    W::kUnusedNames[u], W::kFieldInfo[d.field].name, d.reg, d.ours, d.registers,
                    static_cast<unsigned long long>(w.covered_index));
                WriteWholeLine(line, length > 0 ? std::min<std::size_t>(std::size_t(length), sizeof line - 1) : 0);
            }
            if (differing) {
                ++c.differ;
                for (u32 i = 0; i < std::min(differing, B::kEvidencePerDraw); ++i) {
                    const auto& d = evidence[i];
                    if (w.logged[d.field]) {
                        continue;
                    }
                    w.logged[d.field] = true;
                    char line[256];
                    const int length = std::snprintf(
                        line, sizeof line,
                        "GX whole stage B: first difference in %s (%s) at register %#x: record %08x, registers %08x "
                        "(covered draw %llu, LANTERN_GX_WHOLE=%d)\n",
                        W::kFieldInfo[d.field].name, B::kGroupNames[u32(B::GroupOf(d.field))], d.reg, d.record,
                        d.registers, static_cast<unsigned long long>(w.covered_index), W::ModeNumber(mode));
                    WriteWholeLine(line, length > 0 ? std::min<std::size_t>(std::size_t(length), sizeof line - 1) : 0);
                }
                if (mode == W::Mode::Feed && !w.take_off) {
                    take = false;
                    WholeTakeOff("the record differs from the registers");
                }
            }
        } else if (has_record) {
            ++c.skipped;
        }
        if (take) {
            const u32 read = B::KeepRead(*carried, values, count);
            overlaid = B::Overlay(std::span<const W::Value>(values.data(), read), regs.reg_array, w.saved);
            ++c.taken;
            c.words_overlaid += overlaid;
        }
        if (take || action == B::Action::Compare) {
            w.draw_carried = carried;
            w.draw_action = action;
        }
    }
    WholeReport(mode);
    return overlaid;
}

void Rasterizer::WholeTakeOff(const char* what) {
    if (whole_b.take_off) {
        return;
    }
    whole_b.take_off = true;
    BbEngine::GxBody::NoteTakeOff();
    whole_withhold_off.store(true, std::memory_order_seq_cst);
    whole_takeoff_limit = draw_pipe ? draw_pipe->Published() : 0;
    char line[256];
    const int length = std::snprintf(line, sizeof line,
                                     "GX whole stage B: %s, stage B takes the registers for the rest of this session; to "
                                     "keep it off at the next start set LANTERN_GX_WHOLE=0\n",
                                     what);
    WriteWholeLine(line, length > 0 ? std::min<std::size_t>(std::size_t(length), sizeof line - 1) : 0);
}

void Rasterizer::WholeAfter(AmdGpu::Regs& regs, u32 overlaid) {
    whole_b.draw_carried = nullptr;
    whole_b.draw_action = BbEngine::GxWholeStageB::Action::Register;
    if (overlaid) {
        BbEngine::GxWholeStageB::Restore(std::span<const BbEngine::GxWholeStageB::Saved>(whole_b.saved.data(), overlaid),
                                         regs.reg_array);
    }
}

void Rasterizer::WholeTargets(const GraphicsPipeline* pipeline) {
    namespace T = BbEngine::GxWholeTargets;
    namespace B = BbEngine::GxWholeStageB;
    auto& dc = Dc();
    auto& t = whole_t;
    auto& c = t.counts;
    const auto& carried = *whole_b.draw_carried;
    const B::Action action = whole_b.draw_action;
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = Regs();
    ++c.covered;
    std::array<u32, T::kSlots> extents{};
    for (u32 cb = 0; cb < T::kColorSlots; ++cb) {
        extents[cb] = CbExtent(cb).raw;
    }
    extents[T::kDepthSlot] = DbExtent().raw;
    u32 color_control = 0;
    std::memcpy(&color_control, &regs.color_control, sizeof color_control);
    const T::Identity identity = T::IdentityOf(carried.render, carried.target_views, carried.objects_epoch);
    const T::Key now = T::MakeKey(identity, key.mrt_mask, color_control, extents, texture_cache.RegistryGeneration());
    const T::Miss miss = T::Look(t.chain, now, !BbToggle::Disabled(BbToggle::TextureBindingMemo));
    t.hit = miss == T::Miss::Hit;
    if (t.hit) {
        ++c.hits;
    } else {
        ++c.misses[u32(miss)];
    }
    const bool compare = action == B::Action::Compare || action == B::Action::TakeAndCompare;
    const u32 colors = std::min<u32>(std::bit_width(key.mrt_mask), T::kColorSlots);
    if (t.hit && !compare) {
        ++c.taken;
        T::Took(t.chain, now);
        for (u32 cb = 0; cb < colors; ++cb) {
            if (const auto id = cb_descs[cb].first; id) {
                dc.bound_images.emplace_back(id);
                texture_cache.MarkFound(id);
                BbEngine::GxTextureViews::Moved(texture_cache.GetImage(id).view_entry);
                texture_cache.GetImage(id).binding.is_target = 1u;
            }
        }
        if (const auto id = db_desc.first; id) {
            dc.bound_images.emplace_back(id);
            texture_cache.MarkFound(id);
            BbEngine::GxTextureViews::Moved(texture_cache.GetImage(id).view_entry);
            texture_cache.GetImage(id).binding.is_target = 1u;
        }
    } else if (t.hit) {
        std::array<VideoCore::ImageId, T::kSlots> ids{};
        std::array<VideoCore::ImageViewInfo, T::kSlots> views{};
        for (u32 cb = 0; cb < colors; ++cb) {
            ids[cb] = cb_descs[cb].first;
            views[cb] = cb_descs[cb].second.view_info;
        }
        ids[T::kDepthSlot] = db_desc.first;
        views[T::kDepthSlot] = db_desc.second.view_info;
        const u64 start = __rdtsc();
        FindTargets(pipeline);
        c.find_cycles += __rdtsc() - start;
        ++c.finds_timed;
        ++c.compared;
        bool differ = false;
        for (u32 s = 0; s < T::kSlots; ++s) {
            if (s >= colors && s != T::kDepthSlot) {
                continue;
            }
            const auto& now_id = s == T::kDepthSlot ? db_desc.first : cb_descs[s].first;
            const bool id_differs = now_id != ids[s];
            const bool view_differs = now_id && !id_differs &&
                                      !((s == T::kDepthSlot ? db_desc.second.view_info : cb_descs[s].second.view_info) == views[s]);
            c.slot_id_differ[s] += id_differs;
            c.slot_view_differ[s] += view_differs;
            differ |= id_differs || view_differs;
        }
        if (differ) {
            ++c.differ;
            if (action == B::Action::TakeAndCompare) {
                WholeTakeOff("a target memoized by GX object differs from the register lookup");
            }
        }
    } else {
        FindTargets(pipeline);
    }
    if (!(t.hit && !compare)) {
        T::Found(t.chain, now);
    }
}

BbEngine::GxWholeBinds::Miss Rasterizer::WholeTakeMiss(std::span<const BbEngine::GxWholeBinds::Stream> streams,
                                                      std::span<const BbEngine::GxWholeBinds::Range> ranges,
                                                      BbEngine::GxWholeBinds::SealCache& seals) {
    namespace V = BbEngine::GxWholeBinds;
    const auto seal_once = [streams](V::SealCache& cache) {
        const u32 count = u32(std::min<std::size_t>(streams.size(), V::kMaxStreams));
        std::array<u64, V::kMaxStreams> bases{}, sizes{};
        for (u32 i = 0; i < count; ++i) {
            bases[i] = streams[i].base;
            sizes[i] = streams[i].base ? streams[i].size : 0;
        }
        std::array<BbEngine::GxObjects::SealedExtent, V::kMaxStreams> found{};
        BbEngine::GxObjects::SealedFindAll(bases.data(), sizes.data(), count, found.data());
        std::array<V::Extent, V::kMaxStreams> extents{};
        for (u32 i = 0; i < count; ++i) extents[i] = {found[i].found, found[i].id, found[i].generation, found[i].base, found[i].bytes};
        return V::SealOnce(BbEngine::GxObjects::SealingOn(), streams.first(count), std::span<const V::Extent>(extents.data(), count),
                           BbEngine::GxSealed::Holds, cache);
    };
    const auto clean = [this](u64 base, u64 size, bool in_place) { return buffer_cache.StillClean(base, size, in_place); };
    return V::TakeMiss(buffer_cache.MemoAllowed(), seals, seal_once, BbEngine::GxObjects::SealedValid, ranges, clean);
}

void Rasterizer::WholeVertexBinds(const GraphicsPipeline* pipeline, const PreparedDraw* prepared) {
    namespace V = BbEngine::GxWholeBinds;
    namespace B = BbEngine::GxWholeStageB;
    static const bool census = BbEngine::VertexCensus::On();
    auto& dc = Dc();
    auto& w = whole_v;
    auto& c = w.counts;
    ++c.resolves;
    const u32 count = u32(dc.packet_vsharps.size());
    if (count > V::kMaxStreams || dc.packet_vkeys.size() != count || census || FrameCapture::Active() ||
        own_buffers_mode == BbEngine::Batch::On) {
        V::Drop(w.chain);
        ResolveVertexBuffersRegister(pipeline, prepared);
        return;
    }
    ++c.covered;
    const auto& regs = Regs();
    V::VertexKey now{};
    now.pipeline = reinterpret_cast<u64>(pipeline);
    now.bind_generation = buffer_cache.BindGeneration();
    now.count = count;
    now.step_rate[0] = regs.vgt_instance_step_rate_0;
    now.step_rate[1] = regs.vgt_instance_step_rate_1;
    std::array<V::Stream, V::kMaxStreams> streams{};
    for (u32 i = 0; i < count; ++i) {
        const auto& sharp = dc.packet_vsharps[i];
        std::memcpy(now.sharps[i], &sharp, sizeof now.sharps[i]);
        now.keys[i] = dc.packet_vkeys[i];
        streams[i] = {sharp.base_address, sharp.GetSize(), dc.packet_vkeys[i]};
    }
    const std::span<const V::Stream> list(streams.data(), count);
    const bool keyed = V::AllKeyed(list);
    V::Miss miss = keyed ? V::Classify(w.chain.valid, w.chain.memo_serial, w.key, now, w.chain.serial) : V::Miss::Unkeyed;
    if (miss == V::Miss::Hit) {
        miss = WholeTakeMiss(list, std::span<const V::Range>(w.chain.ranges.data(), w.chain.num_ranges), w.chain.seals);
    }
    const B::Action action = whole_b.draw_action;
    const bool compare = action == B::Action::Compare || action == B::Action::TakeAndCompare;
    if (miss == V::Miss::Hit && !compare) {
        ++c.hits;
        ++c.taken;
        for (u32 i = 0; i < w.chain.num_ranges; ++i) {
            const auto& range = w.chain.ranges[i];
            buffer_cache.NoteBound(range.base, range.size);
            dc.needs_barrier |= runtime.IsBufferAccessed(static_cast<const VideoCore::Buffer*>(range.buffer), range.offset,
                                                         range.size);
        }
        if (dc.motion_draw || dc.capture_draw) {
            dc.motion_geometry = w.motion_geometry;
        }
        V::Took(w.chain);
        return;
    }
    if (miss == V::Miss::Hit) {
        ++c.hits;
        const auto before = dc.vertex_binds;
        const u64 start = __rdtsc();
        ResolveVertexBuffersRegister(pipeline, prepared);
        c.vertex_cycles += __rdtsc() - start;
        ++c.vertex_timed;
        ++c.compared;
        const auto& after = dc.vertex_binds;
        const bool handles = before.host_buffers != after.host_buffers;
        const bool offsets = before.host_offsets != after.host_offsets;
        const bool layout = before.host_sizes != after.host_sizes || before.host_strides != after.host_strides ||
                            before.attributes != after.attributes || before.bindings != after.bindings ||
                            before.num_buffers != after.num_buffers;
        c.differ_handles += handles;
        c.differ_offsets += offsets;
        c.differ_layout += layout;
        if (handles || offsets || layout) {
            ++c.differ;
            if (action == B::Action::TakeAndCompare) {
                WholeTakeOff("vertex buffers bound by GX object differ from the register path");
            }
        }
    } else {
        ++c.misses[u32(miss)];
        ResolveVertexBuffersRegister(pipeline, prepared);
    }
    const V::Miss verdict = V::MemoVerdict(keyed, std::span<const V::Range>(w.chain.noted.data(), w.chain.num_noted));
    if (verdict == V::Miss::Hit) {
        ++c.kept;
        w.key = now;
        w.motion_geometry = dc.motion_geometry;
        V::Keep(w.chain);
    } else {
        V::Drop(w.chain);
        if (verdict != V::Miss::Unkeyed) {
            ++c.misses[u32(verdict)];
        }
    }
}

void Rasterizer::WholeIndexBind(VAddr address, u32 bytes, vk::IndexType type) {
    namespace V = BbEngine::GxWholeBinds;
    namespace B = BbEngine::GxWholeStageB;
    auto& dc = Dc();
    auto& w = whole_v;
    auto& c = w.counts;
    ++c.index_covered;
    const V::IndexKey now{dc.packet_index_key, address, bytes, buffer_cache.BindGeneration(), u32(type), 0};
    bool hit = V::IndexHit(w.index_valid, w.index_key, now);
    if (hit) {
        const V::Stream stream{address, bytes, now.key};
        const V::Range range{w.index_buffer, w.index_offset, address, bytes, true, w.index_in_place};
        const V::Miss take = WholeTakeMiss(std::span<const V::Stream>(&stream, 1), std::span<const V::Range>(&range, 1), w.index_seals);
        if (take != V::Miss::Hit) {
            hit = false;
            ++c.index_misses[u32(take)];
        }
    }
    const B::Action action = whole_b.draw_action;
    const bool compare = action == B::Action::Compare || action == B::Action::TakeAndCompare;
    if (hit && !compare) {
        ++c.index_hits;
        ++c.index_taken;
        buffer_cache.NoteBound(address, bytes);
        dc.needs_barrier |= runtime.IsBufferAccessed(w.index_buffer, w.index_offset, bytes);
        dc.index_bind = {w.index_buffer->Handle(), w.index_offset, type};
        return;
    }
    const u64 start = __rdtsc();
    const auto [buffer, offset] = BindVertexRange(now.key, address, bytes);
    dc.needs_barrier |= runtime.IsBufferAccessed(buffer, offset, bytes);
    dc.index_bind = {buffer->Handle(), offset, type};
    if (hit) {
        c.index_cycles += __rdtsc() - start;
        ++c.index_timed;
        ++c.index_hits;
        ++c.index_compared;
        if (buffer != w.index_buffer || offset != w.index_offset) {
            ++c.index_differ;
            if (action == B::Action::TakeAndCompare) {
                WholeTakeOff("an index buffer bound by GX object differs from the register path");
            }
        }
    }
    const V::Miss index_verdict = V::IndexVerdict(buffer_cache.Persistent(buffer));
    w.index_valid = index_verdict == V::Miss::Hit;
    w.index_in_place = buffer_cache.InPlaceRange(address, bytes);
    V::ForgetSeals(w.index_seals);
    c.index_not_kept += !w.index_valid;
    ++c.index_misses[u32(index_verdict)];
    w.index_key = now;
    w.index_buffer = buffer;
    w.index_offset = offset;
}

bool Rasterizer::BeginScalarsSame(const GraphicsPipeline* pipeline) const {
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = Regs();
    const auto& m = begin_memo.signature;
    u32 depth_control = 0;
    const auto* fields = DrawFields(BbEngine::GxDrawState::Reader::BeginScalarsSame);
    std::memcpy(&depth_control, fields ? &fields->depth_control : &regs.depth_control, sizeof depth_control);
    for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        const u8 samples = cb < u32(std::bit_width(key.mrt_mask)) ? u8(key.color_samples[cb]) : u8(0);
        if (m.color_samples[cb] != samples) {
            return false;
        }
    }
    return m.mrt_mask == key.mrt_mask && m.num_samples == key.num_samples &&
           m.motion == ((key.motion_vectors & Shader::MotionVectors::VertexOutputs) != 0) &&
           m.scene_started == scene_started && m.raster_scaling == upscaler->RasterScaling() &&
           m.upscaler_state == upscaler->RedirectState() && m.generation == texture_cache.RegistryGeneration() &&
           m.depth_control == depth_control && m.depth_valid == regs.depth_buffer.DepthValid() &&
           m.stencil_valid == regs.depth_buffer.StencilValid();
}

bool Rasterizer::WholeBeginFast(const GraphicsPipeline* pipeline) {
    namespace T = BbEngine::GxWholeTargets;
    namespace B = BbEngine::GxWholeStageB;
    auto& t = whole_t;
    auto& c = t.counts;
    const bool predicted = T::BeginFastNow(t.chain, t.hit, begin_memo.valid, BeginScalarsSame(pipeline));
    if (!predicted) {
        return false;
    }
    if (whole_b.draw_action == B::Action::Take) {
        ++c.begin_fast;
        return true;
    }
    const u64 start = __rdtsc();
    const BeginSignature full = MakeBeginSignature(pipeline);
    const bool same = full == begin_memo.signature;
    c.signature_cycles += __rdtsc() - start;
    ++c.signatures_timed;
    ++c.begin_compared;
    if (!same) {
        ++c.begin_differ;
        if (whole_b.draw_action == B::Action::TakeAndCompare) {
            WholeTakeOff("a render state memoized by GX object differs from the register signature");
        }
    }
    return false;
}

BbEngine::GxWholeProof::Totals Rasterizer::WholeProofTotals() const {
    namespace P = BbEngine::GxWholeProof;
    P::Totals t;
    t.covered = whole_b.counts.covered;
    t.turned_off = whole_b.take_off || BbEngine::GxWholeRoute::Disabled();
    auto& a = t.parts[u32(P::Part::StageAPipeline)];
    BbEngine::GxWholeRoute::Checks(a.checked, a.differ);
    t.parts[u32(P::Part::StageBRegisters)] = {whole_b.counts.checked, whole_b.counts.differ};
    t.parts[u32(P::Part::Targets)] = {whole_t.counts.compared, whole_t.counts.differ};
    t.parts[u32(P::Part::RenderPass)] = {whole_t.counts.begin_compared, whole_t.counts.begin_differ};
    t.parts[u32(P::Part::VertexBinds)] = {whole_v.counts.compared, whole_v.counts.differ};
    t.parts[u32(P::Part::IndexBinds)] = {whole_v.counts.index_compared, whole_v.counts.index_differ};
    return t;
}

void Rasterizer::WholeProofReport(BbEngine::GxWhole::Mode mode, char* line, std::size_t size) {
    using BbEngine::GxWhole::Mode;
    const bool boxed = BbEngine::GxRecords::WholeRequested() == Mode::Compare;
    if (mode == Mode::Off || whole_proof_final) {
        return;
    }
    const bool closed = boxed && BbEngine::ProofBox::Closed();
    const std::size_t used = BbEngine::GxWholeProof::FormatLine(line, size - 1, boxed ? Mode::Compare : mode, WholeProofTotals(),
                                                                closed ? "compare window" : "so far");
    line[used] = '\n';
    WriteWholeLine(line, used + 1);
    whole_proof_final = closed;
}

void Rasterizer::WholeReport(BbEngine::GxWhole::Mode mode) {
    namespace B = BbEngine::GxWholeStageB;
    auto& w = whole_b;
    const u64 frame = BbStats::gpu_frames.load(std::memory_order_relaxed);
    if (frame < w.next_report_frame) {
        return;
    }
    w.next_report_frame = frame + B::kReportFrames;
    std::array<u64, B::kCountWords> now, shown;
    std::memcpy(now.data(), &w.counts, sizeof w.counts);
    std::memcpy(shown.data(), &w.shown, sizeof w.shown);
    for (std::size_t i = 0; i < now.size(); ++i) {
        shown[i] = now[i] - shown[i];
    }
    B::Counts window;
    std::memcpy(&window, shown.data(), sizeof window);
    w.shown = w.counts;
    char line[4096];
    const std::size_t used = B::FormatLine(line, sizeof line - 1, mode, w.take_off, window);
    line[used] = '\n';
    WriteWholeLine(line, used + 1);
    if (B::InstrumentSuspect(mode, window, w.take_off)) {
        static constexpr char kSuspect[] = "GX whole stage B: INSTRUMENT SUSPECT\n";
        WriteWholeLine(kSuspect, sizeof kSuspect - 1);
    }
    WholeProofReport(mode, line, sizeof line);
    if (!BbStats::enabled || mode == BbEngine::GxWhole::Mode::Off) {
        return;
    }
    namespace T = BbEngine::GxWholeTargets;
    auto& t = whole_t;
    const u64 tsc = __rdtsc();
    const auto time = std::chrono::steady_clock::now();
    const double us = std::chrono::duration<double, std::micro>(time - t.report_time).count();
    const double cycles_per_us = t.report_tsc && us > 0.0 ? double(tsc - t.report_tsc) / us : 0.0;
    t.report_tsc = tsc;
    t.report_time = time;
    t.counts.prepares = t.chain.serial;
    std::array<u64, T::kCountWords> target_now, target_shown;
    std::memcpy(target_now.data(), &t.counts, sizeof t.counts);
    std::memcpy(target_shown.data(), &t.shown, sizeof t.shown);
    for (std::size_t i = 0; i < target_now.size(); ++i) {
        target_shown[i] = target_now[i] - target_shown[i];
    }
    T::Counts targets;
    std::memcpy(&targets, target_shown.data(), sizeof targets);
    t.shown = t.counts;
    const std::size_t target_used = T::FormatLine(line, sizeof line - 1, mode, targets, cycles_per_us);
    line[target_used] = '\n';
    WriteWholeLine(line, target_used + 1);
    if (T::InstrumentSuspect(mode, targets)) {
        static constexpr char kTargetsSuspect[] = "GX whole targets: INSTRUMENT SUSPECT\n";
        WriteWholeLine(kTargetsSuspect, sizeof kTargetsSuspect - 1);
    }
    namespace V = BbEngine::GxWholeBinds;
    auto& v = whole_v;
    std::array<u64, V::kCountWords> binds_now, binds_shown;
    std::memcpy(binds_now.data(), &v.counts, sizeof v.counts);
    std::memcpy(binds_shown.data(), &v.shown, sizeof v.shown);
    for (std::size_t i = 0; i < binds_now.size(); ++i) {
        binds_shown[i] = binds_now[i] - binds_shown[i];
    }
    V::Counts binds;
    std::memcpy(&binds, binds_shown.data(), sizeof binds);
    v.shown = v.counts;
    const std::size_t binds_used = V::FormatLine(line, sizeof line - 1, mode, binds, cycles_per_us);
    line[binds_used] = '\n';
    WriteWholeLine(line, binds_used + 1);
    if (V::InstrumentSuspect(mode, binds)) {
        static constexpr char kBindsSuspect[] = "GX whole binds: INSTRUMENT SUSPECT\n";
        WriteWholeLine(kBindsSuspect, sizeof kBindsSuspect - 1);
    }
    BbEngine::GxObjects::SealLevels seals;
    const bool sealing = BbEngine::GxObjects::SealedLevels(&seals);
    const std::size_t seals_used = V::FormatSeals(line, sizeof line - 1, sealing, seals.live, seals.sealed, seals.notes);
    line[seals_used] = '\n';
    WriteWholeLine(line, seals_used + 1);
}

void Rasterizer::ApplyGxRecord(const GraphicsPipeline* pipeline, const PreparedDraw*& used_prepared,
                               u64 gx_record, bool is_indexed_draw) {
    namespace Gx = BbEngine::GxBindings;
    static_assert(sizeof(Gx::Entry) == sizeof(Shader::Native::TablePlan::Entry));
    const auto& regs = liverpool->regs;
    static const bool layout = [&] {
        const auto at = [&](const void* field) {
            return u32(reinterpret_cast<const u32*>(field) - regs.reg_array.data()) -
                   AmdGpu::Regs::ContextRegWordOffset;
        };
        const bool same =
            at(&regs.color_target_mask) == 0x8e && at(&regs.blend_control[0]) == 0x1e0 &&
            at(&regs.blend_constants) == 0x105 && at(&regs.depth_control) == 0x200 &&
            at(&regs.stencil_control) == 0x10b && at(&regs.stencil_ref_front) == 0x10c &&
            at(&regs.stencil_ref_back) == 0x10d && at(&regs.clipper_control) == 0x204 &&
            at(&regs.polygon_control) == 0x205 && at(&regs.viewports[0]) == 0x10f &&
            at(&regs.viewport_depths[0]) == 0xb4 && at(&regs.viewport_scissors[0]) == 0x94 &&
            at(&regs.color_buffers[0]) == 0x318 && at(&regs.depth_buffer) == 0x10;
        if (!same) {
            std::printf("GX records: the register layout is not GX's; render state stays with the registers\n");
        }
        return same;
    }();
    constexpr Shader::SwStage kStages[Gx::kStages] = {Shader::SwStage::Vertex,
                                                      Shader::SwStage::Fragment};
    const u32 unfilled = pipeline_cache.GxUnfilled();
    u32 refreshed = 0;
    const auto refresh = [&](u32 s) {
        if ((unfilled >> s) & 1) {
            const_cast<Shader::Info*>(pipeline->GetStages()[u32(kStages[s])])->RefreshFlatBuf();
            refreshed |= 1u << s;
        }
    };
    const Gx::State* state = BbEngine::GxRecords::Taken(gx_record);
    if (!state) {
        refresh(0);
        refresh(1);
        BbEngine::GxRecords::NoteDraw(Gx::NoState, 0, false);
        gx_whole_verdict = {Gx::NoState, false, false, unfilled != 0};
        return;
    }
    const bool compare = BbEngine::GxRecords::Compared();
    struct FillOp {
        u16 flat;
        u8 dynamic;
        Gx::Fill fill;
        u32 offset;
    };
    struct FillPlan {
        const Shader::Info* info = nullptr;
        u64 shader = 0;
        u64 inputs_hash = 0;
        u32 size = 0;
        std::vector<FillOp> ops;
        Gx::Reason reason = Gx::Covered;
        BbEngine::GxFillRuns::Program runs;
    };
    thread_local std::unordered_map<u64, FillPlan> plans;
    thread_local std::vector<Gx::Fill> fills;
    thread_local std::vector<u32> scratch;
    thread_local std::vector<u32> runs_scratch;
    thread_local std::vector<BbEngine::GxFillRuns::Op> runs_ops;
    const bool use_runs = fill_runs_mode != BbEngine::Batch::Off && !compare;
    Gx::Reason bindings = Gx::Covered;
    bool not_checked = false;
    for (u32 s = 0; s < Gx::kStages; ++s) {
        const auto* info = pipeline->GetStages()[u32(kStages[s])];
        if (!info) {
            continue;
        }
        if (!compare && !((unfilled >> s) & 1)) {
            not_checked = true;
            continue;
        }
        const Gx::Stage& stage = state->stages[s];
        auto& flat = const_cast<Shader::Info*>(info)->flattened_ud_buf;
        const auto& table_plan = info->table_plan;
        const u32 size = u32(flat.size());
        if (plans.size() > 8192) {
            plans.clear();
        }
        FillPlan& plan = plans[reinterpret_cast<u64>(info) * 0x9E3779B97F4A7C15ull ^ stage.shader];
        if (plan.info != info || plan.shader != stage.shader || plan.inputs_hash != stage.inputs_hash ||
            plan.size != size) {
            plan.info = info;
            plan.shader = stage.shader;
            plan.inputs_hash = stage.inputs_hash;
            plan.size = size;
            plan.ops.clear();
            fills.assign(size, Gx::Fill{});
            const Gx::Plan entries{reinterpret_cast<const Gx::Entry*>(table_plan.entries.data()),
                                   u32(table_plan.entries.size()), table_plan.valid};
            plan.reason = size > 0xffff ? Gx::Outside : Gx::Prepare(stage, entries, size, fills.data());
            for (u32 f = 0; f < size && plan.reason == Gx::Covered; ++f) {
                if (fills[f].from == Gx::FromNone) {
                    continue;
                }
                const bool table = f >= Shader::Native::TablePlan::FirstFlat;
                const auto* entry = table ? &table_plan.entries[f - Shader::Native::TablePlan::FirstFlat] : nullptr;
                plan.ops.push_back({u16(f), u8(entry && entry->expr_len), fills[f], entry ? entry->offset : 0});
            }
            plan.runs = {};
            if (use_runs) {
                runs_ops.clear();
                for (const FillOp& op : plan.ops) {
                    runs_ops.push_back({op.flat, op.dynamic, op.fill, op.offset});
                }
                BbEngine::GxFillRuns::Build(runs_ops.data(), u32(runs_ops.size()), plan.runs);
            }
        }
        Gx::Reason reason = state->reason != Gx::Covered ? static_cast<Gx::Reason>(state->reason) : plan.reason;
        u32* out = flat.data();
        if (compare && reason == Gx::Covered) {
            scratch.assign(flat.begin(), flat.end());
            out = scratch.data();
        }
        const auto dynamic_offset = [&](const BbEngine::GxFillRuns::Op& op, const u32* values) {
            return table_plan.Offset(table_plan.entries[op.flat - Shader::Native::TablePlan::FirstFlat], values);
        };
        const bool runs_ready = use_runs && plan.runs.ops.size() == plan.ops.size();
        if (fill_runs_mode == BbEngine::Batch::On && reason == Gx::Covered &&
            Lantern::Steps::Get(Lantern::StepId::gx_fill_runs) != Lantern::Mode::Off) {
            auto& slot = Lantern::Steps::Slot();
            Lantern::Steps::Covered(slot, Lantern::StepId::gx_fill_runs, runs_ready);
            if (runs_ready) {
                Lantern::Steps::Used(slot, Lantern::StepId::gx_fill_runs);
            }
        }
        if (runs_ready && fill_runs_mode == BbEngine::Batch::On) {
            if (reason == Gx::Covered) {
                reason = BbEngine::GxFillRuns::Run(plan.runs, *state, s, out, dynamic_offset);
            }
        } else {
            const bool checking = runs_ready && fill_runs_mode == BbEngine::Batch::Compare && reason == Gx::Covered;
            Gx::Reason runs_reason = Gx::Covered;
            if (checking) {
                runs_scratch.assign(flat.begin(), flat.end());
                runs_reason = BbEngine::GxFillRuns::Run(plan.runs, *state, s, runs_scratch.data(), dynamic_offset);
            }
            for (const FillOp& op : plan.ops) {
                if (reason != Gx::Covered) {
                    break;
                }
                const u32 offset =
                    op.dynamic ? table_plan.Offset(table_plan.entries[op.flat - Shader::Native::TablePlan::FirstFlat], out)
                               : op.offset;
                reason = Gx::Value(*state, s, op.fill, offset, out[op.flat]);
            }
            if (checking && fill_runs_step) {
                BbEngine::Batch::Note(fill_runs_step, runs_reason == reason &&
                                                          std::equal(runs_scratch.begin(), runs_scratch.end(), flat.begin()));
            }
        }
        if (reason != Gx::Covered) {
            bindings = bindings == Gx::Covered ? reason : bindings;
            if (!compare) {
                refresh(s);
            }
            continue;
        }
        if (compare) {
            for (const FillOp& op : plan.ops) {
                BbEngine::GxRecords::NoteWord(s, op.flat, out[op.flat], flat[op.flat], info->pgm_hash);
            }
        }
    }
    const Gx::Render render = state->render;
    if (!compare && !BbEngine::GxRecords::Intact()) {
        const u32 stale = pipeline_cache.FreshFlatsOn()
                              ? BbEngine::PipelineMemo::StagesToRefresh(unfilled, refreshed)
                              : ~0u;
        for (u32 s = 0; s < Gx::kStages; ++s) {
            const auto* info = pipeline->GetStages()[u32(kStages[s])];
            if (info && ((stale >> s) & 1)) {
                const_cast<Shader::Info*>(info)->RefreshFlatBuf();
            }
        }
        BbEngine::GxRecords::NoteDraw(Gx::NoState, 0, false);
        gx_whole_verdict = {Gx::NoState, false, not_checked, unfilled != 0};
        return;
    }
    if (unfilled) {
        used_prepared = nullptr;
    }
    std::array<Gx::Register, Gx::kMaxRegisters> list;
    thread_local Gx::RenderMemo last_render;
    const bool unchanged = !compare && Gx::Unchanged(last_render, render);
    const u32 count = layout && !unchanged ? Gx::Registers(render, list.data()) : 0;
    gx_state = state;
    if (render.index_known && is_indexed_draw) {
        BbEngine::GxRecords::NoteTarget(-2, render.index_base, regs.index_base_address.Address());
    }
    u32 differing = 0;
    for (u32 i = 0; i < count; ++i) {
        const u32 old = regs.reg_array[AmdGpu::Regs::ContextRegWordOffset + list[i].index];
        BbEngine::GxRecords::NoteRegister(list[i].index, list[i].value, old);
        if (!compare && old != list[i].value && differing < gx_registers.size()) {
            gx_registers[differing++] = {list[i].index, list[i].value};
        }
    }
    if (compare) {
        for (u32 i = 0; i < AmdGpu::NUM_COLOR_BUFFERS && i < 8; ++i) {
            if (render.color[i]) {
                BbEngine::GxRecords::NoteTarget(int(i), render.color[i],
                                                regs.color_buffers[i].Address());
            }
        }
        if (render.depth) {
            BbEngine::GxRecords::NoteTarget(-1, render.depth, regs.depth_buffer.DepthAddress());
        }
    } else {
        num_gx_registers = differing;
    }
    if (count) {
        Gx::Keep(last_render, render, differing == 0);
    }
    BbEngine::GxRecords::NoteDraw(bindings, 0, layout);
    gx_whole_verdict = {static_cast<u8>(bindings), layout, not_checked, unfilled != 0};
}

// BB_PROXY_TRACE (defined with BindTextures).
static bool ProxyTraceOn();
static void FlushProxyReads(bool reduced, const VideoCore::Image* target);

void Rasterizer::DrawRecord(const GraphicsPipeline* pipeline, const PreparedDraw* used_prepared,
                            bool is_indexed, u32 index_offset) {
    auto& dc = Dc();
    BB_SECTION(DrawRecord);
    buffer_cache.NewPacket();
    if (DrawPipe::OnStageB()) {
        FrameCapture::Poll();
        scheduler.PopPendingOperations();
    }
    // bbport: under SET_PREDICATION on a block known to read occluded (vk_occlusion.h).
    if (occlusion && occlusion->SkipDraw()) {
        return;
    }
    // bbport (BB_PREUPLOAD): once a frame, guest GPU memory the CPU wrote and then left alone is
    // uploaded ahead of its use, BB_PREUPLOAD_MB (16) at most per frame.
    if (const u32 frame = BbStats::frame_number.load(std::memory_order_relaxed);
        frame != preupload_frame) {
        preupload_frame = frame;
        BB_SECTION(Preupload);
        static const u64 budget = [] {
            const char* env = std::getenv("BB_PREUPLOAD_MB");
            return (env ? std::strtoull(env, nullptr, 10) : 16ull) << 20;
        }();
        buffer_cache.Preupload(budget);
    }
    const auto& regs = Regs();
    // bbport: the pass copying a finished frame to a display buffer; the previous draw's
    // target is that frame.
    if (camera_motion->Enabled() && regs.color_buffers[0] &&
        FrameCapture::IsDisplayBuffer(regs.color_buffers[0].Address())) {
        dc.census_other = true;
        scene_started = false;
        // bbport: native HDR output: the gain map of the frame this pass copies, for this
        // display buffer (before OnFrameStart forgets the frame's UI phase).
        upscaler->OnDisplayPass(regs.color_buffers[0].Address(), cb_descs[0].first);
        previous_scene_depth = camera_motion->Depth(); // the last G-buffer pass's (bbport)
        camera_motion->OnDisplayPass(cb_descs[0].first);
        EffectsOnFrameEnd();
        if (upscaler->OnFrameStart()) {
            object_motion->InvalidateHistory();
            camera_motion->InvalidateHistory();
        }
        camera_motion->SetJitter(upscaler->Jitter());
        object_motion->OnFrameStart();
        NoteFrameStart();
        static const char* scene_debug = std::getenv("BB_SCENE_DEBUG");
        scene_debug_frame = scene_debug && std::remove(scene_debug) == 0;
        scene_targets->debug = scene_debug_frame;
    }
    dc.census_other |= FrameCapture::Active();
    dc.bind_prepared = used_prepared;
    dc.motion_draw = (pipeline->GetGraphicsKey().motion_vectors & Shader::MotionVectors::VertexOutputs) != 0;
    dc.capture_draw = (pipeline->GetGraphicsKey().motion_vectors & Shader::MotionVectors::VertexCapture) != 0;
    dc.motion_geometry = 0;

    PrepareRenderState(pipeline);
    NotifyUiDraw(pipeline);
    EffectsBeforeResources(pipeline);
    const PreparedDraw* draw_prepared = dc.bind_prepared;
    // bbport: vertex and index buffers are resolved while the helper binds textures (their
    // commands are recorded after BeginRendering, as before).
    dc.draw_inputs = {pipeline, draw_prepared, index_offset, is_indexed, true, false};
    bool bound;
    if (!stageb_counts) {
        bound = BindResources(pipeline);
    } else {
        namespace Counts = BbEngine::StageBCounts;
        dc.bind_sample = {};
        const u64 start = __rdtsc();
        bound = BindResources(pipeline);
        const u64 spent = __rdtsc() - start;
        const u64 inputs = dc.bind_sample.cycles[Counts::BindVertex] + dc.bind_sample.cycles[Counts::BindIndex];
        dc.bind_sample.cycles[Counts::BindDescriptors] = spent > inputs ? spent - inputs : 0;
    }
    dc.bind_prepared = nullptr; // indirect draws and dispatches bind without prepared sharps
    const bool inputs_resolved = dc.draw_inputs.resolved;
    dc.draw_inputs.pending = false;
    if (!bound) {
        return;
    }
    if (upscaler->ProbeNoting() && cb_descs[0].first) {
        std::string sampled;
        for (const auto& [image_id, desc] : dc.image_bindings) {
            if (!image_id) {
                continue;
            }
            const auto& image = texture_cache.GetImage(image_id);
            sampled += fmt::format(" [texture {:#x}+{:#x} {}x{} fmt {} uid {}{}{} view level {}; asked {:#x} {}x{}; shares "
                                   "memory with:{}]",
                                   image.info.guest_address, image.info.guest_size, image.info.size.width,
                                   image.info.size.height, u32(image.info.pixel_format), image.image_uid,
                                   image.usage.render_target ? " RT" : "",
                                   True(image.flags & VideoCore::ImageFlagBits::GpuModified) ? " gpu" : "",
                                   desc ? desc->view_info.range.base.level : 0u,
                                   desc ? desc->info.guest_address : 0ull, desc ? desc->info.size.width : 0u,
                                   desc ? desc->info.size.height : 0u,
                                   texture_cache.DescribeImagesIn(image.info.guest_address, image.info.guest_size));
        }
        upscaler->NoteProbeTextures(cb_descs[0].first, std::move(sampled));
    }
    const auto state = BeginRendering(pipeline);
    if (ProxyTraceOn()) {
        const auto target = cb_descs[0].first ? cb_descs[0].first : db_desc.first;
        FlushProxyReads(dc.push_data.scene_size != 0,
                        target ? &texture_cache.GetImage(target) : nullptr);
    }

    if (!stageb_counts) {
        if (!inputs_resolved) {
            ResolveVertexBuffers(pipeline, draw_prepared);
            if (is_indexed) {
                ResolveIndexBuffer(index_offset);
            }
        }
        EmitVertexBuffers();
        if (is_indexed) {
            EmitIndexBuffer();
        }
    } else {
        namespace Counts = BbEngine::StageBCounts;
        auto& cycles = dc.bind_sample.cycles;
        u64 at = __rdtsc();
        const auto lap = [&](u32 bind) {
            const u64 now = __rdtsc();
            cycles[bind] += now - at;
            at = now;
        };
        if (!inputs_resolved) {
            ResolveVertexBuffers(pipeline, draw_prepared);
            lap(Counts::BindVertex);
            if (is_indexed) {
                ResolveIndexBuffer(index_offset);
                lap(Counts::BindIndex);
            }
        }
        EmitVertexBuffers();
        lap(Counts::BindVertex);
        if (is_indexed) {
            EmitIndexBuffer();
            lap(Counts::BindIndex);
        }
    }

    if (dc.needs_barrier) {
        runtime.FlushBarriers();
    }

    // bbport: screen-space (clip disabled) draws into the upscaler's output-size images.
    dc.push_data.xscale *= target_scale[0];
    dc.push_data.xoffset = dc.push_data.xoffset*target_scale[0]+target_offset[0];
    dc.push_data.yscale *= target_scale[1];
    dc.push_data.yoffset = dc.push_data.yoffset*target_scale[1]+target_offset[1];
    if (dc.motion_draw && dc.motion_geometry) {
        BB_SECTION(Motion);
        const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
        const auto [base_vertex, first_instance] =
            GetDrawOffsets(regs, vs, pipeline->GetFetchShader());
        const u32 index_size =
            regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16 ? 2u : 4u;
        const VAddr index_address = is_indexed
            ? regs.index_base_address.Address<VAddr>() + u64(index_offset) * index_size : 0;
        // Without a character-size skeleton the draw is gated on its bone palette changing
        // since last frame (model constants follow the camera, the palette does not). The
        // check comes first: most gated draws are static world pieces with long index lists.
        static const bool all_motion = [] {
            const char* value = std::getenv("BB_OBJECT_MOTION_ALL");
            return value && value[0] == '1';
        }();
        bool gated = !all_motion;
        u64 palette = 0;
        u64 motion_object = 0;
        bool character = false;
        for (const auto& resource : vs.buffers) {
            if (resource.IsSpecial()) continue;
            const auto buffer = resource.GetSharp(vs);
            const u32 size = buffer.GetSize();
            if (!buffer.Valid() || buffer.GetStride() != 16) continue;
            const auto role = Motion::ClassifyBuffer(size);
            if (role == Motion::BufferRole::Skeleton) {
                gated = false;
                character = true;
                motion_object = buffer.base_address;
                break;
            }
            const VAddr address = buffer.base_address;
            if (role == Motion::BufferRole::SmallSkeleton && !motion_object) {
                motion_object = address;
            }
            if (role == Motion::BufferRole::SmallSkeleton &&
                buffer_cache.IsRegionGpuWrittenTracked(address, size)) {
                gated = false;
                break;
            }
            if (role == Motion::BufferRole::SmallSkeleton &&
                memory->IsValidGpuMapping(address, 0) &&
                memory->ClampRangeSize(address, size) == size) {
                palette = XXH3_64bits_withSeed(reinterpret_cast<const void*>(address), size,
                                               palette);
            }
        }
        const u32 instances = regs.num_instances.NumInstances();
        const u64 index_bytes = u64(regs.num_indices) * index_size;
        dc.push_data.motion_param = object_motion->Draw({
            .draw = {.shader = vs.pgm_hash,
                     .geometry = dc.motion_geometry,
                     .indices = index_address,
                     .index_count = regs.num_indices,
                     .instances = instances,
                     .first_instance = first_instance},
            .gate = {.shader = vs.pgm_hash,
                     .geometry = dc.motion_geometry,
                     .indices = index_address,
                     .index_count = regs.num_indices,
                     .instances = instances,
                     .first_instance = first_instance},
            .palette = palette,
            .object = motion_object,
            .index_address = index_address,
            .base_vertex = s32(base_vertex),
            .index_size = is_indexed ? index_size : 0u,
            .gated = gated,
            .restart = regs.enable_primitive_restart != 0,
            .indices_valid = is_indexed && index_address &&
                             memory->IsValidGpuMapping(index_address, 0) &&
                             memory->ClampRangeSize(index_address, index_bytes) == index_bytes,
            .character = character,
        });
    }
    if (dc.capture_draw) {
        dc.census_other = true;
        EffectsCaptureDraw(regs, pipeline, is_indexed, index_offset);
    }
    if (effects_wanted) {
        const auto [effect_first_vertex, effect_first_instance] =
            GetDrawOffsets(regs, pipeline->GetStage(Shader::SwStage::Vertex), pipeline->GetFetchShader());
        EffectsBeforeBind(regs, pipeline, is_indexed, index_offset, effect_first_vertex);
    }
    if (!stageb_counts) {
        pipeline->BindResources(dc.set_writes, dc.push_data, {dc.image_infos.data(), dc.image_infos.size()},
                                {dc.buffer_infos.data(), dc.buffer_infos.size()});
    } else {
        const u64 start = __rdtsc();
        pipeline->BindResources(dc.set_writes, dc.push_data, {dc.image_infos.data(), dc.image_infos.size()},
                                {dc.buffer_infos.data(), dc.buffer_infos.size()});
        dc.bind_sample.cycles[BbEngine::StageBCounts::BindDescriptors] += __rdtsc() - start;
        dc.bind_sample.key[BbEngine::StageBCounts::BindDescriptors] = u64(VkPipelineLayout(pipeline->GetLayout()));
    }
    if (BbEngine::ProofCapture::On()) [[unlikely]] {
        namespace PD = BbEngine::ProofDigest;
        const auto& key = pipeline->GetGraphicsKey();
        static thread_local std::vector<PD::Image> digest_images;
        static thread_local std::vector<u64> digest_ranges;
        digest_images.clear();
        digest_ranges.clear();
        PD::Draw draw;
        draw.stage_hashes = {reinterpret_cast<const u64*>(key.stage_hashes.data()), key.stage_hashes.size()};
        draw.vs = key.stage_hashes[u32(Shader::SwStage::Vertex)];
        draw.ps = key.stage_hashes[u32(Shader::SwStage::Fragment)];
        draw.count = regs.num_indices;
        draw.instances = regs.num_instances.NumInstances();
        draw.indexed = is_indexed;
        if (is_indexed) {
            draw.index_size = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16 ? 2u : 4u;
            const VAddr index_address = regs.index_base_address.Address<VAddr>() + u64(index_offset) * draw.index_size;
            const u64 index_bytes = u64(regs.num_indices) * draw.index_size;
            draw.indices_readable = index_bytes && index_address && memory->IsValidGpuMapping(index_address, 0) &&
                                    memory->ClampRangeSize(index_address, index_bytes) == index_bytes;
            if (draw.indices_readable) draw.indices = {reinterpret_cast<const u8*>(index_address), std::size_t(index_bytes)};
        }
        draw.key = {reinterpret_cast<const u8*>(&key), sizeof(key)};
        for (const auto& [image_id, desc] : dc.image_bindings) {
            PD::Image entry;
            if (image_id) {
                const auto& image = texture_cache.GetImage(image_id);
                entry.bound = true;
                entry.format = u32(image.info.pixel_format);
                entry.width = image.info.size.width;
                entry.height = image.info.size.height;
                if (desc) {
                    entry.base_level = desc->view_info.range.base.level;
                    entry.levels = desc->view_info.range.extent.levels;
                }
            }
            digest_images.push_back(entry);
        }
        for (const auto& info : dc.buffer_infos) digest_ranges.push_back(u64(info.range));
        draw.images = digest_images;
        draw.buffer_ranges = digest_ranges;
        const BbEngine::ProofCapture::DigestEvent event = PD::Make(draw);
        BbEngine::ProofCapture::Note(BbEngine::ProofCapture::Kind::Digest, BbEngine::ProofCapture::Bytes(event));
    }
    if (dc.capture_draw) {
        if (!BindCaptureAddresses(pipeline)) {
            ResetBindings(false);
            return;
        }
    } else if (dc.motion_draw) {
        object_motion->BindAddresses(pipeline->GetLayout());
    }
    // bbport: jitter geometry drawn with the scene depth, not full-screen passes (a shifted
    // full-screen quad leaves an edge column unwritten).
    dc.draw_jitter = {};
    if (upscaler->Enabled() && db_desc.first && db_desc.first == camera_motion->Depth() &&
        (regs.num_indices > 6 || regs.num_instances.NumInstances() > 1)) {
        dc.draw_jitter = upscaler->Jitter();
    }
    UpdateDynamicState(pipeline, is_indexed, state);
    MarkPass(pipeline, state);
    if (!home_queue.empty() && scheduler.WillBeginRendering(state)) {
        FlushHomes();
    }
    scheduler.BeginRendering(state);

    const auto& vs_info = pipeline->GetStage(Shader::SwStage::Vertex);
    const auto& fetch_shader = pipeline->GetFetchShader();
    const auto [vertex_offset, instance_offset] = GetDrawOffsets(regs, vs_info, fetch_shader);

    // bbport (docs/pipeline_compiles.md): a pipeline still compiling does not hold this thread
    // (nor the GPU command thread and the guest threads that drain behind it): the draw is left
    // out (scene geometry) or a recording thread binds the pipeline once it is there.
    // Everything above ran as for a draw (targets, barriers, render pass): only the draw itself
    // is missing for those frames.
    vk::Pipeline handle = pipeline->HandleIfReady();
    if (pipeline_ready_counts) [[unlikely]] {
        (handle ? pipeline_compile_stats.draws_ready : pipeline_compile_stats.draws_missed)
            .fetch_add(1, std::memory_order_relaxed);
    }
    if (!handle) [[unlikely]] {
        dc.census_other = true;
        if (SkipUncompiledDraw(pipeline)) {
            if (stageb_counts) {
                NoteDrawBinds(vk::Pipeline{}, is_indexed);
            }
            ResetBindings(false);
            scheduler.KickRecording();
            return;
        }
        handle = BindWhenCompiled(pipeline, vk::PipelineBindPoint::eGraphics);
    }
    const u32 num_indices = regs.num_indices;
    const u32 num_instances = regs.num_instances.NumInstances();
    const u32 first_vertex = vertex_offset;
    const u32 first_instance = instance_offset;
    const auto crumb = [&] {
        const auto* ps_info = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        return Breadcrumbs::Crumb{
            .kind = is_indexed ? Breadcrumbs::Kind::DrawIndexed : Breadcrumbs::Kind::Draw,
            .hash = {vs_info.pgm_hash, ps_info ? ps_info->pgm_hash : 0},
            .program = {vs_info.ProgramBase(), ps_info ? ps_info->ProgramBase() : 0},
            .count = {num_indices, num_instances, 0},
        };
    };
    // bbport: after a ZPASS dump the draw is measured by an occlusion query around just this
    // vkCmdDraw (inside the open render pass; vk_occlusion.h).
    const auto query = occlusion ? occlusion->BeginDraw(dc.push_data.scene_size)
                                 : Occlusion::DrawQuery{};
    if (query.pool) {
        dc.census_other = true;
    }
    scheduler.RecordCrumb(crumb, [=](vk::CommandBuffer cmdbuf) {
        if (handle) { // null: bound by the command before (BindWhenCompiled)
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, handle);
        }
        if (query.pool) {
            cmdbuf.beginQuery(query.pool, query.index, query.flags);
        }
        if (is_indexed) {
            cmdbuf.drawIndexed(num_indices, num_instances, 0, s32(first_vertex), first_instance);
        } else {
            cmdbuf.draw(num_indices, num_instances, first_vertex, first_instance);
        }
        if (query.pool) {
            cmdbuf.endQuery(query.pool, query.index);
        }
    });
    if (Breadcrumbs::Enabled() && num_indices == 3 && num_instances == 1) {
        if (auto* note = Breadcrumbs::BeginDraw(scheduler.CrumbStream(), u32(dc.image_infos.size()),
                                                u32(dc.buffer_infos.size()))) {
            for (const auto id : dc.bound_images) {
                Breadcrumbs::AddImage(*note, texture_cache.GetImage(id));
            }
            for (const auto& b : dc.bound_buffers) {
                Breadcrumbs::AddBuffer(*note, b.buffer->Handle(), b.buffer->CpuAddr(), b.offset, b.size);
            }
            Breadcrumbs::EndDraw(*note);
        }
    }
    EffectsAfterDraw(regs, pipeline, is_indexed, num_indices, num_instances, first_vertex);
    if (spatial_ao->Enabled()) {
        HqAoAfterDraw(pipeline, state);
    }
    if (FrameCapture::Active()) {
        const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        FrameCapture::Draw(vs_info.pgm_hash, ps ? ps->pgm_hash : 0, num_indices, num_instances);
        if (const auto& bc = regs.blend_control[0]; bc.enable && regs.color_buffers[0]) {
            char note[128];
            std::snprintf(note, sizeof(note), "\n  blend ps %08x idx %u: src %u dst %u func %u z %u%u",
                          u32(ps ? ps->pgm_hash : 0), num_indices, u32(bc.color_src_factor),
                          u32(bc.color_dst_factor), u32(bc.color_func),
                          u32(regs.depth_control.depth_enable),
                          u32(regs.depth_control.depth_write_enable));
            FrameCapture::Note(note);
        }
    }
    DebugState.IncDrawCall();
    if (stageb_counts) {
        NoteDrawBinds(handle, is_indexed);
    }

    BB_SECTION(Kick);
    ResetBindings(false);
    scheduler.KickRecording();
}

void Rasterizer::DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 stride,
                              u32 max_count, VAddr count_address, u16 vertex_sgpr_offset,
                              u16 instance_sgpr_offset) {
    RENDERER_TRACE;
    BuildDrawState();
    if (occlusion) {
        occlusion->NoteIssued();
    }
    // bbport: like direct draws, handed to the recording thread after the pipeline selection
    // (else the GPU thread waited here for a whole frame of queued draws).
    const bool pipelined = UseDrawPipe() && FilterDrawPasses() &&
                           !BbToggle::Disabled(BbToggle::PipelinedIndirectDraws);
    if (!pipelined) {
        DrainDrawPipe();
        scheduler.PopPendingOperations();
        if (!FilterDraw()) {
            return;
        }
    }

    const DrawIndirectParams params = {
        .vertex_sgpr_offset = vertex_sgpr_offset,
        .instance_sgpr_offset = instance_sgpr_offset,
    };
    const u32 srt_faults = Shader::Info::srt_walk_faults;
    const GraphicsPipeline* pipeline = pipeline_cache.GetGraphicsPipeline(params);
    if (!pipeline || Shader::Info::srt_walk_faults != srt_faults) {
        return;
    }
    const IndirectDraw indirect = {arg_address + offset, count_address, stride, max_count};
    if (pipelined) {
        PostDraw(pipeline, nullptr, is_indexed, 0, nullptr, &indirect);
        return;
    }
    DrawIndirectRecord(pipeline, is_indexed, indirect);
}

void Rasterizer::DrawIndirectRecord(const GraphicsPipeline* pipeline, bool is_indexed,
                                    const IndirectDraw& indirect) {
    auto& dc = Dc();
    if (stageb_counts) {
        BbEngine::StageBCounts::Break(dc.bind_counts);
    }
    buffer_cache.NewPacket();
    if (DrawPipe::OnStageB()) {
        FrameCapture::Poll();
        scheduler.PopPendingOperations();
    }
    if (occlusion && occlusion->SkipDraw()) {
        return;
    }
    const VAddr count_address = indirect.count;
    const u32 stride = indirect.stride;
    const u32 max_count = indirect.max_count;

    // Indirect arguments may be GPU-written: leave these draws on camera fallback.
    dc.motion_draw = false;
    dc.capture_draw = false;
    dc.motion_geometry = 0;
    PrepareRenderState(pipeline);
    NotifyUiDraw(pipeline);
    if (!BindResources(pipeline)) {
        return;
    }
    const auto state = BeginRendering(pipeline);
    if (ProxyTraceOn()) {
        const auto target = cb_descs[0].first ? cb_descs[0].first : db_desc.first;
        FlushProxyReads(dc.push_data.scene_size != 0,
                        target ? &texture_cache.GetImage(target) : nullptr);
    }

    BindVertexBuffers(pipeline);
    if (is_indexed) {
        // bbport: an indirect draw's index count is in GPU memory; NUM_INDICES may be another
        // draw's (smaller) count. The buffer's own size (INDEX_BUFFER_SIZE) bounds what it can
        // read: the larger of the two is synced, so no indices are left stale.
        const auto& regs = Regs();
        const bool is_index16 = regs.index_buffer_type.index_type == AmdGpu::IndexType::Index16;
        const u32 index_size = is_index16 ? sizeof(u16) : sizeof(u32);
        // A stale or garbage size register is not trusted past 4M indices.
        const u32 capacity = regs.max_index_size <= (4u << 20) ? regs.max_index_size : 0u;
        const u32 index_bytes = std::max(regs.num_indices, capacity) * index_size;
        const auto [index_buffer, index_offset] = buffer_cache.ObtainBuffer(
            regs.index_base_address.Address<VAddr>(), index_bytes, false);
        dc.needs_barrier |= runtime.IsBufferAccessed(index_buffer, index_offset, index_bytes);
        dc.index_bind = {index_buffer->Handle(), index_offset,
                      is_index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32};
        EmitIndexBuffer();
    }

    const auto [buffer, base] =
        buffer_cache.ObtainBuffer(indirect.args, stride * max_count, false);
    dc.needs_barrier |= runtime.IsBufferAccessed(buffer, base, stride * max_count);

    const VideoCore::Buffer* count_buffer;
    u64 count_offset;
    if (count_address != 0) {
        std::tie(count_buffer, count_offset) = buffer_cache.ObtainBuffer(count_address, 4, false);
        dc.needs_barrier |= runtime.IsBufferAccessed(count_buffer, count_offset, 4);
    }

    if (dc.needs_barrier) {
        runtime.FlushBarriers();
    }

    // bbport: screen-space (clip disabled) draws into the upscaler's output-size images.
    dc.push_data.xscale *= target_scale[0];
    dc.push_data.xoffset = dc.push_data.xoffset*target_scale[0]+target_offset[0];
    dc.push_data.yscale *= target_scale[1];
    dc.push_data.yoffset = dc.push_data.yoffset*target_scale[1]+target_offset[1];
    if (pipeline->GetGraphicsKey().motion_vectors & Shader::MotionVectors::VertexCapture) {
        dc.push_data.motion_param = 0;
    }
    pipeline->BindResources(dc.set_writes, dc.push_data, {dc.image_infos.data(), dc.image_infos.size()},
                            {dc.buffer_infos.data(), dc.buffer_infos.size()});
    if (pipeline->GetGraphicsKey().motion_vectors & Shader::MotionVectors::VertexCapture) {
        if (!BindCaptureAddresses(pipeline)) {
            ResetBindings(false);
            return;
        }
    } else if (pipeline->GetGraphicsKey().motion_vectors) {
        object_motion->BindAddresses(pipeline->GetLayout());
    }
    dc.draw_jitter = {};
    if (upscaler->Enabled() && db_desc.first && db_desc.first == camera_motion->Depth()) {
        dc.draw_jitter = upscaler->Jitter();
    }
    UpdateDynamicState(pipeline, is_indexed, state);
    MarkPass(pipeline, state);
    if (!home_queue.empty() && scheduler.WillBeginRendering(state)) {
        FlushHomes();
    }
    scheduler.BeginRendering(state);

    ASSERT(stride == (is_indexed ? sizeof(VkDrawIndexedIndirectCommand)
                                 : sizeof(VkDrawIndirectCommand)));
    // bbport: never left out (what it draws is decided in GPU memory), bound late instead.
    vk::Pipeline handle = pipeline->HandleIfReady();
    if (pipeline_ready_counts) [[unlikely]] {
        (handle ? pipeline_compile_stats.draws_ready : pipeline_compile_stats.draws_missed)
            .fetch_add(1, std::memory_order_relaxed);
    }
    if (!handle) [[unlikely]] {
        handle = BindWhenCompiled(pipeline, vk::PipelineBindPoint::eGraphics);
    }
    const vk::Buffer args = buffer->Handle();
    const u64 args_offset = base;
    const vk::Buffer counts = count_address != 0 ? count_buffer->Handle() : vk::Buffer{};
    const u64 counts_offset = count_address != 0 ? count_offset : 0;
    const auto crumb = [&] {
        const auto* vs_crumb = pipeline->GetStages()[u32(Shader::SwStage::Vertex)];
        const auto* ps_crumb = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
        return Breadcrumbs::Crumb{
            .kind = Breadcrumbs::Kind::DrawIndirect,
            .hash = {vs_crumb ? vs_crumb->pgm_hash : 0, ps_crumb ? ps_crumb->pgm_hash : 0},
            .program = {vs_crumb ? vs_crumb->ProgramBase() : 0,
                        ps_crumb ? ps_crumb->ProgramBase() : 0},
            .address = indirect.args,
            .count = {max_count, stride, 0},
        };
    };
    const auto query = occlusion ? occlusion->BeginDraw(dc.push_data.scene_size)
                                 : Occlusion::DrawQuery{};
    scheduler.RecordCrumb(crumb, [=](vk::CommandBuffer cmdbuf) {
        if (handle) { // null: bound by the command before (BindWhenCompiled)
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, handle);
        }
        if (query.pool) {
            cmdbuf.beginQuery(query.pool, query.index, query.flags);
        }
        if (is_indexed) {
            if (counts) {
                cmdbuf.drawIndexedIndirectCount(args, args_offset, counts, counts_offset, max_count,
                                                stride);
            } else {
                cmdbuf.drawIndexedIndirect(args, args_offset, max_count, stride);
            }
        } else if (counts) {
            cmdbuf.drawIndirectCount(args, args_offset, counts, counts_offset, max_count, stride);
        } else {
            cmdbuf.drawIndirect(args, args_offset, max_count, stride);
        }
        if (query.pool) {
            cmdbuf.endQuery(query.pool, query.index);
        }
    });
    DebugState.IncDrawCall();

    ResetBindings(false);
    scheduler.KickRecording();
}

void Rasterizer::NoteDispatchReads(const ComputePipeline* pipeline) {
    dispatch_reads = pipeline ? BbEngine::GxDispatchTokens::ReadsOf(pipeline->GetStage(Shader::SwStage::Compute)) : 0xffffu;
}

void Rasterizer::NoteCopyPartner(const ComputePipeline* pipeline) {
    copy_partner = {};
    if (!pipeline) return;
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    for (const auto& desc : info.buffers) {
        if (desc.IsSpecial()) continue;
        const auto sharp = desc.GetSharp(info);
        copy_partner.Add(sharp.base_address, sharp.GetSize(), desc.is_written);
    }
}

void Rasterizer::DispatchDirect() {
    RENDERER_TRACE;
    BbStats::dispatches.fetch_add(1, std::memory_order_relaxed);
    // bbport: like draws, handed to the draw recording thread after the pipeline selection.
    const bool pipelined = UseDrawPipe() && !BbToggle::Disabled(BbToggle::PipelinedDispatch);
    if (!pipelined) {
        DrainDrawPipe();
    }
    const u32 srt_faults = Shader::Info::srt_walk_faults;
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    if (BbEngine::GxDispatchTokens::Comparing()) [[unlikely]] {
        NoteDispatchReads(pipeline);
    }
    if (BbEngine::GxCopyTokens::Comparing()) [[unlikely]] {
        NoteCopyPartner(pipeline);
    }
    if (!pipeline || Shader::Info::srt_walk_faults != srt_faults) {
        return;
    }
    if (pipelined) {
        PostDraw(pipeline, nullptr, false, 0, &CsRegs());
        return;
    }
    DispatchRecord(pipeline);
}

namespace {
BbEngine::GxDispatchBind::Facts g_dispatch_facts;

void CaptureDispatch(const BbEngine::GxDispatchBind::Facts& f, bool looked_up, u32 served_id, u64 served_uid, u32 looked_id,
                     u64 looked_uid) {
    BbEngine::ProofCapture::DispatchEvent e{};
    e.held_uid = f.held_uid;
    e.found_uid = f.found_uid;
    e.served_uid = served_uid;
    e.looked_uid = looked_uid;
    e.served_id = served_id;
    e.looked_id = looked_id;
    e.mode = u8(f.mode);
    e.taken_off = f.taken_off;
    e.compute = f.compute;
    e.memoizable = f.memoizable;
    e.memo_served = f.memo_served;
    e.first = f.first;
    e.registered = f.registered;
    e.looked_up = looked_up;
    BbEngine::ProofCapture::Note(BbEngine::ProofCapture::Kind::Dispatch, BbEngine::ProofCapture::Bytes(e));
}
}

BbEngine::GxDispatchBind::Action Rasterizer::DispatchByObject(const ImageDescCacheEntry& entry, bool memoizable, bool first) {
    namespace D = BbEngine::GxDispatchBind;
    D::Facts f;
    f.mode = BbEngine::ProofBox::Live(dispatch_bind);
    f.taken_off = dispatch_bind_off.load(std::memory_order_relaxed);
    f.compute = true;
    f.memoizable = memoizable;
    f.first = first;
    f.found_uid = entry.found_uid;
    if (memoizable && !first && f.mode != D::Off && !f.taken_off) {
        f.registered = texture_cache.IsRegisteredImage(entry.found_id, entry.found_uid);
        if (f.registered) {
            f.held_uid = BbEngine::GxObjects::HeldAt(texture_cache.GetImage(entry.found_id).info.guest_address).uid;
        }
    }
    const D::Path path = D::Decide(f);
    if (BbEngine::ProofCapture::On()) [[unlikely]] {
        g_dispatch_facts = f;
    }
    ++dispatch_bind_counts.paths[u32(path)];
    const D::Action action = D::ActionOf(path, f.mode, path == D::Path::ByObject ? dispatch_bind_index++ : 0);
    dispatch_bind_counts.served += action == D::Action::Serve;
    BbEngine::Batch::Explain(dispatch_bind_step, D::WhyUnchecked(dispatch_bind_counts));
    return action;
}

void Rasterizer::DispatchBindChecked(VideoCore::ImageId served, u64 served_uid, VideoCore::ImageId found, u64 found_uid,
                                     VAddr address) {
    namespace D = BbEngine::GxDispatchBind;
    const bool same = D::Same(served.index, served_uid, found.index, found_uid);
    ++dispatch_bind_counts.checked;
    if (dispatch_bind_step) {
        BbEngine::Batch::Note(dispatch_bind_step, same);
    }
    if (same) {
        return;
    }
    ++dispatch_bind_counts.differ;
    if (dispatch_bind_off.exchange(true, std::memory_order_relaxed)) {
        return;
    }
    std::printf("Dispatch binds by GX object: first difference at guest %#llx: the GX object's image %u (uid %llu), the lookup "
                "found %u (uid %llu); turned off for this session, to keep it off at the next start set "
                "LANTERN_GX_DISPATCH_BIND=0\n",
                static_cast<unsigned long long>(address), served.index, static_cast<unsigned long long>(served_uid), found.index,
                static_cast<unsigned long long>(found_uid));
    std::fflush(stdout);
}

void Rasterizer::DispatchBindReport() {
    namespace D = BbEngine::GxDispatchBind;
    const u64 frame = BbStats::gpu_frames.load(std::memory_order_relaxed);
    if (frame < dispatch_bind_frame) {
        return;
    }
    dispatch_bind_frame = frame + BbEngine::GxWholeStageB::kReportFrames;
    D::Counts window = dispatch_bind_counts;
    for (u32 p = 0; p < D::kPaths; ++p) {
        window.paths[p] -= dispatch_bind_shown.paths[p];
    }
    window.served -= dispatch_bind_shown.served;
    window.checked -= dispatch_bind_shown.checked;
    window.differ -= dispatch_bind_shown.differ;
    dispatch_bind_shown = dispatch_bind_counts;
    BbEngine::Batch::Explain(dispatch_bind_step, D::WhyUnchecked(dispatch_bind_counts));
    char line[1024];
    const std::size_t used = D::FormatLine(line, sizeof line, int(BbEngine::ProofBox::Live(dispatch_bind)),
                                           dispatch_bind_off.load(std::memory_order_relaxed), window);
    std::printf("%.*s (%u frames)\n", int(used), line, BbEngine::GxWholeStageB::kReportFrames);
}

void Rasterizer::NoteDispatchHeld(BbEngine::DispatchCensus::Row& row, VideoCore::ImageId image_id) {
    const auto& image = texture_cache.GetImage(image_id);
    const u64 held = BbEngine::GxObjects::HeldAt(image.info.guest_address).uid;
    ++row.held[BbEngine::DispatchCensus::HeldOf(held, texture_cache.ImageUid(image_id))];
}

void Rasterizer::DispatchCensusReport() {
    namespace Census = BbEngine::DispatchCensus;
    const bool boxed = !BbStats::enabled;
    if (boxed && dispatch_census_tsc && !BbEngine::ProofBox::Closed()) {
        return;
    }
    const u64 frame = BbStats::gpu_frames.load(std::memory_order_relaxed);
    if (!boxed && frame < dispatch_census_frame) {
        return;
    }
    dispatch_census_frame = frame + BbEngine::GxWholeStageB::kReportFrames;
    const u64 tsc = __rdtsc();
    const auto now = std::chrono::steady_clock::now();
    const double us = std::chrono::duration<double, std::micro>(now - dispatch_census_time).count();
    const double cycles_per_us = dispatch_census_tsc && us > 0.0 ? double(tsc - dispatch_census_tsc) / us : 0.0;
    dispatch_census_tsc = tsc;
    dispatch_census_time = now;
    if (cycles_per_us <= 0.0) {
        dispatch_census->Clear();
        return;
    }
    std::array<Census::Row, Census::kTop> top;
    const std::size_t rows = dispatch_census->Top(top);
    for (std::size_t i = 0; i < rows; ++i) {
        char line[1024];
        const std::size_t used = Census::FormatRow(line, sizeof line, top[i], cycles_per_us);
        if (boxed) {
            std::printf("%.*s (proof window, %.0f s)\n", int(used), line, us / 1e6);
        } else {
            std::printf("%.*s (%u frames)\n", int(used), line, BbEngine::GxWholeStageB::kReportFrames);
        }
    }
    if (const u64 dropped = dispatch_census->Dropped()) {
        std::printf("Dispatch census: %llu dispatches of shaders past the %u the table holds were not counted\n",
                    static_cast<unsigned long long>(dropped), Census::kRows);
    }
    if (boxed) {
        std::printf("Dispatch census: proof window closed, the census stops (BB_FRAME_STATS=1 keeps it on)\n");
        dispatch_census.reset();
        return;
    }
    dispatch_census->Clear();
}

void Rasterizer::DispatchRecord(const ComputePipeline* pipeline) {
    auto& dc = Dc();
    BB_SECTION(DispatchRecord);
    buffer_cache.NewPacket();
    FrameCapture::Poll();
    gbuffer_draw = false;

    scheduler.PopPendingOperations();

    const auto& cs_program = CsRegs();

    const auto& cs = pipeline->GetStage(Shader::SwStage::Compute);
    BbSections::KeyScope dispatch_by_shader{BbSections::dispatch_by_shader, cs.pgm_hash};
    // After the resource binding: its transfers (image uploads, downloads) mark themselves.
    const auto mark = [&] {
        if (auto* profiler = GpuProfiler::Get()) {
            profiler->Mark(cs.pgm_hash ^ 0xD15Aull, [&] {
                return fmt::format("dispatch cs {:016x} ({}x{}x{} groups)", cs.pgm_hash,
                                   cs_program.dim_x, cs_program.dim_y, cs_program.dim_z);
            });
        }
    };
    if (upscaler->Enabled()) {
        EffectsBeforeUpscaler(cs.pgm_hash);
        upscaler->OnDispatch(cs.pgm_hash);
    }
    bool hle;
    {
        BB_SECTION(ShaderHle);
        hle = ExecuteShaderHLE(cs, Regs(), cs_program, *this);
    }
    if (hle) {
        return;
    }

    u64 census_start = 0;
    if (dispatch_census) [[unlikely]] {
        dc.dispatch_row = dispatch_census->At(cs.pgm_hash);
        census_start = __rdtsc();
    }
    const bool bound = BindResources(pipeline);
    if (auto* row = dc.dispatch_row) [[unlikely]] {
        ++row->dispatches;
        row->cycles[BbEngine::DispatchCensus::Bind] += __rdtsc() - census_start;
        dc.dispatch_row = nullptr;
    }
    if (dispatch_census) [[unlikely]] {
        DispatchCensusReport();
    }
    if (dispatch_bind != BbEngine::GxDispatchBind::Off) [[unlikely]] {
        DispatchBindReport();
    }
    if (!bound) {
        return;
    }

    if (dc.needs_barrier) {
        runtime.FlushBarriers();
    }

    scheduler.EndRendering();
    mark();
    pipeline->BindResources(dc.set_writes, dc.push_data, {dc.image_infos.data(), dc.image_infos.size()},
                            {dc.buffer_infos.data(), dc.buffer_infos.size()});

    // bbport: dispatches are never left out; a compute pipeline still compiling is bound late.
    vk::Pipeline handle = pipeline->HandleIfReady();
    if (!handle) [[unlikely]] {
        handle = BindWhenCompiled(pipeline, vk::PipelineBindPoint::eCompute);
    }
    const u32 dim_x = cs_program.dim_x, dim_y = cs_program.dim_y, dim_z = cs_program.dim_z;
    if (FrameCapture::Active()) {
        FrameCapture::Dispatch(cs.pgm_hash, dim_x, dim_y, dim_z);
    }
    const auto crumb = [&] {
        return Breadcrumbs::Crumb{
            .kind = Breadcrumbs::Kind::Dispatch,
            .hash = {cs.pgm_hash, 0},
            .program = {cs.ProgramBase(), 0},
            .count = {dim_x, dim_y, dim_z},
        };
    };
    scheduler.RecordCrumb(crumb, [=](vk::CommandBuffer cmdbuf) {
        if (handle) { // null: bound by the command before (BindWhenCompiled)
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, handle);
        }
        cmdbuf.dispatch(dim_x, dim_y, dim_z);
    });
    DebugState.IncDispatch();

    ResetBindings(true);
    scheduler.KickRecording();
}

void Rasterizer::DispatchIndirect(VAddr address, u32 offset, u32 size) {
    RENDERER_TRACE;
    // bbport: handed to the recording thread like direct dispatches.
    const bool pipelined = UseDrawPipe() && !BbToggle::Disabled(BbToggle::PipelinedIndirectDraws);
    if (!pipelined) {
        DrainDrawPipe();
    }
    const u32 srt_faults = Shader::Info::srt_walk_faults;
    const ComputePipeline* pipeline = pipeline_cache.GetComputePipeline();
    if (BbEngine::GxDispatchTokens::Comparing()) [[unlikely]] {
        NoteDispatchReads(pipeline);
    }
    if (BbEngine::GxCopyTokens::Comparing()) [[unlikely]] {
        NoteCopyPartner(pipeline);
    }
    if (!pipeline || Shader::Info::srt_walk_faults != srt_faults) {
        return;
    }
    if (pipelined) {
        const IndirectDraw indirect = {address + offset, 0, size, 1};
        PostDraw(pipeline, nullptr, false, 0, &CsRegs(), &indirect);
        return;
    }
    DispatchIndirectRecord(pipeline, address + offset, size);
}

std::pair<vk::Buffer, u64> Rasterizer::ClampDispatchArgs(const VideoCore::Buffer* buffer, u64 offset) {
    struct ClampPipeline {
        vk::UniqueDescriptorSetLayout set_layout;
        vk::UniquePipelineLayout layout;
        vk::UniquePipeline pipeline;
        std::array<u32, 3> limit{};
    };
    static ClampPipeline pipe = [&] {
        const auto device = instance.GetDevice();
        ClampPipeline p;
        std::array<vk::DescriptorSetLayoutBinding, 2> bindings{};
        for (u32 i = 0; i < bindings.size(); ++i) {
            bindings[i] = {.binding = i,
                           .descriptorType = vk::DescriptorType::eStorageBuffer,
                           .descriptorCount = 1,
                           .stageFlags = vk::ShaderStageFlagBits::eCompute};
        }
        p.set_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute,
                                          .offset = 0,
                                          .size = 4 * sizeof(u32)};
        p.layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*p.set_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &range,
        }));
        const auto module = CompileSPV(INDIRECT_CLAMP_COMP, device);
        p.pipeline = Check(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = module,
                              .pName = "main"},
                    .layout = *p.layout,
                }));
        device.destroyShaderModule(module);
        const auto& counts = instance.GetPhysicalDevice().getProperties().limits.maxComputeWorkGroupCount;
        constexpr u32 kLargestRealCount = 65535;
        p.limit = {std::min(counts[0], kLargestRealCount), std::min(counts[1], kLargestRealCount),
                   std::min(counts[2], kLargestRealCount)};
        std::printf("GPU: an indirect dispatch whose group counts are over %u x %u x %u runs no groups "
                    "(BB_INDIRECT_CLAMP=0: as the game wrote them)\n",
                    p.limit[0], p.limit[1], p.limit[2]);
        return p;
    }();
    // The source range from an aligned offset; the counts are 3 dwords from `first` in it.
    const u64 align = instance.StorageMinAlignment();
    const u64 src_offset = Common::AlignDown(offset, align);
    const u64 src_size = offset - src_offset + 3 * sizeof(u32);
    auto& stream = buffer_cache.GetStreamBuffer();
    const auto slot = stream.Reserve(4 * sizeof(u32), align);
    if (!slot || (offset & 3) != 0) {
        return {buffer->Handle(), offset};
    }
    const std::array<u32, 4> push{pipe.limit[0], pipe.limit[1], pipe.limit[2],
                                  static_cast<u32>((offset - src_offset) / sizeof(u32))};
    scheduler.RecordCrumb({.name = "indirect clamp"}, [src = buffer->Handle(), dst = stream.Handle(),
                                                       src_offset, src_size, dst_offset = *slot,
                                                       push](vk::CommandBuffer cmdbuf) {
        const std::array<vk::DescriptorBufferInfo, 2> infos{{
            {src, src_offset, src_size},
            {dst, dst_offset, 4 * sizeof(u32)},
        }};
        std::array<vk::WriteDescriptorSet, 2> writes{};
        for (u32 i = 0; i < writes.size(); ++i) {
            writes[i] = {.dstBinding = i,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eStorageBuffer,
                         .pBufferInfo = &infos[i]};
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *pipe.pipeline);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *pipe.layout, 0, writes);
        cmdbuf.pushConstants(*pipe.layout, vk::ShaderStageFlagBits::eCompute, 0,
                             static_cast<u32>(sizeof(push)), push.data());
        cmdbuf.dispatch(1, 1, 1);
        const vk::MemoryBarrier2 clamped{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eDrawIndirect,
            .dstAccessMask = vk::AccessFlagBits2::eIndirectCommandRead,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &clamped});
    });
    runtime.AccessBuffer(buffer, offset, 3 * sizeof(u32), vk::PipelineStageFlagBits2::eComputeShader,
                         vk::AccessFlagBits2::eShaderRead);
    return {stream.Handle(), *slot};
}

void Rasterizer::DispatchIndirectRecord(const ComputePipeline* pipeline, VAddr address,
                                        u32 size) {
    auto& dc = Dc();
    buffer_cache.NewPacket();
    scheduler.PopPendingOperations();
    const u32 offset = 0;

    if (!BindResources(pipeline)) {
        return;
    }

    const auto [buffer, base] = buffer_cache.ObtainBuffer(address + offset, size, false);
    dc.needs_barrier |= runtime.IsBufferAccessed(buffer, base, size);
    const auto step_crumb = [this](const char* name) {
        if (Breadcrumbs::Enabled()) {
            scheduler.RecordCrumb({.name = name}, [](vk::CommandBuffer) {});
        }
    };
    step_crumb("indirect dispatch: its uploads and copies");

    if (dc.needs_barrier) {
        runtime.FlushBarriers();
    }
    step_crumb("indirect dispatch: its barrier");

    scheduler.EndRendering();
    // bbport: the counts clamped before the game's pipeline and descriptors are bound (the clamp
    // binds its own); the crash report keeps reading the game's counts (CopyArgs).
    static const bool clamp = [] {
        const char* env = std::getenv("BB_INDIRECT_CLAMP");
        return !(env && env[0] == '0');
    }();
    const std::pair<vk::Buffer, u64> dispatch =
        clamp ? ClampDispatchArgs(buffer, base) : std::pair<vk::Buffer, u64>{buffer->Handle(), base};
    const vk::Buffer dispatch_args = dispatch.first;
    const u64 dispatch_offset = dispatch.second;
    pipeline->BindResources(dc.set_writes, dc.push_data, {dc.image_infos.data(), dc.image_infos.size()},
                            {dc.buffer_infos.data(), dc.buffer_infos.size()});

    vk::Pipeline handle = pipeline->HandleIfReady();
    if (!handle) [[unlikely]] {
        handle = BindWhenCompiled(pipeline, vk::PipelineBindPoint::eCompute);
    }
    const vk::Buffer args = buffer->Handle();
    const u64 args_offset = base;
    const u32 args_slot = Breadcrumbs::Enabled() ? Breadcrumbs::ArgsSlot() : ~0u;
    const auto crumb = [&] {
        const auto& cs_crumb = pipeline->GetStage(Shader::SwStage::Compute);
        return Breadcrumbs::Crumb{
            .kind = Breadcrumbs::Kind::DispatchIndirect,
            .hash = {cs_crumb.pgm_hash, 0},
            .program = {cs_crumb.ProgramBase(), 0},
            .address = address,
            .count = {buffer_cache.IsInPlace(address, size) ? 1u : 0u, 0, 0},
            .args_slot = args_slot,
        };
    };
    scheduler.RecordCrumb(crumb, [=](vk::CommandBuffer cmdbuf) {
        if (args_slot != ~0u) {
            Breadcrumbs::CopyArgs(cmdbuf, args, args_offset, args_slot);
        }
        if (handle) { // null: bound by the command before (BindWhenCompiled)
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, handle);
        }
        cmdbuf.dispatchIndirect(dispatch_args, dispatch_offset);
    });
    DebugState.IncDispatch();

    ResetBindings(true);
    scheduler.KickRecording();
}

bool Rasterizer::SkipUncompiledDraw(const GraphicsPipeline* pipeline) {
    const u64 budget = SkipUncompiledBudgetNs();
    if (budget == 0) {
        return false;
    }
    // Scene geometry only (the draws the upscaler jitters): drawn with the scene depth, which
    // every frame draws again from a clear, and not a full-screen pass. The depth must also have
    // been the scene's the frame before: a G-buffer pass of its own (a reflection, drawn now and
    // then and kept) is not left out. Shadow maps, half-resolution effects, post-processing and
    // UI wait: what they draw may be kept over frames or read as a whole. A draw the game
    // measures (occlusion query) waits as well.
    const auto& regs = Regs();
    if (!db_desc.first || db_desc.first != camera_motion->Depth() ||
        db_desc.first != previous_scene_depth ||
        (regs.num_indices <= 6 && regs.num_instances.NumInstances() <= 1) ||
        (occlusion && occlusion->Measuring()) || FrameCapture::Active()) {
        return false;
    }
    const bool first = pipeline->first_skip_ns == 0;
    const u64 now = u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count());
    if (!WithinSkipBudget(pipeline->first_skip_ns, now, budget)) {
        return false;
    }
    pipeline_compile_stats.skipped_draws.fetch_add(1, std::memory_order_relaxed);
    if (first) {
        pipeline_compile_stats.skipped_pipelines.fetch_add(1, std::memory_order_relaxed);
    }
    return true;
}

vk::Pipeline Rasterizer::BindWhenCompiled(const Pipeline* pipeline,
                                          vk::PipelineBindPoint bind_point) {
    if (!LatePipelineBindEnabled() || !scheduler.IsRecordingDeferred()) {
        return pipeline->Handle(); // waits here (and compiles it here when still queued)
    }
    // The recording thread that runs this waits for the compile (or compiles it, when still
    // queued): the draws after it are recorded meanwhile, and drains of the GPU command thread
    // (write faults, readbacks for guest threads) do not wait for the compile.
    pipeline_compile_stats.late_binds.fetch_add(1, std::memory_order_relaxed);
    scheduler.Record([pipeline, bind_point](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindPipeline(bind_point, pipeline->Handle());
    });
    return {};
}

bool Rasterizer::OcclusionDump(VAddr va, u32 pipes) {
    if (!occlusion || (va & 7) != 0) {
        return false;
    }
    // In order with the draws: the dump closes the interval of draws recorded before it.
    const auto task = occlusion->MakeDump(va, pipes);
    RunInOrder(
        [](Rasterizer& self, const u8* data) {
            Occlusion::DumpTask dump;
            std::memcpy(&dump, data, sizeof(dump));
            self.occlusion->Dump(dump);
        },
        &task, sizeof(task), BbToggle::PipelinedTasks, false, "OcclusionDump");
    return true;
}

bool Rasterizer::OcclusionPredication(const u32* body) {
    if (!occlusion) {
        return false;
    }
    // [0] start address lo (16-byte aligned), [1] address hi[7:0] | PRED_BOOL[8] (1: draw if
    // visible) | HINT[12] | PRED_OP[18:16] (0 clear, 1 ZPASS, 2 primitive count) | CONTINUE[31].
    // The game: Gnm's setZPassPredicationEnable(block, hint 0, draw if visible) and Disable.
    const Occlusion::PredicationTask task{
        .block = (VAddr(body[1] & 0xff) << 32) | (body[0] & ~0xfu),
        .op = (body[1] >> 16) & 7,
        .draw_if_visible = u8((body[1] >> 8) & 1),
        .cont = u8(body[1] >> 31),
    };
    static u32 logged = 0;
    if (logged < 4) {
        ++logged;
        std::printf("Occlusion: SET_PREDICATION block %#llx op %u draw-if-visible %u hint %u "
                    "continue %u\n",
                    static_cast<unsigned long long>(task.block), task.op, task.draw_if_visible,
                    (body[1] >> 12) & 1, task.cont);
    }
    occlusion->predication_open = task.op != 0;
    RunInOrder(
        [](Rasterizer& self, const u8* data) {
            Occlusion::PredicationTask set;
            std::memcpy(&set, data, sizeof(set));
            self.occlusion->SetPredication(set);
        },
        &task, sizeof(task), BbToggle::PipelinedTasks, false, "SetPredication");
    return true;
}

bool Rasterizer::OcclusionUnsubmitted() const {
    return occlusion && occlusion->HasUnsubmittedDumps(scheduler.CurrentTick());
}

void Rasterizer::OcclusionSubmissionStart() {
    ConstantsSubmissionStart();
    if (!occlusion || !occlusion->predication_open) {
        return;
    }
    // The predicate bit is per packet in the command buffer that set it: a region does not
    // carry over into the next submission.
    const u32 clear[2] = {0, 0};
    OcclusionPredication(clear);
}

u64 Rasterizer::Flush() {
    BB_SECTION(Flush);
    DrainDrawPipe();
    PublishSignals(); // the recording thread's (it is idle here, or this is it)
    last_flush_ns.store(std::chrono::steady_clock::now().time_since_epoch().count(),
                        std::memory_order_relaxed);
    const u64 current_tick = scheduler.CurrentTick();
    SubmitInfo info{};
    scheduler.Flush(info);
    BbTimeline::Note(BbTimeline::VulkanSubmit, current_tick, DrawPipe::OnStageB() ? 1 : 0);
    return current_tick;
}

void Rasterizer::Finish() {
    DrainDrawPipe();
    PublishSignals();
    scheduler.Finish();
}

void Rasterizer::OnSubmit() {
    DrainDrawPipe();
    if (fault_process_pending) {
        fault_process_pending = false;
        buffer_cache.ProcessFaultBuffer();
    }
    texture_cache.ProcessDownloadImages();
    texture_cache.UpdateKeyPrompts();
    texture_cache.RunGarbageCollector();
    runtime.TickFrame();
}

const PreparedStage* Rasterizer::FindPreparedStage(const Shader::Info& stage) const {
    auto& dc = Dc();
    // Sharps a draw-preparation worker read from the same flattened user data.
    if (!dc.bind_prepared || BbToggle::Disabled(BbToggle::PreparedResources)) {
        return nullptr;
    }
    return FindPreparedStage(dc.bind_prepared, stage);
}

const PreparedStage* Rasterizer::FindPreparedStage(const PreparedDraw* prepared,
                                                   const Shader::Info& stage) {
    if (!prepared) {
        return nullptr;
    }
    for (u32 i = 0; i < prepared->num_stages; ++i) {
        const auto& candidate = prepared->stages[i];
        if (&candidate.program->info == &stage &&
            candidate.num_images == stage.images.size() &&
            candidate.num_samplers == stage.samplers.size() &&
            candidate.num_buffers == stage.buffers.size()) {
            return &candidate;
        }
    }
    return nullptr;
}

bool Rasterizer::BindHelperWanted() {
    // A spinning helper pays off only with cores to spare (the recording thread spins too).
    const char* env = std::getenv("BB_TEXTURE_HELPER");
    if (env && env[0]) {
        return env[0] == '1';
    }
    // Measured neutral on 16 threads (docs/parallel_gpu.md): opt-in.
    return false;
}

bool Rasterizer::HelperEligible(const Pipeline* pipeline) const {
    if (pipeline->IsCompute() || !bind_helper.Available() || FrameCapture::Active() ||
        BbToggle::Disabled(BbToggle::TextureBindHelper) ||
        BbToggle::Disabled(BbToggle::TextureBindingMemo) ||
        BbToggle::Disabled(BbToggle::UpdateImageFastPath)) {
        return false;
    }
    for (const auto* stage : pipeline->GetStages()) {
        if (!stage) {
            continue;
        }
        // Mip arrays make the descriptor layout depend on the T#s.
        for (const auto& image : stage->images) {
            if (image.mip_fallback_mode != Shader::MipStorageFallbackMode::None) {
                return false;
            }
        }
        // Storage writes invalidate cached images from the buffer side.
        for (const auto& buffer : stage->buffers) {
            if (!buffer.IsSpecial() && buffer.is_written) {
                return false;
            }
        }
    }
    return true;
}

bool Rasterizer::TexturesBindableOnHelper(const Shader::Info& stage,
                                          const PreparedStage* prepared) {
    const u64 generation = texture_cache.RegistryGeneration();
    for (u32 image_index = 0; image_index < stage.images.size(); ++image_index) {
        const auto& image_desc = stage.images[image_index];
        if (image_desc.is_written) {
            return false;
        }
        const auto tsharp =
            prepared ? prepared->image_sharps[image_index] : image_desc.GetSharp(stage);
        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        if (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid ||
            !memory->IsValidGpuMapping(tsharp.Address(), 0) ||
            !IsKnownFormat(data_fmt, num_fmt)) {
            continue; // null descriptor
        }
        auto& entry =
            prepared ? CachedImageDescEntry(tsharp, image_desc, prepared->image_hashes[image_index])
                     : CachedImageDescEntry(tsharp, image_desc);
        if (!LookupMemoized(entry, generation)) {
            return false;
        }
        VideoCore::ImageId image_id = entry.found_id;
        auto* image = &texture_cache.GetImage(image_id);
        if (const auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
            image_id = depth_image_id;
            image = &texture_cache.GetImage(image_id);
        }
        if (image->binding.needs_rebind || !texture_cache.IsUpToDate(image_id) ||
            scene_targets->Tracks(image->image_uid) ||
            (upscaler->Enabled() && upscaler->RedirectsSampled(image_id))) {
            return false;
        }
    }
    return true;
}

void Rasterizer::RunTextureTask(void* context) {
    auto& self = *static_cast<Rasterizer*>(context);
    auto& task = self.texture_task;
    for (u32 i = 0; i < task.count; ++i) {
        auto& stage = task.stages[i];
        if (!self.TexturesBindableOnHelper(*stage.info, stage.prepared)) {
            return;
        }
        auto binding = stage.binding;
        u32 write_index = stage.write_index;
        self.BindTextures(*stage.info, stage.prepared, binding, write_index, task.barrier, true);
        task.completed = i + 1;
    }
}

void Rasterizer::JoinBindHelper(void* context) {
    if (!BindHelper::OnHelper()) {
        static_cast<Rasterizer*>(context)->bind_helper.Join();
    }
}

bool Rasterizer::BindResources(const Pipeline* pipeline) {
    auto& dc = Dc();
    BB_SECTION(BindResources);
    if (IsComputeImageCopy(pipeline) || IsComputeMetaClear(pipeline) ||
        IsComputeImageClear(pipeline)) {
        return false;
    }

    dc.set_write_index = 0;
    dc.set_writes.clear();
    dc.buffer_infos.clear();
    dc.image_infos.clear();
    // bbport: G-buffer passes sample material textures for a scene rendered below the output
    // size; the temporal upscaler restores the detail of the output's mip level (FSR guide:
    // log2(render / output)). Shadows, post-processing and UI keep the guest's bias.
    dc.sampler_lod_bias = 0.0f;
    dc.pipeline_is_compute = pipeline->IsCompute();
    dc.ui_movie_draw = !pipeline->IsCompute() &&
                    (ui_pass.active ||
                     UiComposition::MovieShader(static_cast<const GraphicsPipeline*>(pipeline)
                                                    ->GetStage(Shader::SwStage::Vertex)
                                                    .pgm_hash));
    if (dc.ui_movie_draw) {
        const auto* fields = DrawFields(BbEngine::GxDrawState::Reader::BindResources);
        const auto& blend = fields ? fields->blend_control[0] : Regs().blend_control[0];
        // Weighted by the texel's alpha, a transparent gap adds nothing.
        dc.ui_additive = blend.enable &&
                      blend.color_dst_factor == AmdGpu::BlendControl::BlendFactor::One &&
                      blend.color_src_factor != AmdGpu::BlendControl::BlendFactor::SrcAlpha;
    }
    if (!pipeline->IsCompute() && !BbToggle::Disabled(BbToggle::SceneMipBias) &&
        std::popcount(static_cast<const GraphicsPipeline*>(pipeline)->GetGraphicsKey().mrt_mask &
                      0xff) >= 5) {
        dc.sampler_lod_bias = upscaler->SceneMipBias();
        if (presolve_mode != BbEngine::Presolve::Off) {
            presolve_scene_bias.store(std::bit_cast<u32>(dc.sampler_lod_bias), std::memory_order_relaxed);
        }
        static float reported = 0.0f;
        if (dc.sampler_lod_bias != reported) {
            reported = dc.sampler_lod_bias;
            std::printf("Upscaler: scene texture LOD bias %.2f\n", dc.sampler_lod_bias);
        }
    }

    bool uses_dma = false;
    if (stageb_counts) {
        namespace Counts = BbEngine::StageBCounts;
        if (!dc.const_share) {
            dc.const_share = std::make_unique<Counts::ShareTable>();
        }
        Counts::NewDrawIn(*dc.const_share, scheduler.CurrentTick());
        Counts::MaybePublish(*dc.const_share, Counts::g_totals.share_b);
    }

    const bool stats = Lantern::Switches::Get().frame_stats;
    if (stats && ((helper_full + helper_partial + helper_serial) & 1023) == 0) {
        static auto window = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - window >= std::chrono::seconds(5)) {
            window = now;
            const double forks = std::max<double>(1, helper_full + helper_partial);
            std::printf("Texture helper: %llu binds in parallel, %llu partly, %llu serial; "
                        "per fork %.0f cycles helper task, %.0f cycles GPU thread wait\n",
                        static_cast<unsigned long long>(helper_full),
                        static_cast<unsigned long long>(helper_partial),
                        static_cast<unsigned long long>(helper_serial),
                        bind_helper.task_cycles.exchange(0) / forks,
                        bind_helper.wait_cycles / forks);
            bind_helper.wait_cycles = 0;
            helper_full = helper_partial = helper_serial = 0;
        }
    }

    // Bind resource buffers and textures.
    Shader::Backend::Bindings binding{};
    dc.push_data = MakeUserData(Regs());
    if (!HelperEligible(pipeline)) {
        ++helper_serial;
        for (const auto* stage : pipeline->GetStages()) {
            if (!stage) {
                continue;
            }
            dc.set_writes.resize(dc.set_writes.size() + stage->buffers.size() + stage->images.size() +
                              stage->samplers.size());
            stage->PushUd(binding, dc.push_data);
            const PreparedStage* prepared = FindPreparedStage(*stage);
            BindBuffers(*stage, prepared, binding, dc.push_data, dc.set_write_index);
            BindTextures(*stage, prepared, binding, dc.set_write_index, dc.needs_barrier);
            uses_dma |= stage->uses_dma;
        }
    } else {
        // bbport: textures on the helper, buffers here. Without mip arrays every stage's
        // descriptors are [buffers][images][samplers], one each, so both sides know their
        // binding numbers and descriptor write slots up front.
        struct BufferStage {
            const Shader::Info* info;
            const PreparedStage* prepared;
            Shader::Backend::Bindings binding;
            u32 write_index;
        };
        std::array<BufferStage, Shader::MaxStageTypes> buffer_stages;
        auto& task = texture_task;
        task.count = 0;
        task.completed = 0;
        task.barrier = false;
        for (const auto* stage : pipeline->GetStages()) {
            if (!stage) {
                continue;
            }
            const u32 num_buffers = static_cast<u32>(stage->buffers.size());
            const u32 num_descriptors =
                num_buffers + static_cast<u32>(stage->images.size() + stage->samplers.size());
            dc.set_writes.resize(dc.set_writes.size() + num_descriptors);
            stage->PushUd(binding, dc.push_data);
            const PreparedStage* prepared = FindPreparedStage(*stage);
            buffer_stages[task.count] = {stage, prepared, binding, dc.set_write_index};
            auto texture_binding = binding;
            texture_binding.buffer += num_buffers;
            texture_binding.unified += num_buffers;
            task.stages[task.count] = {stage, prepared, texture_binding,
                                       dc.set_write_index + num_buffers};
            ++task.count;
            binding.buffer += num_buffers;
            binding.unified += num_descriptors;
            dc.set_write_index += num_descriptors;
            uses_dma |= stage->uses_dma;
        }
        bind_helper.Fork(&RunTextureTask, this);
        for (u32 i = 0; i < task.count; ++i) {
            auto& stage = buffer_stages[i];
            BindBuffers(*stage.info, stage.prepared, stage.binding, dc.push_data, stage.write_index);
        }
        if (dc.draw_inputs.pending && !BbToggle::Disabled(BbToggle::EarlyDrawInputs)) {
            if (!stageb_counts) {
                ResolveVertexBuffers(dc.draw_inputs.pipeline, dc.draw_inputs.prepared);
                if (dc.draw_inputs.is_indexed) {
                    ResolveIndexBuffer(dc.draw_inputs.index_offset);
                }
            } else {
                namespace Counts = BbEngine::StageBCounts;
                const u64 start = __rdtsc();
                ResolveVertexBuffers(dc.draw_inputs.pipeline, dc.draw_inputs.prepared);
                const u64 vertex = __rdtsc();
                dc.bind_sample.cycles[Counts::BindVertex] += vertex - start;
                if (dc.draw_inputs.is_indexed) {
                    ResolveIndexBuffer(dc.draw_inputs.index_offset);
                    dc.bind_sample.cycles[Counts::BindIndex] += __rdtsc() - vertex;
                }
            }
            dc.draw_inputs.resolved = true;
        }
        bind_helper.Join();
        dc.needs_barrier |= task.barrier;
        ++(task.completed == task.count ? helper_full
                                        : task.completed ? helper_partial : helper_serial);
        // Stages the helper left (an image needing work that records commands).
        for (u32 i = task.completed; i < task.count; ++i) {
            auto& stage = task.stages[i];
            u32 write_index = stage.write_index;
            BindTextures(*stage.info, stage.prepared, stage.binding, write_index, dc.needs_barrier);
        }
    }

    if (uses_dma) {
        buffer_cache.SynchronizeDmaBuffers();
        fault_process_pending = true;
    }

    return true;
}

void Rasterizer::BindVertexBuffers(const GraphicsPipeline* pipeline, const PreparedDraw* prepared) {
    ResolveVertexBuffers(pipeline, prepared);
    EmitVertexBuffers();
}

void Rasterizer::EmitVertexBuffers() {
    auto& dc = Dc();
    BB_SECTION(EmitVertexBuffers);
    // bbport: only the used entries go into the recording chunk (the static vectors hold 32 of
    // each: ~3 KiB copied per draw).
    auto& v = dc.vertex_binds;
    const bool dynamic_input = instance.IsVertexInputDynamicState();
    const u32 num_buffers = v.num_buffers;
    scheduler.ReserveRecordData(
        v.bindings.size() * sizeof(v.bindings[0]) + v.attributes.size() * sizeof(v.attributes[0]) +
        num_buffers * (sizeof(vk::Buffer) + 3 * sizeof(vk::DeviceSize)) + 128);
    if (dynamic_input) {
        scheduler.Record([bindings = scheduler.RecordData(std::span<const vk::VertexInputBindingDescription2EXT>{v.bindings.data(), v.bindings.size()}),
                          attributes = scheduler.RecordData(std::span<const vk::VertexInputAttributeDescription2EXT>{
                              v.attributes.data(), v.attributes.size()})](
                             vk::CommandBuffer cmdbuf) {
            cmdbuf.setVertexInputEXT(bindings, attributes);
        });
    }
    if (num_buffers == 0) {
        return;
    }
    const auto buffers = scheduler.RecordData(std::span<const vk::Buffer>{v.host_buffers.data(), num_buffers});
    const auto offsets = scheduler.RecordData(std::span<const vk::DeviceSize>{v.host_offsets.data(), num_buffers});
    if (dynamic_input) {
        scheduler.Record([num_buffers, buffers, offsets](vk::CommandBuffer cmdbuf) {
            cmdbuf.bindVertexBuffers(0, num_buffers, buffers.data(), offsets.data());
        });
        return;
    }
    const auto sizes = scheduler.RecordData(std::span<const vk::DeviceSize>{v.host_sizes.data(), num_buffers});
    const auto strides = scheduler.RecordData(std::span<const vk::DeviceSize>{v.host_strides.data(), num_buffers});
    scheduler.Record([num_buffers, buffers, offsets, sizes, strides](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindVertexBuffers2(0, num_buffers, buffers.data(), offsets.data(), sizes.data(),
                                  strides.data());
    });
}

namespace {
BbEngine::VertexCensus::Memo& CensusMemo() {
    thread_local std::unique_ptr<BbEngine::VertexCensus::Memo> memo;
    if (!memo) {
        memo = std::make_unique<BbEngine::VertexCensus::Memo>();
    }
    return *memo;
}

BbEngine::VertexCensus::Ring CensusRing() {
    BbEngine::VertexCensus::Ring ring;
    BbEngine::GxObjects::UploadArena(&ring.base, &ring.bytes);
    return ring;
}

BbEngine::VertexCensus::Path CensusPath(VideoCore::BufferCache& cache, const VideoCore::Buffer* buffer) {
    if (cache.Persistent(buffer)) {
        return BbEngine::VertexCensus::Arena;
    }
    return buffer == &cache.GetStreamBuffer() ? BbEngine::VertexCensus::StreamCopy
                                              : BbEngine::VertexCensus::OtherPath;
}

template <typename Buffers, typename BufferOf>
void CountVertexData(const Buffers& guest_buffers, BufferOf&& buffer_of, u64 layout) {
    namespace Census = BbEngine::VertexCensus;
    auto& memo = CensusMemo();
    const Census::Ring ring = CensusRing();
    Census::Draw draw(memo);
    for (std::size_t i = 0; i < guest_buffers.size(); ++i) {
        const auto& buffer = guest_buffers[i];
        if (buffer.base_address == 0 || buffer.GetSize() == 0) {
            continue;
        }
        const u64 size = buffer.GetSize();
        u32 record = Census::kRecordNone;
        const Census::Class kind = Census::Classify(Census::g_buffers, memo, ring, buffer.base_address, size, &record);
        Census::Record(memo, Census::StreamRecords, record, size);
        const Census::Path path = buffer_of(i);
        draw.Stream(kind, path, ring.Holds(buffer.base_address, size));
        draw.Sorted(Census::Sort(Census::g_registry, memo, kind, buffer.base_address, size, path, layout));
    }
    draw.Finish();
    Census::Flush(memo);
}

BbEngine::VertexCensus::Gate OwnBuffersGate(BbEngine::Batch::Mode mode, const VideoCore::BufferCache& cache) {
    namespace Census = BbEngine::VertexCensus;
    using Memo = VideoCore::BufferCache::MemoGate;
    if (mode == BbEngine::Batch::Off) {
        return Census::GateModeOff;
    }
    if (!BbEngine::GxObjects::SealingOn()) {
        return Census::GateRegistryOff;
    }
    if (FrameCapture::Active()) {
        return Census::GateCapture;
    }
    switch (cache.MemoRefusal()) {
    case Memo::Open:
        return Census::GateTried;
    case Memo::Shadows:
        return Census::GateShadows;
    case Memo::ChunkBuffers:
        return Census::GateChunkBuffers;
    case Memo::BufferStats:
        return Census::GateBufferStats;
    case Memo::HleObtain:
        return Census::GateHleObtain;
    }
    return Census::GateTried;
}
} // namespace

void Rasterizer::ResolveVertexBuffers(const GraphicsPipeline* pipeline,
                                      const PreparedDraw* prepared) {
    BB_SECTION(ResolveVertexBuffers);
    if (whole_b.draw_carried) [[unlikely]] {
        WholeVertexBinds(pipeline, prepared);
    } else {
        ResolveVertexBuffersRegister(pipeline, prepared);
    }
}

void Rasterizer::ResolveVertexBuffersRegister(const GraphicsPipeline* pipeline,
                                              const PreparedDraw* prepared) {
    static const bool census = BbEngine::VertexCensus::On();
    auto& dc = Dc();
    BbEngine::GxWholeBinds::BeginResolve(whole_v.chain);
    const auto& regs = Regs();
    auto& v = dc.vertex_binds;
    v.num_buffers = 0;
    v.host_buffers.clear();
    v.host_offsets.clear();
    v.host_sizes.clear();
    v.host_strides.clear();
    auto& attributes = v.attributes;
    auto& bindings = v.bindings;
    attributes.clear();
    bindings.clear();
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors;
    VertexInputs<AmdGpu::Buffer> guest_buffers;
    // Inputs a draw-preparation worker read from the same registers and (verified) user data.
    const auto& fetch = pipeline->GetFetchShader();
    const PreparedVertexInputs* ready =
        prepared && prepared->vertex.valid && instance.IsVertexInputDynamicState() && fetch &&
                fetch->attributes.size() == prepared->vertex.count && !FrameCapture::Active() &&
                !BbToggle::Disabled(BbToggle::PreparedResources)
            ? &prepared->vertex
            : nullptr;
    // bbport: the V#s this draw's packet carries are the truth. If the worker's copy differs
    // (the game rewrote the table after the worker read it), its addresses or strides are stale
    // and vertex fetch reads the wrong data ("vertex explosion"): read them here instead.
    if (ready && dc.packet_vsharps.size() == ready->count &&
        std::memcmp(ready->buffers, dc.packet_vsharps.data(),
                    ready->count * sizeof(AmdGpu::Buffer)) != 0) {
        ready = nullptr;
    }
    if (ready) {
        attributes.assign(ready->attributes, ready->attributes + ready->count);
        bindings.assign(ready->bindings, ready->bindings + ready->count);
        guest_buffers.assign(ready->buffers, ready->buffers + ready->count);
        if (BbCeStats::Enabled() && dc.packet_vsharps.size() == ready->count) {
            static u64 compared = 0, differed = 0;
            ++compared;
            differed += std::memcmp(ready->buffers, dc.packet_vsharps.data(),
                                    ready->count * sizeof(AmdGpu::Buffer)) != 0;
            if ((compared & 0xFFFF) == 0) {
                std::printf("CE stats: prepared V#s differed from the packet's in %llu of %llu "
                            "draws\n",
                            (unsigned long long)differed, (unsigned long long)compared);
            }
        }
    } else {
        pipeline->GetVertexInputs(attributes, bindings, divisors, guest_buffers,
                                  regs.vgt_instance_step_rate_0, regs.vgt_instance_step_rate_1,
                                  dc.packet_vsharps);
        if (BbCeStats::Enabled() && !dc.packet_vsharps.empty()) {
            // What reading the V# tables here would have given instead (the old path).
            static u64 compared = 0, differed = 0;
            const auto& fetch = pipeline->GetFetchShader();
            const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
            for (u32 i = 0; fetch && i < fetch->attributes.size() && i < dc.packet_vsharps.size(); ++i) {
                ++compared;
                const auto now = fetch->attributes[i].GetSharp(vs);
                differed += std::memcmp(&now, &dc.packet_vsharps[i], sizeof(now)) != 0;
            }
            if ((compared & 0xFFFF) == 0) {
                std::printf("CE stats: V#s read on the recording thread differed from the "
                            "packet's in %llu of %llu\n",
                            (unsigned long long)differed, (unsigned long long)compared);
            }
        }
    }

    if (bindings.empty()) {
        // If there are no bindings, there is nothing further to do.
        if (census) {
            auto& memo = CensusMemo();
            BbEngine::VertexCensus::Draw(memo).Finish();
            BbEngine::VertexCensus::Flush(memo);
        }
        return;
    }
    if ((dc.motion_draw || dc.capture_draw) && !guest_buffers.empty()) {
        // Include every stream: identical position buffers can be paired with different
        // skinning/instance data. Index topology and base offsets are matched separately.
        dc.motion_geometry = ready ? ready->buffers_hash
                                : XXH3_64bits(guest_buffers.data(),
                                              guest_buffers.size() * sizeof(AmdGpu::Buffer));
    }
    // Object motion research: vertex streams of G-buffer draws.
    if (FrameCapture::Active() && gbuffer_draw) {
        for (const auto& vb : guest_buffers) {
            char note[128];
            std::snprintf(note, sizeof(note), "\n  gb vb at %#llx size %u stride %u",
                          (unsigned long long)vb.base_address, u32(vb.GetSize()),
                          u32(vb.GetStride()));
            FrameCapture::Note(note);
        }
    }

    VertexInputs<std::pair<const VideoCore::Buffer*, u64>> sealed;
    VertexInputs<u8> stream_sealed;
    const bool by_handle = buffer_handles != BbEngine::GxBufferHandles::Off && !buffer_handles_stopped &&
                           !dc.packet_vhandles.empty() && !FrameCapture::Active();
    const bool own_tried = !by_handle && own_buffers_mode != BbEngine::Batch::Off && BbEngine::GxObjects::SealingOn() &&
                           !FrameCapture::Active() && buffer_cache.MemoAllowed();
    bool all_sealed = own_tried || by_handle;
    u32 sealed_streams = 0, memory_streams = 0;
    const auto handle_of = [&](const AmdGpu::Buffer& buffer) -> u64 {
        for (u32 j = 0; j < dc.packet_vsharps.size() && j < dc.packet_vhandles.size(); ++j) {
            if (dc.packet_vsharps[j].base_address == buffer.base_address) {
                return dc.packet_vhandles[j];
            }
        }
        return 0;
    };
    for (const auto& buffer : guest_buffers) {
        if (!by_handle) {
            break;
        }
        if (buffer.base_address == 0 || buffer.GetSize() == 0) {
            sealed.emplace_back(nullptr, 0);
            stream_sealed.push_back(0);
            continue;
        }
        ++memory_streams;
        const VideoCore::Buffer* found = nullptr;
        u64 offset = 0;
        const bool hit = BindByHandle(true, handle_of(buffer), buffer.base_address, buffer.GetSize(), found, offset);
        sealed.emplace_back(hit ? found : nullptr, hit ? offset : 0);
        stream_sealed.push_back(hit ? 1 : 0);
        sealed_streams += hit ? 1u : 0u;
        all_sealed = all_sealed && hit;
    }
    if (census) {
        BbEngine::VertexCensus::Count(CensusMemo(), BbEngine::VertexCensus::Gates +
                                                        OwnBuffersGate(own_buffers_mode, buffer_cache));
    }
    for (const auto& buffer : guest_buffers) {
        if (!own_tried) {
            break;
        }
        if (buffer.base_address == 0 || buffer.GetSize() == 0) {
            sealed.emplace_back(nullptr, 0);
            stream_sealed.push_back(0);
            continue;
        }
        ++memory_streams;
        const VideoCore::Buffer* found = nullptr;
        u64 offset = 0;
        const bool hit = SealedLookup(buffer.base_address, buffer.GetSize(), found, offset);
        sealed.emplace_back(found, offset);
        stream_sealed.push_back(hit ? 1 : 0);
        sealed_streams += hit ? 1u : 0u;
        all_sealed = all_sealed && hit;
        if (own_streams_share) {
            BbEngine::Batch::Note(own_streams_share, hit);
        }
    }
    if (own_buffers_share) {
        BbEngine::Batch::Note(own_buffers_share, all_sealed);
    }
    if (census && own_tried) {
        BbEngine::VertexCensus::Count(CensusMemo(), all_sealed ? BbEngine::VertexCensus::SealedDraws
                                                               : BbEngine::VertexCensus::UnsealedDraws);
    }
    if (all_sealed && (by_handle || own_buffers_mode == BbEngine::Batch::On)) {
        for (std::size_t i = 0; i < guest_buffers.size(); ++i) {
            const auto& buffer = guest_buffers[i];
            v.host_buffers.emplace_back(sealed[i].first ? sealed[i].first->Handle() : vk::Buffer{});
            v.host_offsets.push_back(sealed[i].second);
            v.host_sizes.push_back(buffer.GetSize());
            v.host_strides.push_back(buffer.GetStride());
        }
        v.num_buffers = static_cast<u32>(guest_buffers.size());
        if (census) {
            CountVertexData(guest_buffers, [](std::size_t) { return BbEngine::VertexCensus::OtherPath; },
                            buffer_cache.StructureGeneration());
        }
        return;
    }
    namespace Plan = BbEngine::StreamPlan;
    static_assert(u8(Plan::Mode::Off) == BbEngine::Batch::Off && u8(Plan::Mode::On) == BbEngine::Batch::On &&
                  u8(Plan::Mode::Compare) == BbEngine::Batch::Compare);
    const bool split = Plan::Split(by_handle ? Plan::Mode::On : Plan::Mode(own_buffers_mode), sealed_streams, memory_streams,
                                   whole_b.draw_carried);
    const bool use_ready = Plan::UseReady(ready != nullptr, split);
    if (split) {
        ++sealed_split_draws;
    }
    const auto bound_sealed = [&](std::size_t i) {
        return i < stream_sealed.size() && sealed[i].first && Plan::BoundSealed(split, stream_sealed[i] != 0);
    };

    struct BufferRange {
        VAddr base_address;
        VAddr end_address;
        const VideoCore::Buffer* buffer;
        u64 offset;

        [[nodiscard]] size_t GetSize() const {
            return end_address - base_address;
        }
    };

    // Build list of ranges covering the requested buffers
    VertexInputs<BufferRange> ranges{};
    VertexInputs<BufferRange> ranges_merged{};
    if (use_ready) {
        for (u32 i = 0; i < ready->num_ranges; ++i) {
            ranges_merged.emplace_back(ready->ranges[i].base, ready->ranges[i].end);
        }
    } else {
        for (std::size_t i = 0; i < guest_buffers.size(); ++i) {
            const auto& buffer = guest_buffers[i];
            if (buffer.base_address != 0 && buffer.GetSize() > 0 && !bound_sealed(i)) {
                ranges.emplace_back(buffer.base_address, buffer.base_address + buffer.GetSize());
            }
        }
    }

    // Merge connecting ranges together
    if (!ranges.empty()) {
        std::ranges::sort(ranges, [](const BufferRange& lhv, const BufferRange& rhv) {
            return lhv.base_address < rhv.base_address;
        });
        ranges_merged.emplace_back(ranges[0]);
        for (auto range : ranges) {
            auto& prev_range = ranges_merged.back();
            if (prev_range.end_address < range.base_address) {
                ranges_merged.emplace_back(range);
            } else {
                prev_range.end_address = std::max(prev_range.end_address, range.end_address);
            }
        }
    }

    const auto key_of = [&](VAddr base) -> u64 {
        for (u32 j = 0; j < dc.packet_vsharps.size() && j < dc.packet_vkeys.size(); ++j) {
            if (dc.packet_vsharps[j].base_address == base) {
                return dc.packet_vkeys[j];
            }
        }
        return 0;
    };
    for (auto& range : ranges_merged) {
        const u64 size = memory->ClampRangeSize(range.base_address, range.GetSize());
        u64 key = dc.packet_vkeys.empty() ? 0 : 0x9E3779B97F4A7C15ull;
        for (const auto& buffer : guest_buffers) {
            if (!key) {
                break;
            }
            if (buffer.base_address == 0 || buffer.GetSize() == 0 ||
                buffer.base_address < range.base_address || buffer.base_address >= range.end_address) {
                continue;
            }
            const u64 part = key_of(buffer.base_address);
            key = part ? (key ^ part) * 0x100000001B3ull | 1 : 0;
        }
        std::tie(range.buffer, range.offset) = BindVertexRange(key, range.base_address, size);
        dc.needs_barrier |= runtime.IsBufferAccessed(range.buffer, range.offset, size);
        if (whole_b.draw_carried) [[unlikely]] {
            BbEngine::GxWholeBinds::Note(whole_v.chain, {range.buffer, range.offset, range.base_address, size,
                                                         buffer_cache.Persistent(range.buffer),
                                                         buffer_cache.InPlaceRange(range.base_address, size)});
        }
    }

    // Bind vertex buffers
    auto& host_buffers = v.host_buffers;
    auto& host_offsets = v.host_offsets;
    auto& host_sizes = v.host_sizes;
    auto& host_strides = v.host_strides;
    u32 stream_with_memory = 0;
    VertexInputs<BbEngine::VertexCensus::Path> census_paths;
    for (std::size_t i = 0; i < guest_buffers.size(); ++i) {
        const auto& buffer = guest_buffers[i];
        if (buffer.base_address != 0 && buffer.GetSize() > 0 && bound_sealed(i)) {
            host_buffers.emplace_back(sealed[i].first->Handle());
            host_offsets.push_back(sealed[i].second);
            if (census) {
                census_paths.push_back(BbEngine::VertexCensus::OtherPath);
            }
        } else if (buffer.base_address != 0 && buffer.GetSize() > 0) {
            const auto host_buffer_info =
                use_ready ? ranges_merged.begin() + ready->range_index[stream_with_memory++]
                      : std::ranges::find_if(ranges_merged, [&](const BufferRange& range) {
                            return buffer.base_address >= range.base_address &&
                                   buffer.base_address < range.end_address;
                        });
            ASSERT(host_buffer_info != ranges_merged.cend());
            host_buffers.emplace_back(host_buffer_info->buffer->Handle());
            host_offsets.push_back(host_buffer_info->offset + buffer.base_address -
                                   host_buffer_info->base_address);
            if (census) {
                census_paths.push_back(CensusPath(buffer_cache, host_buffer_info->buffer));
            }
        } else {
            host_buffers.emplace_back(VK_NULL_HANDLE);
            host_offsets.push_back(0);
            if (census) {
                census_paths.push_back(BbEngine::VertexCensus::OtherPath);
            }
        }
        host_sizes.push_back(buffer.GetSize());
        host_strides.push_back(buffer.GetStride());
    }

    v.num_buffers = static_cast<u32>(guest_buffers.size());
    if (census) {
        CountVertexData(guest_buffers, [&](std::size_t i) { return census_paths[i]; },
                        buffer_cache.StructureGeneration());
    }
    if (own_buffers_step && !split && sealed_streams > 0 && sealed.size() == guest_buffers.size()) {
        for (std::size_t i = 0; i < sealed.size(); ++i) {
            if (!stream_sealed[i]) {
                continue;
            }
            BbEngine::Batch::Note(own_buffers_step, sealed[i].first->Handle() == host_buffers[i] &&
                                                        sealed[i].second == host_offsets[i]);
        }
    }
}

bool Rasterizer::SealedLookup(VAddr base, u64 size, const VideoCore::Buffer*& buffer, u64& offset) {
    auto& e = sealed_binds[((base ^ (size << 40)) * 0x9E3779B97F4A7C15ull) >> 52];
    static const bool census = BbEngine::VertexCensus::On();
    const bool same = e.base == base && e.size == size;
    const bool valid = same && BbEngine::GxObjects::SealedValid(e.id, e.generation);
    if (valid && e.streamed) {
        ++sealed_streamed;
        return false;
    }
    const bool clean = valid && buffer_cache.StillClean(base, size, e.in_place);
    if (same) {
        if (BbEngine::StreamPlan::Hit(same, valid, clean)) {
            ++sealed_hits;
            if (census) {
                BbEngine::VertexCensus::Count(CensusMemo(), BbEngine::VertexCensus::SealedHits);
            }
            buffer_cache.NoteBound(base, size);
            buffer = e.buffer;
            offset = e.offset;
            return true;
        }
        sealed_not_clean += valid && !clean ? 1u : 0u;
    }
    u32 id = 0, generation = 0;
    u64 sealed_base = 0, sealed_bytes = 0;
    if (!BbEngine::GxObjects::SealedFind(base, size, &id, &generation, &sealed_base, &sealed_bytes)) {
        e.base = 0;
        return false;
    }
    if (!BbEngine::GxSealed::Holds(sealed_base, sealed_bytes, base, size)) {
        ++sealed_past_end;
        if (census) {
            BbEngine::VertexCensus::Count(CensusMemo(), BbEngine::VertexCensus::SealedPastEnd);
        }
        e.base = 0;
        return false;
    }
    ++sealed_misses;
    if (census) {
        BbEngine::VertexCensus::Count(CensusMemo(), BbEngine::VertexCensus::SealedMisses);
    }
    const auto found = buffer_cache.ObtainBuffer(base, u32(size), false);
    if (!buffer_cache.Persistent(found.first)) {
        e = {base, size, id, generation, 0, nullptr, 0, false, true};
        return false;
    }
    Dc().needs_barrier |= runtime.IsBufferAccessed(found.first, found.second, size);
    e = {base, size, id, generation, buffer_cache.StructureGeneration(), found.first, found.second,
         buffer_cache.InPlaceRange(base, size)};
    buffer = found.first;
    offset = found.second;
    return true;
}

const void* Rasterizer::GuestHashSource(VAddr address, u64 size) {
    if (!BbEngine::StageBCounts::MayHashGuest(readbacks_precise, buffer_cache.IsRegionGpuModified(address, size)) ||
        !memory->IsValidGpuMapping(address, size)) {
        return nullptr;
    }
    return reinterpret_cast<const void*>(address);
}

void Rasterizer::NoteConstUpload(BbEngine::StageBCounts::ShareTable& table,
                                 std::atomic<u64> (&to)[BbEngine::StageBCounts::kShareCounters],
                                 const void* source, u64 size, u64 copy_cycles) {
    namespace Counts = BbEngine::StageBCounts;
    if (!source || size == 0) {
        Counts::NoteUnhashed(table, size, copy_cycles);
    } else {
        const u64 start = __rdtsc();
        const u64 hash = XXH3_64bits(source, size);
        Counts::NoteUpload(table, hash, size, copy_cycles, __rdtsc() - start);
    }
    Counts::MaybePublish(table, to);
}

void Rasterizer::NoteDrawBinds(vk::Pipeline handle, bool is_indexed) {
    namespace Counts = BbEngine::StageBCounts;
    auto& dc = Dc();
    auto& sample = dc.bind_sample;
    const auto& v = dc.vertex_binds;
    const u32 n = v.num_buffers;
    u64 vertex = XXH3_64bits_withSeed(v.host_buffers.data(), n * sizeof(vk::Buffer), n);
    vertex = XXH3_64bits_withSeed(v.host_offsets.data(), n * sizeof(vk::DeviceSize), vertex);
    vertex = XXH3_64bits_withSeed(v.host_sizes.data(), n * sizeof(vk::DeviceSize), vertex);
    vertex = XXH3_64bits_withSeed(v.host_strides.data(), n * sizeof(vk::DeviceSize), vertex);
    if (instance.IsVertexInputDynamicState()) {
        for (const auto& b : v.bindings) {
            const u32 words[4] = {b.binding, b.stride, u32(b.inputRate), b.divisor};
            vertex = XXH3_64bits_withSeed(words, sizeof(words), vertex);
        }
        for (const auto& a : v.attributes) {
            const u32 words[4] = {a.location, a.binding, u32(a.format), a.offset};
            vertex = XXH3_64bits_withSeed(words, sizeof(words), vertex);
        }
    }
    sample.key[Counts::BindVertex] = vertex;
    sample.known[Counts::BindVertex] = true;
    sample.bound[Counts::BindVertex] = true;

    const u64 index[3] = {u64(VkBuffer(dc.index_bind.handle)), dc.index_bind.offset, u64(dc.index_bind.type)};
    sample.key[Counts::BindIndex] = XXH3_64bits(index, sizeof(index));
    sample.known[Counts::BindIndex] = is_indexed;
    sample.bound[Counts::BindIndex] = is_indexed;

    u64 descriptors = XXH3_64bits_withSeed(dc.buffer_infos.data(), dc.buffer_infos.size() * sizeof(vk::DescriptorBufferInfo),
                                           sample.key[Counts::BindDescriptors]);
    for (const auto& image : dc.image_infos) {
        const u64 words[3] = {u64(VkSampler(image.sampler)), u64(VkImageView(image.imageView)), u64(image.imageLayout)};
        descriptors = XXH3_64bits_withSeed(words, sizeof(words), descriptors);
    }
    for (const auto& write : dc.set_writes) {
        const u32 words[3] = {write.dstBinding, write.descriptorCount, u32(write.descriptorType)};
        descriptors = XXH3_64bits_withSeed(words, sizeof(words), descriptors);
    }
    sample.key[Counts::BindDescriptors] = descriptors;
    sample.known[Counts::BindDescriptors] = true;
    sample.bound[Counts::BindDescriptors] = !dc.set_writes.empty();

    const auto& push = dc.push_data;
    const float scale[4] = {push.xoffset, push.yoffset, push.xscale, push.yscale};
    u64 pushed = XXH3_64bits(scale, sizeof(scale));
    pushed = XXH3_64bits_withSeed(push.ud_regs.data(), push.ud_regs.size() * sizeof(push.ud_regs[0]), pushed);
    pushed = XXH3_64bits_withSeed(push.buf_offsets.data(), push.buf_offsets.size(), pushed);
    const u32 tail[2] = {push.motion_param, push.scene_size};
    sample.key[Counts::BindPush] = XXH3_64bits_withSeed(tail, sizeof(tail), pushed);
    sample.known[Counts::BindPush] = true;
    sample.bound[Counts::BindPush] = true;

    sample.key[Counts::BindPipeline] = u64(VkPipeline(handle));
    sample.known[Counts::BindPipeline] = bool(handle);
    sample.bound[Counts::BindPipeline] = true;

    auto& state = dc.bind_counts;
    Counts::NoteDraw(state, sample,
                     Counts::ScopeOf(scheduler.CurrentTick(), scheduler.CurrentSegment(), state.breaks));
    Counts::MaybePublish(state);
    sample = {};
}

std::pair<const VideoCore::Buffer*, u64> Rasterizer::BindVertexRange(u64 key, VAddr base, u64 size) {
    static const bool by_range = [] {
        const char* env = std::getenv("LANTERN_RANGE_BINDS");
        return env && env[0] == '1';
    }();
    if (range_by_object != BbEngine::RangeByObject::Off && !FrameCapture::Active()) {
        if (const auto bound = BindRangeByObject(key, base, size); bound.first) {
            return bound;
        }
    }
    if (BbEngine::GxWholeBinds::ObjectBind(key, BbEngine::GxRecords::BindsByObject())) {
        return BindByObject(key, base, size);
    }
    if (by_range && size != 0) {
        ++range_binds;
        return BindByObject(RangeBindKey, base, size);
    }
    if (vertex_memo_mode != BbEngine::Batch::Off && size != 0 && buffer_cache.MemoAllowed()) {
        return BindVertexMemo(base, size);
    }
    return buffer_cache.ObtainBuffer(base, u32(size), false);
}

namespace {
struct RangeCache {
    VideoCore::BufferCache& cache;

    bool Allowed() const {
        return cache.MemoAllowed();
    }
    u64 Structure() const {
        return cache.StructureGeneration();
    }
    u64 Uploads() const {
        return VideoCore::BufferCache::obtain_paths[5];
    }
    std::pair<const void*, u64> Obtain(VAddr base, u64 size) {
        const auto found = cache.ObtainBuffer(base, u32(size), false);
        return {found.first, found.second};
    }
    bool CpuWritten(VAddr base, u64 size) const {
        return !cache.StillClean(base, size, false);
    }
    bool CopiedWhenBound(VAddr base, u64 size) const {
        return cache.CopiedWhenBound(base, size);
    }
    bool InPlace(VAddr base, u64 size) const {
        return cache.InPlaceRange(base, size);
    }
    bool Persistent(const void* buffer) const {
        return cache.Persistent(static_cast<const VideoCore::Buffer*>(buffer));
    }
    void NoteBound(VAddr base, u64 size) {
        cache.NoteBound(base, size);
    }
};
}

std::pair<const VideoCore::Buffer*, u64> Rasterizer::BindRangeByObject(u64 key, VAddr base, u64 size) {
    namespace Range = BbEngine::RangeByObject;
    RangeCache cache{buffer_cache};
    auto& entry = (*range_by_object_entries)[Range::SlotOf(base, size)];
    const Range::Outcome got = Range::Resolve(BbEngine::ProofBox::Live(range_by_object), entry, range_by_object_tally, cache, key, base, size);
    if (got.checked) {
        if (range_by_object_step) {
            BbEngine::Batch::Note(range_by_object_step, !got.differ);
        }
        if (got.differ) {
            Range::RecordFirst(Range::g_totals, got.difference);
        }
    }
    if (range_by_object_tally.Due()) {
        Range::Publish(range_by_object_tally, Range::g_totals);
    }
    if (got.use == Range::Use::Fallback) {
        return {nullptr, 0};
    }
    return {static_cast<const VideoCore::Buffer*>(got.buffer), got.offset};
}

std::pair<const VideoCore::Buffer*, u64> Rasterizer::BindVertexMemo(VAddr base, u64 size) {
    auto& memo = vertex_memo[((base ^ (size << 40)) * 0x9E3779B97F4A7C15ull) >> 52];
    const bool hit = memo.base == base && memo.size == size &&
                     memo.generation == buffer_cache.StructureGeneration() &&
                     buffer_cache.StillClean(base, size, memo.in_place);
    if (hit && vertex_memo_mode == BbEngine::Batch::On) {
        buffer_cache.NoteBound(base, size);
        return {memo.buffer, memo.offset};
    }
    VideoCore::BufferCache::synced_upload = false;
    const auto found = buffer_cache.ObtainBuffer(base, u32(size), false);
    if (hit && vertex_memo_step) {
        BbEngine::Batch::Note(vertex_memo_step, found.first == memo.buffer && found.second == memo.offset);
        if (vertex_memo_races) {
            BbEngine::Batch::Note(vertex_memo_races, !VideoCore::BufferCache::synced_upload);
        }
    }
    if (buffer_cache.Persistent(found.first) && size > VideoCore::BufferCache::STREAM_THRESHOLD) {
        memo = {base, size, buffer_cache.StructureGeneration(), found.first, found.second,
                buffer_cache.InPlaceRange(base, size)};
    } else {
        memo.base = 0;
    }
    return found;
}

std::pair<const VideoCore::Buffer*, u64> Rasterizer::BindByObject(u64 key, VAddr base, u64 size) {
    const u64 slot_key = (key ^ base ^ (size << 32)) * 0x9E3779B97F4A7C15ull;
    auto& bind = object_binds[slot_key >> 52];
    if (bind.key == key && bind.base == base && bind.size == size &&
        bind.generation == buffer_cache.BindGeneration()) {
        if (!BbEngine::GxRecords::Compared() && (++object_bind_checks & 63) != 0) {
            buffer_cache.NoteBound(base, size);
            BbEngine::GxRecords::NoteBind(true, false, true, base, size);
            range_hits += key == RangeBindKey;
            return {bind.buffer, bind.offset};
        }
        const u64 uploads = VideoCore::BufferCache::obtain_paths[5];
        const auto found = buffer_cache.ObtainBuffer(base, u32(size), false);
        const bool same = found.first == bind.buffer && found.second == bind.offset &&
                          VideoCore::BufferCache::obtain_paths[5] == uploads;
        BbEngine::GxRecords::NoteBind(same, true, same, base, size);
        if (key == RangeBindKey) {
            ++range_checked;
            range_differ += !same;
        }
        if (!same) {
            bind.key = 0;
        }
        return found;
    }
    const auto found = buffer_cache.ObtainBuffer(base, u32(size), false);
    BbEngine::GxRecords::NoteBind(false, false, true, base, size);
    if (buffer_cache.Persistent(found.first)) {
        bind = {key, base, size, buffer_cache.BindGeneration(), found.first, found.second};
    }
    return found;
}

void Rasterizer::BindIndexBuffer(u32 index_offset) {
    ResolveIndexBuffer(index_offset);
    EmitIndexBuffer();
}

void Rasterizer::EmitIndexBuffer() {
    auto& dc = Dc();
    scheduler.Record([handle = dc.index_bind.handle, offset = dc.index_bind.offset,
                      type = dc.index_bind.type](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindIndexBuffer(handle, offset, type);
    });
}

namespace {
void CountIndexData(VAddr address, u64 size, BbEngine::VertexCensus::Path path, u64 layout, bool own_tried) {
    namespace Census = BbEngine::VertexCensus;
    auto& memo = CensusMemo();
    u32 record = Census::kRecordNone;
    const Census::Class kind = Census::Classify(Census::g_buffers, memo, CensusRing(), address, size, &record);
    Census::Record(memo, Census::IndexRecords, record, size);
    Census::Index(memo, kind, path);
    const u32 cell = Census::Sort(Census::g_registry, memo, kind, address, size, path, layout);
    Census::IndexFate(memo, cell);
    Census::IndexCoverage(memo, own_tried, cell);
}
} // namespace

namespace {
struct SealedIndexCache {
    VideoCore::BufferCache& cache;

    bool Allowed() const {
        return cache.MemoAllowed();
    }
    u64 Structure() const {
        return cache.StructureGeneration();
    }
    bool Valid(u32 id, u32 generation) const {
        return BbEngine::GxObjects::SealedValid(id, generation);
    }
    bool Find(VAddr address, u64 size, BbEngine::GxIndexHandle::Seal& seal) const {
        return BbEngine::GxObjects::SealedFind(address, size, &seal.id, &seal.generation, &seal.base, &seal.bytes);
    }
    std::pair<const void*, u64> ObtainPersistent(VAddr base, u64 bytes) {
        const auto found = cache.ObtainPersistent(base, u32(bytes));
        return {found.first, found.second};
    }
    std::pair<const void*, u64> Obtain(VAddr address, u64 size) {
        const auto found = cache.ObtainBuffer(address, u32(size), false);
        return {found.first, found.second};
    }
    u64 Uploads() const {
        return VideoCore::BufferCache::obtain_paths[5];
    }
    bool CpuWritten(VAddr address, u64 size) const {
        return !cache.StillClean(address, size, false);
    }
    u64 GuestHash(VAddr address, u64 size) const {
        return XXH3_64bits(reinterpret_cast<const void*>(address), size);
    }
    bool Persistent(const void* buffer) const {
        return cache.Persistent(static_cast<const VideoCore::Buffer*>(buffer));
    }
    u64 Room(const void* buffer, u64 offset) const {
        const u64 bytes = static_cast<const VideoCore::Buffer*>(buffer)->SizeBytes();
        return offset < bytes ? bytes - offset : 0;
    }
    void NoteBound(VAddr address, u64 size) {
        cache.NoteBound(address, size);
    }
};
} // namespace

namespace {
struct HandleBufferCache {
    VideoCore::BufferCache& cache;

    bool Allowed() const {
        return cache.MemoAllowed();
    }
    u64 Structure() const {
        return cache.StructureGeneration();
    }
    bool Valid(u32 id, u32 generation) const {
        return BbEngine::GxObjects::SealedValid(id, generation);
    }
    bool Describe(u32 id, u32 generation, u64& base, u64& bytes) const {
        return BbEngine::GxObjects::SealedDescribe(id, generation, &base, &bytes);
    }
    std::pair<const void*, u64> ObtainPersistent(VAddr base, u64 bytes) {
        const auto found = cache.ObtainPersistent(base, u32(bytes));
        return {found.first, found.second};
    }
    bool Persistent(const void* buffer) const {
        return cache.Persistent(static_cast<const VideoCore::Buffer*>(buffer));
    }
    u64 Hash(VAddr base, u64 bytes) const {
        return XXH3_64bits(reinterpret_cast<const void*>(base), bytes);
    }
};
} // namespace

bool Rasterizer::BindByHandle(bool vertex, u64 handle, VAddr address, u64 bytes, const VideoCore::Buffer*& buffer,
                              u64& offset) {
    namespace Handles = BbEngine::GxBufferHandles;
    HandleBufferCache cache{buffer_cache};
    const Handles::Mode mode = BbEngine::ProofBox::Live(buffer_handles);
    const Handles::Outcome got =
        Handles::Resolve(mode, *buffer_handle_table, buffer_handle_tally, cache, vertex, handle, address, bytes);
    if (buffer_handle_tally.Due()) {
        Handles::Publish(buffer_handle_tally, Handles::g_totals);
    }
    if (got.checked && buffer_handles_step) {
        BbEngine::Batch::Note(buffer_handles_step, !got.differ);
    }
    if (got.differ) {
        Handles::RecordFirst(Handles::g_totals, got.difference);
        buffer_handles_stopped = mode == Handles::On;
    }
    if (got.use == Handles::Use::Fallback) {
        return false;
    }
    buffer = static_cast<const VideoCore::Buffer*>(got.buffer);
    offset = got.offset;
    Dc().needs_barrier |= runtime.IsBufferAccessed(buffer, offset, bytes);
    return true;
}

void Rasterizer::NoteHomes(BbEngine::GxConstantHomes::Tally& tally, BbEngine::GxConstantHomes::Counter counter) {
    tally.Note(counter);
    if (tally.Due()) {
        BbEngine::GxConstantHomes::Publish(tally, BbEngine::GxConstantHomes::g_totals);
    }
}

void Rasterizer::CheckHome(u32 handle, VAddr address, u64 size, bool plain) {
    namespace Homes = BbEngine::GxConstantHomes;
    const Homes::Home* home = homes->Bindable(handle);
    if (!home) {
        NoteHomes(homes_tally_a, Homes::CheckNoHome);
        return;
    }
    const u64 memory_base = home->memory;
    const u32 bytes = home->bytes;
    if (!plain || !memory->IsValidGpuMapping(address, size) || !memory->IsValidGpuMapping(memory_base, bytes)) {
        NoteHomes(homes_tally_a, Homes::CheckSkipped);
        return;
    }
    const auto guest = [&](u64 from, u64 n, u8* to) { memory->CopySparseMemory(from, to, n); };
    const auto hash = [](const void* data, u64 n) { return XXH3_64bits(data, n); };
    Homes::Difference difference;
    const Homes::Counter got = Homes::Check(*home_mirrors->At(Homes::HandleIndex(handle)), handle, memory_base, bytes, address, size,
                                            reinterpret_cast<const void*>(address), guest, hash, &difference);
    if ((got == Homes::CheckSame || got == Homes::CheckPast || got == Homes::CheckDiffer) && constant_homes_step) {
        BbEngine::Batch::Note(constant_homes_step, got != Homes::CheckDiffer);
    }
    if (got == Homes::CheckDiffer) {
        Homes::RecordFirst(Homes::g_totals, difference);
    }
    NoteHomes(homes_tally_a, got);
}

void Rasterizer::HomesCopyIn(VAddr dst, u32 num_bytes, const void* source, bool fill, u32 value) {
    namespace Homes = BbEngine::GxConstantHomes;
    u32 handle = 0;
    const Homes::Meet meet = homes->Find(dst, num_bytes, &handle);
    if (meet == Homes::Meet::None) {
        return;
    }
    if (meet == Homes::Meet::Straddle) {
        homes->EndOver(dst, num_bytes, Homes::Edge, Homes::g_frames.load(std::memory_order_relaxed));
        NoteHomes(homes_tally_a, Homes::CopyStraddle);
        return;
    }
    BbEngine::GxObjects::HomesCopyWindow(dst, num_bytes);
    homes->NoteWritten(handle);
    const Homes::Home* home = homes->Bindable(handle);
    if (constant_homes != Homes::Compare || !home || !memory->IsValidGpuMapping(home->memory, home->bytes)) {
        NoteHomes(homes_tally_a, Homes::CopyIn);
        return;
    }
    const auto guest = [&](u64 from, u64 n, u8* to) { memory->CopySparseMemory(from, to, n); };
    Homes::Mirror& mirror = *home_mirrors->At(Homes::HandleIndex(handle));
    NoteHomes(homes_tally_a, fill ? Homes::FillInto(mirror, handle, home->memory, home->bytes, dst, num_bytes, value, guest)
                                  : Homes::CopyInto(mirror, handle, home->memory, home->bytes, dst, num_bytes, source, guest));
}

void Rasterizer::HomesWrittenOnGpu(VAddr dst, u64 num_bytes) {
    namespace Homes = BbEngine::GxConstantHomes;
    if (homes->EndOver(dst, num_bytes, Homes::Edge, Homes::g_frames.load(std::memory_order_relaxed))) {
        NoteHomes(homes_tally_a, Homes::CopyOnGpu);
    }
}

const VideoCore::Buffer* Rasterizer::HomeBlock(u32 block) {
    if (block >= BbEngine::GxConstantHomes::kMaxBlocks) {
        return nullptr;
    }
    if (block >= home_blocks.size()) {
        home_blocks.resize(block + 1);
    }
    if (!home_blocks[block]) {
        home_blocks[block] = std::make_unique<VideoCore::Buffer>(instance, 0, BbEngine::GxConstantHomes::kBlockBytes,
                                                                 VideoCore::MemoryType::DeviceLocal, "GX constant homes");
    }
    return home_blocks[block].get();
}

bool Rasterizer::UploadHome(const BbEngine::GxConstantHomes::Decision& decision) {
    const VideoCore::Buffer* block = HomeBlock(decision.block);
    if (!block || !memory->IsValidGpuMapping(decision.memory, decision.bytes)) {
        return false;
    }
    auto& stream = buffer_cache.GetStreamBuffer();
    const auto [data, at] = stream.Map(decision.bytes, 4);
    if (!data) {
        return false;
    }
    memory->CopySparseMemory(decision.memory, data, decision.bytes);
    stream.Commit();
    const vk::BufferCopy copy = {.srcOffset = at, .dstOffset = decision.home_offset, .size = decision.bytes};
    runtime.CopyBuffer(&stream, block, std::span{&copy, 1});
    return true;
}

std::pair<vk::Buffer, u64> Rasterizer::BindRingHome(const RingBinding& ring, u64 alignment) {
    namespace Homes = BbEngine::GxConstantHomes;
    auto& dc = Dc();
    const u32 handle = Homes::RingHandle(ring.offset);
    Homes::Upload& up = *home_uploads->At(Homes::HandleIndex(handle));
    Homes::Decision decision = Homes::Decide(*homes, up, handle, ring.address, ring.size, alignment, scheduler.IsRendering());
    const VideoCore::Buffer* block = decision.use != Homes::Use::Fallback ? HomeBlock(decision.block) : nullptr;
    if (decision.use != Homes::Use::Fallback && !block) {
        decision.use = Homes::Use::Fallback;
        decision.why = Homes::FallUnmapped;
    }
    if (decision.use == Homes::Use::Upload) {
        if (UploadHome(decision)) {
            Homes::Uploaded(up, decision);
        } else {
            decision.use = Homes::Use::Fallback;
            decision.why = Homes::FallUnmapped;
        }
    }
    if (decision.queue) {
        home_queue.push_back(handle);
    }
    NoteHomes(homes_tally_b, decision.why);
    if (decision.use != Homes::Use::Fallback) {
        dc.bound_buffers.emplace_back(block, decision.offset, ring.size, false);
        dc.needs_barrier |= runtime.IsBufferAccessed(block, decision.offset, ring.size);
        return {block->Handle(), decision.offset};
    }
    auto& stream = buffer_cache.GetStreamBuffer();
    const auto [data, at] = stream.Map(ring.size, alignment);
    ASSERT_MSG(data, "no stream buffer space for a constant buffer's home fallback");
    memory->CopySparseMemory(ring.address, data, ring.size);
    stream.Commit();
    return {stream.Handle(), at};
}

void Rasterizer::FlushHomes() {
    namespace Homes = BbEngine::GxConstantHomes;
    if (home_queue.empty() || !home_uploads) {
        home_queue.clear();
        return;
    }
    scheduler.EndRendering();
    for (const u32 handle : home_queue) {
        Homes::Upload& up = *home_uploads->At(Homes::HandleIndex(handle));
        if (up.handle != handle || !up.queued) {
            continue;
        }
        up.queued = false;
        const Homes::Home* home = homes->Bindable(handle);
        if (!home) {
            continue;
        }
        const Homes::Decision decision = Homes::Decide(*homes, up, handle, home->memory, home->bytes, 0, false);
        if (decision.use == Homes::Use::Upload && UploadHome(decision)) {
            Homes::Uploaded(up, decision);
        }
    }
    home_queue.clear();
    NoteHomes(homes_tally_b, Homes::Flushes);
}

void Rasterizer::IndexCoverageAtClose() {
    namespace Handle = BbEngine::GxIndexHandle;
    const auto now = std::chrono::steady_clock::now();
    if (index_coverage_start == std::chrono::steady_clock::time_point{}) {
        index_coverage_start = now;
    }
    if (!BbEngine::ProofBox::Closed()) {
        return;
    }
    index_coverage_written = true;
    Handle::Publish(index_handle_tally, Handle::g_totals);
    Handle::Counts since_start{};
    const Handle::Counts all = Handle::Take(Handle::g_totals, since_start);
    char line[1024];
    Handle::Format(line, sizeof(line), Handle::Compare, all, BbEngine::GxObjects::SealsRefreshed(),
                   std::chrono::duration<double>(now - index_coverage_start).count());
    std::printf("%s (proof window)\n", line);
    std::fflush(stdout);
}

namespace {
void CaptureIndex(const BbEngine::GxIndexHandle::Outcome& got) {
    const auto& d = got.difference;
    BbEngine::ProofCapture::IndexEvent e{};
    e.address = d.address;
    e.size = d.size;
    e.seal_base = d.seal.base;
    e.seal_bytes = d.seal.bytes;
    e.bound = reinterpret_cast<u64>(d.bound);
    e.bound_offset = d.bound_offset;
    e.bound_room = d.bound_room;
    e.old_buffer = d.old_path.persistent ? reinterpret_cast<u64>(d.old_path.buffer) : 0;
    e.old_offset = d.old_path.persistent ? d.old_path.offset : 0;
    e.hashed_address = got.hashed.address;
    e.hashed_size = got.hashed.size;
    e.prior_hash = got.hashed.prior;
    e.hash = got.hashed.now;
    e.seal_id = d.seal.id;
    e.seal_generation = d.seal.generation;
    e.use = u8(got.use);
    e.why = u8(got.why);
    e.persistent = d.old_path.persistent;
    e.uploaded = d.old_path.uploaded;
    e.stale = d.old_path.stale;
    e.game_differ = got.differ;
    BbEngine::ProofCapture::Note(BbEngine::ProofCapture::Kind::Index, BbEngine::ProofCapture::Bytes(e));
}
}

bool Rasterizer::IndexByHandle(VAddr address, u32 bytes, vk::IndexType type) {
    namespace Handle = BbEngine::GxIndexHandle;
    static const bool census = BbEngine::VertexCensus::On();
    SealedIndexCache cache{buffer_cache};
    auto& entry = (*index_handle_entries)[Handle::SlotOf(address)];
    const Handle::Outcome got = Handle::Resolve(BbEngine::ProofBox::Live(index_handle), entry, index_handle_tally, cache, address, bytes);
    if (got.checked && BbEngine::ProofCapture::On()) [[unlikely]] {
        CaptureIndex(got);
    }
    if (index_handle_tally.Due()) {
        Handle::Publish(index_handle_tally, Handle::g_totals);
    }
    if (index_handle == Handle::Compare && !BbStats::enabled && !index_coverage_written) [[unlikely]] {
        IndexCoverageAtClose();
    }
    if (got.checked && index_handle_step) {
        BbEngine::Batch::Note(index_handle_step, !got.differ);
    }
    if (got.differ) {
        Handle::RecordFirst(Handle::g_totals, got.difference);
        index_handle_stopped = BbEngine::ProofBox::Live(index_handle) == Handle::On;
    }
    if (got.use == Handle::Use::Fallback) {
        return false;
    }
    const auto* buffer = static_cast<const VideoCore::Buffer*>(got.buffer);
    auto& dc = Dc();
    dc.needs_barrier |= runtime.IsBufferAccessed(buffer, got.offset, bytes);
    dc.index_bind = {buffer->Handle(), got.offset, type};
    if (census) {
        CountIndexData(address, bytes, CensusPath(buffer_cache, buffer), buffer_cache.StructureGeneration(), true);
    }
    return true;
}

void Rasterizer::ResolveIndexBuffer(u32 index_offset) {
    static const bool census = BbEngine::VertexCensus::On();
    auto& dc = Dc();
    BB_SECTION(ResolveIndexBuffer);
    const auto& regs = Regs();

    // Figure out index type and size.
    const auto* fields = DrawFields(BbEngine::GxDrawState::Reader::ResolveIndexBuffer);
    const auto& index_buffer_type = fields ? fields->index_buffer_type : regs.index_buffer_type;
    const auto& index_base = fields ? fields->index_base_address : regs.index_base_address;
    const bool is_index16 = index_buffer_type.index_type == AmdGpu::IndexType::Index16;
    const vk::IndexType index_type = is_index16 ? vk::IndexType::eUint16 : vk::IndexType::eUint32;
    const u32 index_size = is_index16 ? sizeof(u16) : sizeof(u32);
    const VAddr index_address =
        index_base.Address<VAddr>() + index_offset * index_size;

    // Bind index buffer.
    const u32 index_buffer_size = regs.num_indices * index_size;
    if (buffer_handles != BbEngine::GxBufferHandles::Off && !buffer_handles_stopped && index_buffer_size &&
        !FrameCapture::Active()) {
        const VideoCore::Buffer* bound = nullptr;
        u64 bound_offset = 0;
        if (BindByHandle(false, dc.packet_index_handle, index_address, index_buffer_size, bound, bound_offset)) {
            dc.index_bind = {bound->Handle(), bound_offset, index_type};
            if (census) {
                CountIndexData(index_address, index_buffer_size, CensusPath(buffer_cache, bound),
                               buffer_cache.StructureGeneration(), true);
            }
            return;
        }
    }
    if (index_handle != BbEngine::GxIndexHandle::Off && !index_handle_stopped && index_buffer_size &&
        !FrameCapture::Active() && IndexByHandle(index_address, index_buffer_size, index_type)) {
        return;
    }
    if (whole_b.draw_carried && dc.packet_index_key && index_buffer_size && !census &&
        own_buffers_mode != BbEngine::Batch::On && !FrameCapture::Active()) [[unlikely]] {
        WholeIndexBind(index_address, index_buffer_size, index_type);
        return;
    }
    const bool own_tried = (own_buffers_mode == BbEngine::Batch::On ||
                            (census && own_buffers_mode != BbEngine::Batch::Off)) &&
                           index_buffer_size &&
                           BbEngine::GxObjects::SealingOn() && !FrameCapture::Active() &&
                           buffer_cache.MemoAllowed();
    if (own_tried && own_buffers_mode == BbEngine::Batch::On) {
        const VideoCore::Buffer* sealed = nullptr;
        u64 sealed_offset = 0;
        if (SealedLookup(index_address, index_buffer_size, sealed, sealed_offset)) {
            dc.index_bind = {sealed->Handle(), sealed_offset, index_type};
            if (census) {
                CountIndexData(index_address, index_buffer_size, BbEngine::VertexCensus::OtherPath,
                               buffer_cache.StructureGeneration(), own_tried);
            }
            return;
        }
    }
    const auto [buffer, offset] = BindVertexRange(dc.packet_index_key, index_address, index_buffer_size);
    if (census && index_buffer_size) {
        CountIndexData(index_address, index_buffer_size, CensusPath(buffer_cache, buffer),
                       buffer_cache.StructureGeneration(), own_tried);
    }
    dc.needs_barrier |= runtime.IsBufferAccessed(buffer, offset, index_buffer_size);
    dc.index_bind = {buffer->Handle(), offset, index_type};
}

void Rasterizer::ResetBindings(bool is_compute) {
    auto& dc = Dc();
    for (auto& image_id : dc.bound_images) {
        texture_cache.GetImage(image_id).binding = {};
    }
    for (const auto [buffer, offset, size, is_written] : dc.bound_buffers) {
        const auto dst_stage = is_compute ? vk::PipelineStageFlagBits2::eComputeShader
                                          : vk::PipelineStageFlagBits2::eAllGraphics;
        const auto write_flag =
            is_written ? vk::AccessFlagBits2::eShaderWrite : vk::AccessFlagBits2::eNone;
        runtime.AccessBuffer(buffer, offset, size, dst_stage,
                             vk::AccessFlagBits2::eShaderRead | write_flag);
    }
    dc.bound_images.clear();
    dc.bound_buffers.clear();
    dc.needs_barrier = false;
}

bool Rasterizer::IsComputeMetaClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Most of the time when a metadata is updated with a shader it gets cleared. It means
    // we can skip the whole dispatch and update the tracked state instead. Also, it is not
    // intended to be consumed and in such rare cases (e.g. HTile introspection, CRAA) we
    // will need its full emulation anyways.
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);

    // Assume if a shader reads metadata, it is a copy shader.
    for (const auto& desc : info.buffers) {
        const VAddr address = desc.GetSharp(info).base_address;
        if (!desc.IsSpecial() && !desc.is_written && texture_cache.IsMeta(address)) {
            return false;
        }
    }

    // Metadata surfaces are tiled and thus need address calculation to be written properly.
    // If a shader wants to encode HTILE, for example, from a depth image it will have to compute
    // proper tile address from dispatch invocation id. This address calculation contains an xor
    // operation so use it as a heuristic for metadata writes that are probably not clears.
    if (!info.has_bitwise_xor) {
        // Assume if a shader writes metadata without address calculation, it is a clear shader.
        for (const auto& desc : info.buffers) {
            const VAddr address = desc.GetSharp(info).base_address;
            if (!desc.IsSpecial() && desc.is_written && texture_cache.ClearMeta(address)) {
                // Assume all slices were updates
                LOG_TRACE(Render_Vulkan, "Metadata update skipped");
                return true;
            }
        }
    }
    return false;
}

bool Rasterizer::IsComputeImageCopy(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = CsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() != 2 || !info.images.empty()) {
        return false;
    }

    // Those 2 buffers must both be formatted. One must be source and another destination.
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (!desc0.is_formatted || !desc1.is_formatted || desc0.is_written == desc1.is_written) {
        return false;
    }

    // Buffers must have the same size and each thread of the dispatch must copy 1 dword of data
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    if (buf0.GetSize() != buf1.GetSize() || cs_pgm.dim_x != (buf0.GetSize() / 256)) {
        return false;
    }

    // Find images the buffer alias
    const auto image0_id = texture_cache.FindImageFromRange(buf0.base_address, buf0.GetSize());
    if (!image0_id) {
        return false;
    }
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image copy must be valid
    VideoCore::Image& image0 = texture_cache.GetImage(image0_id);
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image0.info.guest_size != image1.info.guest_size ||
        image0.info.pitch != image1.info.pitch || image0.info.guest_size != buf0.GetSize() ||
        image0.info.num_bits != image1.info.num_bits) {
        return false;
    }

    // Perform image copy
    VideoCore::Image& src_image = desc0.is_written ? image1 : image0;
    VideoCore::Image& dst_image = desc0.is_written ? image0 : image1;
    runtime.CopyColorAndDepth(&src_image, &dst_image);
    return true;
}

bool Rasterizer::IsComputeImageClear(const Pipeline* pipeline) {
    if (!pipeline->IsCompute()) {
        return false;
    }

    // Ensure shader only has 2 bound buffers
    const auto& cs_pgm = CsRegs();
    const auto& info = pipeline->GetStage(Shader::SwStage::Compute);
    if (cs_pgm.num_thread_x.full != 64 || info.buffers.size() != 2 || !info.images.empty()) {
        return false;
    }

    // From those 2 buffers, first must hold the clear vector and second the image being cleared
    const auto& desc0 = info.buffers[0];
    const auto& desc1 = info.buffers[1];
    if (desc0.is_formatted || !desc1.is_formatted || desc0.is_written || !desc1.is_written) {
        return false;
    }

    // First buffer must have size of vec4 and second the size of a single layer
    const AmdGpu::Buffer buf0 = desc0.GetSharp(info);
    const AmdGpu::Buffer buf1 = desc1.GetSharp(info);
    const u32 buf1_bpp = AmdGpu::NumBitsPerBlock(buf1.GetDataFmt());
    if (buf0.GetSize() != 16 || (cs_pgm.dim_x * 128ULL * (buf1_bpp / 8)) != buf1.GetSize()) {
        return false;
    }

    // Find image the buffer alias
    const auto image1_id =
        texture_cache.FindImageFromRange(buf1.base_address, buf1.GetSize(), false);
    if (!image1_id) {
        return false;
    }

    // Image clear must be valid
    VideoCore::Image& image1 = texture_cache.GetImage(image1_id);
    if (image1.info.guest_size != buf1.GetSize() || image1.info.num_bits != buf1_bpp ||
        image1.info.props.is_depth) {
        return false;
    }

    // Perform image clear
    const float* values = reinterpret_cast<float*>(buf0.base_address);
    const vk::ClearValue clear = {
        .color = {.float32 = std::array<float, 4>{values[0], values[1], values[2], values[3]}},
    };
    const VideoCore::SubresourceRange range = {
        .base =
            {
                .level = 0,
                .layer = 0,
            },
        .extent = image1.info.resources,
    };
    runtime.ClearImage(&image1, range, clear);
    return true;
}

namespace {
// bbport: BB_TRACE_SHADER=hash[,hash...] (diagnostics) — the buffers those shaders bind: address,
// size, written or read, where the data is (in place: the game's memory over PCIe on a discrete
// GPU; VRAM; partly), how often; printed every 5 s.
void TraceShaderBinding(const Shader::Info& stage, VAddr addr, u64 size, bool written,
                        const VideoCore::BufferCache& cache) {
    static const std::vector<u64> hashes = [] {
        std::vector<u64> out;
        const char* env = std::getenv("BB_TRACE_SHADER");
        for (const char* at = env; at && *at;) {
            char* end = nullptr;
            out.push_back(std::strtoull(at, &end, 16));
            at = end && *end == ',' ? end + 1 : nullptr;
        }
        return out;
    }();
    if (hashes.empty() || std::ranges::find(hashes, stage.pgm_hash) == hashes.end()) {
        return;
    }
    const bool in_place = cache.IsInPlace(addr, size);
    const bool any_in_place = cache.IsAnyInPlace(addr, size);
    struct Key {
        u64 hash, addr, size;
        bool written;
        auto operator<=>(const Key&) const = default;
    };
    struct Entry {
        u64 count = 0;
        int place = 0; // 0 VRAM, 1 in place, 2 partly
    };
    static std::mutex mutex;
    static std::map<Key, Entry> entries;
    static auto report = std::chrono::steady_clock::now();
    std::scoped_lock lk{mutex};
    auto& entry = entries[{stage.pgm_hash, addr, size, written}];
    ++entry.count;
    entry.place = in_place ? 1 : any_in_place ? 2 : 0;
    const auto now = std::chrono::steady_clock::now();
    if (now - report < std::chrono::seconds(5)) {
        return;
    }
    report = now;
    static constexpr const char* Places[] = {"VRAM", "in place", "partly in place"};
    for (const auto& [key, value] : entries) {
        std::printf("Shader %016llx binds %#llx+%#llx %s, %s, x%llu (uses_dma %d)\n",
                    (unsigned long long)key.hash, (unsigned long long)key.addr,
                    (unsigned long long)key.size, key.written ? "written" : "read",
                    Places[value.place], (unsigned long long)value.count, int(stage.uses_dma));
    }
    entries.clear();
}
} // namespace

void Rasterizer::BindBuffers(const Shader::Info& stage, const PreparedStage* prepared,
                             Shader::Backend::Bindings& binding,
                             Shader::PushData& push_data, u32& write_index) {
    auto& dc = Dc();
    BB_SECTION(BindBuffers);
    const u64 alignment = instance.StorageMinAlignment();
    const u64 uniform_alignment = std::max<u64>(instance.UniformMinAlignment(), alignment);
    static const u64 max_uniform_range =
        instance.GetPhysicalDevice().getProperties().limits.maxUniformBufferRange;
    for (u32 buffer_index = 0; buffer_index < stage.buffers.size(); ++buffer_index) {
        const auto& desc = stage.buffers[buffer_index];
        const RingBinding* ring = dc.num_ring_stages ? FindRingBinding(stage, buffer_index) : nullptr;
        if (ring) {
            // Copied by the GPU command thread into the constant ring (read-only).
            if (!desc.IsSpecial()) {
                if (ring->size == 864 && gbuffer_draw &&
                    memory->IsValidGpuMapping(ring->address, 0)) {
                    camera_motion->OnConstants(reinterpret_cast<const float*>(ring->address));
                }
                dc.push_data.AddOffset(binding.buffer, 0);
            }
            ubo_stats.ring += desc.is_uniform ? 1 : 0;
            const u64 ring_range = desc.is_uniform ? std::min<u64>(ring->size, max_uniform_range) : u64(ring->size);
            if (BbEngine::GxConstantHomes::IsRingHome(ring->offset)) {
                const auto [home_buffer, home_offset] = BindRingHome(*ring, desc.is_uniform ? uniform_alignment : alignment);
                dc.buffer_infos.emplace_back(home_buffer, home_offset, ring_range);
            } else {
                dc.buffer_infos.emplace_back(constant_ring->Handle(), ring->offset, ring_range);
            }
        } else if (desc.IsSpecial()) {
            if (desc.buffer_type == Shader::BufferType::GdsBuffer) {
                const auto* gds_buf = buffer_cache.GetGdsBuffer();
                dc.buffer_infos.emplace_back(gds_buf->Handle(), 0, gds_buf->SizeBytes());
                dc.needs_barrier |= runtime.IsBufferAccessed(gds_buf, 0, gds_buf->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                auto& vk_buffer = buffer_cache.GetStreamBuffer();
                const u32 ubo_size = stage.FlatUserData().size() * sizeof(u32);
                if (FrameCapture::Active()) {
                    FrameCapture::Buffer(stage.pgm_hash, binding.buffer, 0,
                                         stage.FlatUserData().data(), ubo_size);
                }
                const u64 start = stageb_counts ? __rdtsc() : 0;
                const u64 offset = vk_buffer.Copy(stage.FlatUserData().data(), ubo_size,
                                                  desc.is_uniform ? uniform_alignment : alignment);
                if (stageb_counts && dc.const_share) {
                    NoteConstUpload(*dc.const_share, BbEngine::StageBCounts::g_totals.share_b,
                                    stage.FlatUserData().data(), ubo_size, __rdtsc() - start);
                }
                dc.buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
            } else if (desc.buffer_type == Shader::BufferType::ClipPlanes) {
                // Permutations compiled without enabled planes never read the buffer, so the
                // declared binding is satisfied with a null descriptor instead of a copy.
                const auto* fields = DrawFields(BbEngine::GxDrawState::Reader::BindBuffers);
                const auto& clipper = fields ? fields->clipper_control : Regs().clipper_control;
                if (clipper.user_clip_plane_enable == 0) {
                    dc.buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
                } else {
                    auto& vk_buffer = buffer_cache.GetStreamBuffer();
                    std::array<float, AmdGpu::NUM_CLIP_PLANES * 4> planes{};
                    for (u32 i = 0; i < AmdGpu::NUM_CLIP_PLANES; ++i) {
                        const auto& plane = Regs().clip_user_data[i];
                        planes[i * 4 + 0] = std::bit_cast<float>(plane.data_x);
                        planes[i * 4 + 1] = std::bit_cast<float>(plane.data_y);
                        planes[i * 4 + 2] = std::bit_cast<float>(plane.data_z);
                        planes[i * 4 + 3] = std::bit_cast<float>(plane.data_w);
                    }
                    const u32 ubo_size = static_cast<u32>(sizeof(planes));
                    const u64 offset = vk_buffer.Copy(planes.data(), ubo_size, alignment);
                    dc.buffer_infos.emplace_back(vk_buffer.Handle(), offset, ubo_size);
                }
            } else if (desc.buffer_type == Shader::BufferType::BdaPagetable) {
                const auto* bda_buffer = buffer_cache.GetBdaPageTableBuffer();
                dc.buffer_infos.emplace_back(bda_buffer->Handle(), 0, bda_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::FaultBuffer) {
                const auto* fault_buffer = buffer_cache.GetFaultBuffer();
                dc.buffer_infos.emplace_back(fault_buffer->Handle(), 0, fault_buffer->SizeBytes());
            } else if (desc.buffer_type == Shader::BufferType::SharedMemory) {
                auto& lds_buffer = buffer_cache.GetStreamBuffer();
                const auto& cs_program = CsRegs();
                const auto lds_size = cs_program.SharedMemSize() * cs_program.NumWorkgroups();
                const auto [data, offset] = lds_buffer.Map(lds_size, alignment);
                std::memset(data, 0, lds_size);
                lds_buffer.Commit();
                dc.buffer_infos.emplace_back(lds_buffer.Handle(), offset, lds_size);
            } else {
                UNREACHABLE_MSG("Unexpected buffer type {}", u32(desc.buffer_type));
            }
        } else {
            const auto vsharp =
                prepared ? prepared->buffer_sharps[buffer_index] : desc.GetSharp(stage);
            if (vsharp.GetSize() == 864 && gbuffer_draw &&
                memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                camera_motion->OnConstants(reinterpret_cast<const float*>(vsharp.base_address));
            }
            // Object motion research: the vertex shader buffers of G-buffer draws.
            if (FrameCapture::Active() && gbuffer_draw && stage.sw_stage == Shader::SwStage::Vertex &&
                vsharp.base_address != 0 && memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                const auto* f = reinterpret_cast<const float*>(vsharp.base_address);
                char note[192];
                std::snprintf(note, sizeof(note),
                              "\n  gb vs %08x slot %u at %#llx size %u stride %u: %g %g %g %g",
                              u32(stage.pgm_hash), binding.buffer,
                              (unsigned long long)vsharp.base_address, u32(vsharp.GetSize()),
                              u32(vsharp.GetStride()), f[0], f[1], f[2], f[3]);
                FrameCapture::Note(note);
            }
            if (FrameCapture::Active() && vsharp.base_address != 0 && vsharp.GetSize() != 0 &&
                memory->IsValidGpuMapping(vsharp.base_address, 0)) {
                FrameCapture::Buffer(stage.pgm_hash, binding.buffer, vsharp.base_address,
                                     reinterpret_cast<const void*>(vsharp.base_address),
                                     memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize()));
            }
            const bool exact_base =
                desc.is_uniform && pipeline_cache.GetProfile().uniform_exact_base;
            if (vsharp.base_address == 0 || vsharp.GetSize() == 0) {
                dc.buffer_infos.emplace_back(VK_NULL_HANDLE, 0, VK_WHOLE_SIZE);
            } else if (exact_base && vsharp.base_address % uniform_alignment != 0 &&
                       !buffer_cache.IsRegionGpuModified(
                           vsharp.base_address,
                           memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize()))) {
                // bbport: a uniform buffer the shader reads from the V#'s first byte
                // (Profile::uniform_exact_base) that no uniform-aligned offset reaches, with
                // nothing of it written by the GPU: its bytes as the game wrote them, copied now
                // to an aligned place, as stage A copies the constant ring's.
                const u64 range = std::min<u64>(
                    memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize()), max_uniform_range);
                auto& stream = buffer_cache.GetStreamBuffer();
                const u64 start = stageb_counts ? __rdtsc() : 0;
                const auto [data, at] = stream.Map(range, uniform_alignment);
                ASSERT_MSG(data, "no stream buffer space for a uniform buffer copy");
                memory->CopySparseMemory(vsharp.base_address, data, range);
                stream.Commit();
                if (stageb_counts && dc.const_share) {
                    NoteConstUpload(*dc.const_share, BbEngine::StageBCounts::g_totals.share_b,
                                    GuestHashSource(vsharp.base_address, range), range, __rdtsc() - start);
                }
                dc.push_data.AddOffset(binding.buffer, 0);
                dc.buffer_infos.emplace_back(stream.Handle(), at, range);
                ++ubo_stats.staged;
            } else {
                const u64 size = memory->ClampRangeSize(vsharp.base_address, vsharp.GetSize());
                if (size != vsharp.GetSize()) {
                    LOG_ERROR(Render, "Clamped size from {} to {} for stage {:#x}",
                              vsharp.GetSize(), size, stage.pgm_hash);
                }
                u64 view_key = 0;
                if (!desc.is_written && !desc.is_formatted) {
                    for (u32 k = 0; k + 1 < dc.packet_view_keys.size(); k += 2) {
                        if (dc.packet_view_keys[k] == vsharp.base_address) {
                            view_key = dc.packet_view_keys[k + 1];
                            break;
                        }
                    }
                }
                const bool memo_read = !view_key && !desc.is_written && !desc.is_formatted &&
                                       vertex_memo_mode != BbEngine::Batch::Off && size != 0 &&
                                       buffer_cache.MemoAllowed();
                const auto [buffer, offset] =
                    view_key    ? BindByObject(view_key, vsharp.base_address, size)
                    : memo_read ? BindVertexMemo(vsharp.base_address, size)
                                : buffer_cache.ObtainBuffer(vsharp.base_address, size, desc.is_written,
                                                            desc.is_formatted);
                TraceShaderBinding(stage, vsharp.base_address, size, desc.is_written, buffer_cache);
                // bbport: a uniform buffer's offset follows the uniform alignment (64 on NVIDIA);
                // the shader adds the remainder (push data, at most 255 bytes).
                const u64 offset_aligned =
                    Common::AlignDown(offset, desc.is_uniform ? uniform_alignment : alignment);
                const u64 adjust = offset - offset_aligned;
                if (adjust % 4 != 0) {
                    LOG_WARNING(Render_Vulkan, "Buffer binding in shader {:#x} isn't dword aligned",
                                stage.pgm_hash);
                }
                if (exact_base && adjust != 0) {
                    // The same for bytes the GPU wrote: copied on the GPU, right before the draw,
                    // so they are what an in-place read would have seen.
                    const u64 range = std::min<u64>(size, max_uniform_range);
                    auto& stream = buffer_cache.GetStreamBuffer();
                    const auto at = stream.Reserve(range, uniform_alignment);
                    ASSERT_MSG(at, "no stream buffer space for a uniform buffer copy");
                    const vk::BufferCopy region{.srcOffset = offset, .dstOffset = *at, .size = range};
                    runtime.CopyBuffer(buffer, &stream, std::span{&region, 1});
                    dc.push_data.AddOffset(binding.buffer, 0);
                    dc.buffer_infos.emplace_back(stream.Handle(), *at, range);
                    dc.bound_buffers.emplace_back(&stream, *at, u32(range), false);
                    dc.needs_barrier = true;
                    ++ubo_stats.copied;
                } else {
                    if (desc.is_uniform) {
                        ++(adjust ? ubo_stats.offset : ubo_stats.in_place);
                    }
                    dc.push_data.AddOffset(binding.buffer, adjust);
                    dc.buffer_infos.emplace_back(buffer->Handle(), offset_aligned,
                                              desc.is_uniform ? std::min<u64>(size + adjust, max_uniform_range)
                                                              : size + adjust);
                    dc.bound_buffers.emplace_back(buffer, offset, size, desc.is_written);
                }
                if (desc.is_written) {
                    // Raw storage-buffer writes can also make an aliased cached image stale.
                    const VideoCore::InvalidateReason reason{"storage buffer"};
                    texture_cache.InvalidateMemoryFromGPU(vsharp.base_address, size);
                }
                dc.needs_barrier |= runtime.IsBufferAccessed(buffer, offset, size, desc.is_written);
            }
        }

        auto& set_write = dc.set_writes[write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = desc.is_uniform ? vk::DescriptorType::eUniformBuffer
                                                   : vk::DescriptorType::eStorageBuffer;
        set_write.pBufferInfo = &dc.buffer_infos.back();
        ++binding.buffer;
    }
}

Rasterizer::ImageDescCacheEntry& Rasterizer::CachedImageDescEntry(const AmdGpu::Image& sharp,
                                                                   const Shader::ImageResource& res,
                                                                   u64 hash) {
    auto& dc = Dc();
    std::array<u64, 4> key;
    std::memcpy(key.data(), &sharp, sizeof(key));
    const u32 flags = u32(res.is_written) | u32(res.is_depth) << 1 | u32(res.is_array) << 2;
    // Two-way set associative: a frame binds a few thousand distinct T#s.
    auto* set = &image_desc_cache[(hash % (image_desc_cache.size() / 2)) * 2];
    const auto matches = [&](const ImageDescCacheEntry& e) {
        return e.flags == flags && e.sharp == key;
    };
    const bool disabled = BbToggle::Disabled(BbToggle::ImageDescCache);
    ImageDescCacheEntry* slot = nullptr;
    if (!disabled && matches(set[0])) {
        slot = &set[0];
    } else if (!disabled && matches(set[1])) {
        slot = &set[1];
    } else {
        // Replace the least recently used way that no binding of this call points at.
        slot = set[0].last_use <= set[1].last_use ? &set[0] : &set[1];
        if (slot->pinned == bind_epoch) {
            slot = slot == &set[0] ? &set[1] : &set[0];
        }
        if (slot->pinned == bind_epoch) {
            slot = &dc.image_desc_overflow.emplace_back();
        }
    }
    slot->last_use = ++desc_use_counter;
    auto& entry = *slot;
    if (entry.flags != flags || entry.sharp != key ||
        BbToggle::Disabled(BbToggle::ImageDescCache)) {
        entry.desc = VideoCore::TextureCache::ImageDesc{sharp, res};
        entry.sharp = key;
        entry.flags = flags;
        entry.found_generation = ~0ULL;
        entry.found_exact = false;
        entry.view_memo = {};
    }
    return entry;
}

bool Rasterizer::MemoRevalidation() {
    static const bool on = [] {
        const char* env = std::getenv("BB_MEMO_REVALIDATE");
        return !(env && env[0] == '0');
    }();
    return on;
}

bool Rasterizer::LookupMemoized(ImageDescCacheEntry& entry, u64 generation) {
    if (entry.found_generation == generation) {
        return true;
    }
    // An image (un)registered since: an exact match still registered is what FindImage would
    // find again (TextureCache::IsExactMatch).
    if (!entry.found_exact || entry.found_generation == ~0ULL || !MemoRevalidation() ||
        !texture_cache.IsRegisteredImage(entry.found_id, entry.found_uid)) {
        return false;
    }
    entry.found_generation = generation;
    // A view memoized behind a depth redirect: that image may have been replaced in its slot.
    if (entry.view_memo.image_id != entry.found_id) {
        entry.view_memo = {};
    }
    ++texture_lookups_revalidated;
    return true;
}

void Rasterizer::ReportSlowTextureBind(const Shader::Info& stage, u64 start,
                                       std::span<const u64> pass1, std::span<const u64> pass2) {
    auto& dc = Dc();
    static const double cycles_per_us = [] {
        const auto t0 = std::chrono::steady_clock::now();
        const u64 c0 = __rdtsc();
        while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(10)) {
        }
        const double us =
            std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
        return double(__rdtsc() - c0) / us;
    }();
    static u32 reports = 0;
    const double total_us = double(pass2.back() - start) / cycles_per_us;
    if (total_us < 300.0 || reports >= 30) {
        return;
    }
    ++reports;
    std::printf("Slow texture bind %u: %s %016llx %.0f us, %zu textures, %zu bindings; first pass us:",
                reports, stage.sw_stage == Shader::SwStage::Compute ? "cs" : "gfx",
                static_cast<unsigned long long>(stage.pgm_hash), total_us, stage.images.size(),
                dc.image_bindings.size());
    for (size_t i = 0; i + 1 < pass1.size(); ++i) {
        std::printf(" %.0f", double(pass1[i + 1] - pass1[i]) / cycles_per_us);
    }
    std::printf("\n");
    for (size_t b = 0; b < dc.image_bindings.size() && b + 1 < pass2.size(); ++b) {
        const double us = double(pass2[b + 1] - pass2[b]) / cycles_per_us;
        const auto& [id, desc] = dc.image_bindings[b];
        if (!id) {
            std::printf("  binding %zu: %.0f us, null\n", b, us);
            continue;
        }
        const auto& image = texture_cache.GetImage(id);
        std::printf("  binding %zu: %.0f us; image %u %s %ux%u mips %u layers %u tile %u at %#llx "
                    "size %u, flags %#x, %s, %s\n",
                    b, us, id.index, vk::to_string(image.info.pixel_format).c_str(),
                    image.info.size.width, image.info.size.height, image.info.resources.levels,
                    image.info.resources.layers, static_cast<u32>(image.info.tile_mode),
                    static_cast<unsigned long long>(image.info.guest_address), image.info.guest_size,
                    static_cast<u32>(image.flags),
                    desc->type == VideoCore::TextureCache::BindingType::Storage ? "storage" : "sampled",
                    image.info.props.is_depth ? "depth" : "color");
    }
    std::fflush(stdout);
}

/// bbport BB_PROXY_TRACE=1 (diagnostics): the first read of each shader and image through a
/// reduced scene proxy, with the shader's sampler filters (0 point, 1 bilinear, 2 aniso point,
/// 3 aniso linear) and the pass reading it (graphics: known once the pass begins, so the reads
/// wait for FlushProxyReads): a point-filtered read of a proxy by a pass at the native size is
/// a nearest-neighbour upscale.
static bool ProxyTraceOn() {
    static const bool on = [] {
        const char* env = std::getenv("BB_PROXY_TRACE");
        return env && env[0] == '1';
    }();
    return on;
}
struct PendingProxyRead {
    u64 shader;
    VAddr image;
    std::string text;
};
// Only the draw recording thread binds proxies (never the texture helper). Not thread_local:
// that broke the link of Shader::Info's thread-local snapshots (clang, MinGW).
static std::vector<PendingProxyRead> pending_proxy_reads;

/// kind: 0 compute, 1 reduced pass, 2 native pass (each printed once per shader and image).
static void PrintProxyRead(u64 shader, VAddr image, int kind, const std::string& text,
                           const std::string& pass) {
    static std::mutex mutex;
    static std::vector<std::tuple<u64, VAddr, int>> seen;
    std::scoped_lock lock{mutex};
    const auto key = std::make_tuple(shader, image, kind);
    if (seen.size() >= 400 || std::find(seen.begin(), seen.end(), key) != seen.end()) {
        return;
    }
    seen.push_back(key);
    std::printf("Proxy read: %s; %s\n", text.c_str(), pass.c_str());
}

static void TraceProxyRead(const Shader::Info& stage, const VideoCore::Image& image,
                           SceneResolution::Size proxy) {
    if (!ProxyTraceOn()) {
        return;
    }
    std::string filters;
    bool point = false;
    for (const auto& sampler : stage.samplers) {
        const auto sharp = sampler.GetSharp(stage);
        const u32 mag = u32(sharp.xy_mag_filter.Value()), min = u32(sharp.xy_min_filter.Value());
        filters += fmt::format(" {}/{}", mag, min);
        point |= mag == u32(AmdGpu::Filter::Point) || mag == u32(AmdGpu::Filter::AnisoPoint);
    }
    const bool compute = stage.sw_stage == Shader::SwStage::Compute;
    std::string text = fmt::format("{} {:016x} {} {}x{} from a {}x{} proxy, sampler mag/min:{}{}",
                                   compute ? "cs" : "gfx", stage.pgm_hash,
                                   vk::to_string(image.info.pixel_format), image.info.size.width,
                                   image.info.size.height, proxy.width, proxy.height, filters,
                                   point ? " POINT" : "");
    if (compute) {
        PrintProxyRead(stage.pgm_hash, image.info.guest_address, 0, text, "compute (native size)");
    } else {
        pending_proxy_reads.push_back({stage.pgm_hash, image.info.guest_address, std::move(text)});
    }
}

/// The pass of the graphics reads noted since the last call has begun.
static void FlushProxyReads(bool reduced, const VideoCore::Image* target) {
    if (pending_proxy_reads.empty()) {
        return;
    }
    const std::string pass =
        target ? fmt::format("pass {} {}x{}", reduced ? "reduced" : "NATIVE",
                             target->info.size.width, target->info.size.height)
               : std::string{reduced ? "pass reduced" : "pass NATIVE"};
    for (const auto& read : pending_proxy_reads) {
        PrintProxyRead(read.shader, read.image, reduced ? 1 : 2, read.text, pass);
    }
    pending_proxy_reads.clear();
}

void Rasterizer::BindTextures(const Shader::Info& stage, const PreparedStage* prepared,
                              Shader::Backend::Bindings& binding, u32& write_index,
                              bool& barrier, bool on_helper) {
    auto& dc = Dc();
    BB_SECTION(BindTextures);
    static const bool empty_fast = [] {
        const char* env = std::getenv("LANTERN_EMPTY_TEXTURE_STAGES");
        return !(env && env[0] == '0');
    }();
    if (empty_fast && stage.images.empty()) {
        if (!on_helper) {
            ++texture_set_skip[1];
        }
        BindSamplers(stage, prepared, binding, write_index, false);
        return;
    }
    const u32 first_image_idx = dc.image_infos.size();
    TextureSet* set_slot = nullptr;
    // bbport: a stage the draw-preparation workers did not reach reads its T#s and their
    // description hashes here, as PrepareResources does, so it can take the memoized texture set
    // too: in heavy scenes ~40% of draws were unprepared and their full lookups were two thirds of
    // texture binding. BB_LOCAL_TEXTURE_SETS=0: the full lookup for them, as before.
    static const bool local_sets = [] {
        const char* env = std::getenv("BB_LOCAL_TEXTURE_SETS");
        return !(env && env[0] == '0');
    }();
    PreparedStage local{};
    std::array<AmdGpu::Image, TextureSet::MaxImages> local_sharps;
    std::array<u64, TextureSet::MaxImages> local_hashes;
    const PreparedStage* images = prepared;
    if (!prepared && !on_helper && local_sets && !stage.images.empty() &&
        stage.images.size() <= TextureSet::MaxImages) {
        for (u32 i = 0; i < stage.images.size(); ++i) {
            local_sharps[i] = stage.images[i].GetSharp(stage);
            local_hashes[i] = ImageDescHash(local_sharps[i], stage.images[i]);
        }
        local.image_sharps = local_sharps.data();
        local.image_hashes = local_hashes.data();
        local.num_images = static_cast<u32>(stage.images.size());
        images = &local;
    }
    namespace Bind = BbEngine::GxTextureBind;
    const Bind::Mode object_mode = TextureObjectMode(stage, images, on_helper);
    bool objects_judged = false;
    if (object_mode != Bind::Off) {
        auto& judged = texture_object_judged;
        judged.start = object_mode == Bind::Compare ? __rdtsc() : 0;
        objects_judged = JudgeTextureObjects(stage, *images, judged);
        if (objects_judged && object_mode == Bind::On) {
            ApplyTextureObjects(stage, judged);
            CompareTextureViews(stage, first_image_idx);
            for (u32 i = 0; i < stage.images.size(); ++i) {
                auto& set_write = dc.set_writes[write_index++];
                set_write.dstSet = VK_NULL_HANDLE;
                set_write.dstBinding = binding.unified++;
                set_write.dstArrayElement = 0;
                set_write.descriptorCount = 1;
                set_write.descriptorType = vk::DescriptorType::eSampledImage;
                set_write.pImageInfo = &dc.image_infos[first_image_idx + i];
            }
            BindSamplers(stage, prepared, binding, write_index, false);
            return;
        }
        texture_object_collect = true;
        for (u32 i = 0; i < stage.images.size(); ++i) {
            texture_object_facts[i].filled = false;
        }
    }
    const auto finish_objects = [&] {
        if (object_mode == Bind::Off) {
            return;
        }
        texture_object_collect = false;
        CompareTextureViews(stage, first_image_idx);
        if (objects_judged) {
            CompareTextureObjects(stage, *images, first_image_idx, texture_object_judged);
        }
        SettleTextureObjects(stage, *images);
    };
    if (!on_helper && BindTexturesFromSet(stage, images, first_image_idx, barrier, set_slot)) {
        finish_objects();
        // Descriptor writes: one per image (no mip arrays in a memoized set).
        for (u32 i = 0; i < stage.images.size(); ++i) {
            auto& set_write = dc.set_writes[write_index++];
            set_write.dstSet = VK_NULL_HANDLE;
            set_write.dstBinding = binding.unified++;
            set_write.dstArrayElement = 0;
            set_write.descriptorCount = 1;
            set_write.descriptorType = vk::DescriptorType::eSampledImage;
            set_write.pImageInfo = &dc.image_infos[first_image_idx + i];
        }
        BindSamplers(stage, prepared, binding, write_index, false);
        return;
    }
    BB_SECTION(TexFull);
    BbEngine::DispatchCensus::Row* const census_row = on_helper ? nullptr : dc.dispatch_row;
    BbSections::Scope empty_scope{stage.images.empty() ? BbSections::TexFullEmpty : BbSections::Count};
    BbSections::KeyScope full_by_shader{BbSections::tex_full_by_shader, stage.pgm_hash};
    if (!stage.images.empty()) {
        empty_scope.start = 0;
    } else {
        full_by_shader.start = 0;
    }
    dc.image_bindings.clear();
    dc.image_binding_entries.clear();
    dc.image_desc_overflow.clear();
    dc.image_desc_storage.clear();
    ++bind_epoch;
    bool ui_replaced = false; ///< a 4K menus replacement is bound (SmoothUiSampler)
    bool ui_other = false;    ///< and a sampled image that isn't one
    // To emulate storing to explicit mip levels, build a descriptor array with each mip level.
    boost::container::small_vector<u32, 8> image_descriptor_array_sizes;
    // TextureSetMemo: what this call resolves, to remember when the set qualifies.
    std::array<TextureSetEntry, TextureSet::MaxImages> resolved{};
    std::array<u64, TextureSet::MaxImages> resolved_uids{};
    bool set_ok = set_slot != nullptr;
    // Every lookup an exact match without a depth redirect, every null descriptor a null T#
    // (TextureSet::exact).
    bool set_exact = set_ok;
    const auto note_found = [&](u32 binding_index, VideoCore::ImageId found, u64 uid,
                                bool exact) {
        if (binding_index < resolved.size()) {
            resolved[binding_index].found = found;
            resolved_uids[binding_index] = uid;
        }
        if (texture_object_collect && binding_index < texture_object_facts.size()) {
            texture_object_facts[binding_index].exact = exact;
        }
        set_exact &= exact;
    };
    // SampleSceneProxies: bindings that may read a reduced scene proxy instead of the native
    // image (normalized sampling only; see Shader::ImageResource::needs_native).
    boost::container::small_vector<bool, 16> binding_proxy_ok;
    const bool sample_proxies = !BbToggle::Disabled(BbToggle::SampleSceneProxies) &&
                                !on_helper && scene_targets->Reduced() &&
                                !PointReadsNative(stage, prepared);
    // bbport BB_SECTIONS: a full lookup over 0.3 ms is reported (the first 30) with the time of
    // each texture in both passes, to see which image and which step costs it.
    const bool time_slow = BbSections::Enabled() && BbSections::recording_thread &&
                           !stage.images.empty();
    boost::container::small_vector<u64, 24> pass1_stamps, pass2_stamps;
    const u64 full_start = time_slow ? __rdtsc() : 0;

    for (u32 image_index = 0; image_index < stage.images.size(); ++image_index) {
        if (time_slow) {
            pass1_stamps.push_back(__rdtsc());
        }
        const auto& image_desc = stage.images[image_index];
        const auto tsharp =
            images ? images->image_sharps[image_index] : image_desc.GetSharp(stage);
        // bbport: a hash lookup per texture per draw for a diagnostic only.
        static const bool warn_meta = std::getenv("BB_WARN_META_TEXTURE") != nullptr;
        if (warn_meta && texture_cache.IsMeta(tsharp.Address())) {
            LOG_WARNING(Render_Vulkan, "Unexpected metadata read by a shader (texture)");
        }

        const auto data_fmt = tsharp.GetDataFmt();
        const auto num_fmt = tsharp.GetNumberFmt();
        if (tsharp.Address() == 0 || data_fmt == AmdGpu::DataFormat::FormatInvalid) {
            dc.image_bindings.emplace_back(VideoCore::ImageId{}, &dc.image_desc_storage.emplace_back());
            dc.image_binding_entries.push_back(nullptr);
            binding_proxy_ok.push_back(false);
            image_descriptor_array_sizes.push_back(1);
            continue;
        }

        if (!memory->IsValidGpuMapping(tsharp.Address(), 0) ||
            !IsKnownFormat(data_fmt, num_fmt)) {
            LOG_WARNING(Render_Vulkan,
                        "Rejecting invalid T# address={:#x}, pitch={}, width={}, "
                        "data_format={}, num_format={}",
                        tsharp.Address(), tsharp.pitch, tsharp.width, static_cast<u32>(data_fmt),
                        static_cast<u32>(num_fmt));
            set_exact = false; // may resolve once the memory is mapped
            dc.image_bindings.emplace_back(VideoCore::ImageId{}, &dc.image_desc_storage.emplace_back());
            dc.image_binding_entries.push_back(nullptr);
            binding_proxy_ok.push_back(false);
            image_descriptor_array_sizes.push_back(1);
            continue;
        }

        const Shader::MipStorageFallbackMode mip_fallback_mode = image_desc.mip_fallback_mode;
        // Same as image_desc.NumBindings(stage), without fetching the T# again.
        const u32 num_bindings =
            mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex
                ? static_cast<u32>(tsharp.last_level - tsharp.base_level + 1)
                : 1u;
        const bool proxy_candidate = sample_proxies && num_bindings == 1 &&
                                     !image_desc.needs_native && !image_desc.is_written &&
                                     mip_fallback_mode == Shader::MipStorageFallbackMode::None;

        auto& desc_entry =
            images ? CachedImageDescEntry(tsharp, image_desc, images->image_hashes[image_index])
                   : CachedImageDescEntry(tsharp, image_desc);
        // BB_SCENE_DEBUG: proxied scene targets this binding reads at the native size, and why.
        const auto debug_native = [&](const VideoCore::Image& image) {
            if (!scene_debug_frame || proxy_candidate || !image.scene_proxy) return;
            std::printf("Scene native read: %s %016llx %s %ux%u needs_native %d written %d "
                        "bindings %u mip_fallback %d\n",
                        stage.sw_stage == Shader::SwStage::Compute ? "cs" : "gfx",
                        (unsigned long long)stage.pgm_hash,
                        vk::to_string(image.info.pixel_format).c_str(), image.info.size.width,
                        image.info.size.height, int(image_desc.needs_native),
                        int(image_desc.is_written), num_bindings, int(mip_fallback_mode));
        };
        if (census_row) [[unlikely]] {
            ++census_row->images;
            census_row->storage += image_desc.is_written;
        }
        for (auto i = 0; i < num_bindings; i++) {
            // bbport: a plain binding (no mip override) of the same T# resolves to the same image
            // while no image was registered or unregistered.
            const bool memoizable = mip_fallback_mode == Shader::MipStorageFallbackMode::None &&
                                    !BbToggle::Disabled(BbToggle::TextureBindingMemo);
            const u64 memo_generation = texture_cache.RegistryGeneration();
            const bool memo_same = desc_entry.found_generation == memo_generation;
            const bool memo_first = desc_entry.found_generation == ~0ULL;
            const bool memo_served = memoizable && LookupMemoized(desc_entry, memo_generation);
            if (census_row) [[unlikely]] {
                namespace Census = BbEngine::DispatchCensus;
                const bool registered = memoizable && !memo_served && !memo_first &&
                                        texture_cache.IsRegisteredImage(desc_entry.found_id, desc_entry.found_uid);
                ++census_row->memo[Census::MemoOf({memoizable, memo_same, memo_served, memo_first, registered})];
            }
            namespace DispatchBind = BbEngine::GxDispatchBind;
            DispatchBind::Action by_object = DispatchBind::Action::Lookup;
            bool dispatch_captured = false;
            if (dispatch_bind != DispatchBind::Off && !on_helper && stage.sw_stage == Shader::SwStage::Compute) [[unlikely]] {
                if (memo_served) {
                    ++dispatch_bind_counts.paths[u32(DispatchBind::Path::Memo)];
                    if (BbEngine::ProofCapture::On()) [[unlikely]] {
                        DispatchBind::Facts memo;
                        memo.mode = BbEngine::ProofBox::Live(dispatch_bind);
                        memo.compute = true;
                        memo.memoizable = memoizable;
                        memo.memo_served = true;
                        CaptureDispatch(memo, false, 0, 0, 0, 0);
                    }
                } else {
                    by_object = DispatchByObject(desc_entry, memoizable, memo_first);
                    dispatch_captured = BbEngine::ProofCapture::On();
                }
            }
            const VideoCore::ImageId check_id = desc_entry.found_id;
            const u64 check_uid = desc_entry.found_uid;
            if (memo_served || by_object == DispatchBind::Action::Serve) {
                desc_entry.pinned = bind_epoch;
                note_found(static_cast<u32>(dc.image_bindings.size()), desc_entry.found_id,
                           desc_entry.found_uid, desc_entry.found_exact);
                auto& [image_id, _] =
                    dc.image_bindings.emplace_back(desc_entry.found_id, &desc_entry.found_desc);
                dc.image_binding_entries.push_back(&desc_entry);
                binding_proxy_ok.push_back(proxy_candidate);
                texture_cache.MarkFound(image_id);
                if (census_row) [[unlikely]] {
                    NoteDispatchHeld(*census_row, image_id);
                }
                auto* image = &texture_cache.GetImage(image_id);
                if (auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
                    image_id = depth_image_id;
                    image = &texture_cache.GetImage(image_id);
                    set_exact = false;
                }
                debug_native(*image);
                if (image->binding.is_bound) {
                    image->binding.force_general |= image_desc.is_written;
                    if (image_desc.is_written) BbEngine::GxTextureViews::Moved(image->view_entry);
                }
                image->binding.is_bound = 1u;
                continue;
            }
            auto& desc = dc.image_desc_storage.emplace_back(desc_entry.desc);
            auto& [image_id, _] = dc.image_bindings.emplace_back(VideoCore::ImageId{}, &desc);
            dc.image_binding_entries.push_back(nullptr);
            binding_proxy_ok.push_back(proxy_candidate);

            if (mip_fallback_mode == Shader::MipStorageFallbackMode::ConstantIndex) {
                ASSERT(num_bindings == 1);
                desc.view_info.range.base.level += image_desc.constant_mip_index;
                desc.view_info.range.extent.levels = 1;
            } else if (mip_fallback_mode == Shader::MipStorageFallbackMode::DynamicIndex) {
                desc.view_info.range.base.level += i;
                desc.view_info.range.extent.levels = 1;
            }

            const u64 generation = texture_cache.RegistryGeneration();
            const u32 binding_index = static_cast<u32>(dc.image_bindings.size() - 1);
            const u64 find_start = census_row ? __rdtsc() : 0;
            image_id = texture_cache.FindImage(desc);
            if (census_row) [[unlikely]] {
                census_row->cycles[BbEngine::DispatchCensus::FindImage] += __rdtsc() - find_start;
                NoteDispatchHeld(*census_row, image_id);
            }
            // FindImage moved no view into another image's mips or layers, and found the
            // registered image of exactly this description.
            const bool exact = mip_fallback_mode == Shader::MipStorageFallbackMode::None &&
                               desc.view_info.range == desc_entry.desc.view_info.range &&
                               texture_cache.IsExactMatch(image_id, desc.info);
            const u64 uid = texture_cache.ImageUid(image_id);
            if (by_object == DispatchBind::Action::Check) [[unlikely]] {
                DispatchBindChecked(check_id, check_uid, image_id, uid, tsharp.Address());
            }
            if (dispatch_captured) [[unlikely]] {
                CaptureDispatch(g_dispatch_facts, true, check_id.index, check_uid, image_id.index, uid);
            }
            if (mip_fallback_mode == Shader::MipStorageFallbackMode::None &&
                generation == texture_cache.RegistryGeneration() &&
                desc_entry.pinned != bind_epoch) {
                desc_entry.found_generation = generation;
                desc_entry.found_id = image_id;
                desc_entry.found_desc = desc;
                desc_entry.found_exact = exact;
                desc_entry.found_uid = uid;
                desc_entry.view_memo = {};
            }
            note_found(binding_index, image_id, uid, exact);
            auto* image = &texture_cache.GetImage(image_id);
            if (auto depth_image_id = texture_cache.GetAssociatedDepth(*image)) {
                // If this image has an associated depth image, it's a stencil attachment.
                // Redirect the access to the actual depth-stencil buffer.
                image_id = depth_image_id;
                image = &texture_cache.GetImage(image_id);
                set_exact = false;
            }
            debug_native(*image);
            if (image->binding.is_bound) {
                // The image is already bound. In case if it is about to be used as storage we
                // need to force general layout on it.
                image->binding.force_general |= image_desc.is_written;
                if (image_desc.is_written) BbEngine::GxTextureViews::Moved(image->view_entry);
            }
            image->binding.is_bound = 1u;
        }

        image_descriptor_array_sizes.push_back(num_bindings);
    }

    if (time_slow) {
        pass1_stamps.push_back(__rdtsc());
    }
    // Second pass to re-bind images that were updated after binding
    for (u32 binding_index = 0; binding_index < dc.image_bindings.size(); ++binding_index) {
        if (time_slow) {
            pass2_stamps.push_back(__rdtsc());
        }
        auto& [image_id, desc_ptr] = dc.image_bindings[binding_index];
        auto* memo_entry = dc.image_binding_entries[binding_index];
        const auto& desc = *desc_ptr;
        bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        TextureObjectFacts* facts = texture_object_collect && binding_index < texture_object_facts.size()
                                        ? &texture_object_facts[binding_index]
                                        : nullptr;
        if (facts) {
            facts->filled = true;
            facts->id = {};
        }
        if (!image_id) {
            dc.image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        } else {
            bool rebound = false;
            if (auto& old_image = texture_cache.GetImage(image_id);
                old_image.binding.needs_rebind) {
                old_image.binding = {};
                auto& rebind_desc = dc.image_desc_storage.emplace_back(desc);
                desc_ptr = &rebind_desc;
                image_id = texture_cache.FindImage(rebind_desc);
                memo_entry = nullptr;
                set_ok = false;
                rebound = true;
            }

            dc.bound_images.emplace_back(image_id);

            auto& image = texture_cache.GetImage(image_id);
            const u64 view_start = census_row ? __rdtsc() : 0;
            auto& image_view = texture_cache.FindTexture(
                image_id, desc, memo_entry ? &memo_entry->view_memo : nullptr, !on_helper);
            if (census_row) [[unlikely]] {
                census_row->cycles[BbEngine::DispatchCensus::FindView] += __rdtsc() - view_start;
            }
            const auto binding = image.binding;
            if (facts) {
                facts->id = image_id;
                facts->exact = facts->exact && !rebound;
                facts->depth_redirect = binding_index < resolved.size() && resolved[binding_index].found != image_id;
                facts->storage = is_storage;
                facts->target = binding.is_target;
                facts->force_general = binding.force_general;
                facts->proxy = false;
                facts->ui = false;
                facts->range = desc.view_info.range;
                facts->view = vk::ImageView{};
                facts->own_view = vk::ImageView{};
            }

            // bbport: a proxied scene image sampled with normalized coordinates reads the proxy:
            // no resample to the native size (the native image is not touched).
            if (binding_proxy_ok[binding_index] && !is_storage && !binding.force_general &&
                !binding.is_target &&
                !(upscaler->Enabled() && upscaler->RedirectsSampled(image_id))) {
                if (const auto proxy = scene_targets->SampleProxy(image, desc.view_info)) {
                    TraceProxyRead(stage, image, scene_targets->ProxySize(image));
                    image.usage.texture = 1u;
                    dc.image_infos.emplace_back(VK_NULL_HANDLE, proxy->view, proxy->layout);
                    if (set_ok && binding_index < resolved.size()) {
                        resolved[binding_index] = {image_id, resolved[binding_index].found,
                                                   proxy->view, image.backing,
                                                   desc.view_info.range, true};
                    }
                    ++proxy_samples;
                    if (facts) {
                        facts->proxy = true;
                    }
                    continue;
                }
            }
            if (image.ui_key && !is_storage && !binding.force_general && !binding.is_target) {
                if (VideoCore::Image* ui = texture_cache.UiReplacement(image)) {
                    barrier |= runtime.Transit(ui, vk::ImageLayout::eShaderReadOnlyOptimal,
                                               vk::PipelineStageFlagBits2::eAllCommands,
                                               vk::AccessFlagBits2::eShaderRead);
                    VideoCore::ImageViewInfo ui_view = desc.view_info;
                    ui_view.format = ui->info.pixel_format;
                    ui_view.type = AmdGpu::ImageType::Color2D;
                    ui_view.range = {};
                    ui_view.range.extent.levels = ui->info.resources.levels;
                    auto& view = ui->FindView(ui_view, false);
                    image.usage.texture = 1u;
                    dc.image_infos.emplace_back(VK_NULL_HANDLE, *view.image_view, ui->backing->state.layout);
                    set_ok = false;
                    ui_replaced = true;
                    if (facts) {
                        facts->ui = true;
                    }
                    continue;
                }
            }
            if (!is_storage && !binding.force_general && !binding.is_target) {
                if (VideoCore::Image* region = texture_cache.RegionReplacement(image_id, desc)) {
                    barrier |= runtime.Transit(region, vk::ImageLayout::eShaderReadOnlyOptimal,
                                               vk::PipelineStageFlagBits2::eAllCommands,
                                               vk::AccessFlagBits2::eShaderRead);
                    VideoCore::ImageViewInfo region_view = desc.view_info;
                    region_view.range = {};
                    region_view.range.extent.levels = 1;
                    region_view.range.extent.layers = 1;
                    auto& view = region->FindView(region_view, false);
                    image.usage.texture = 1u;
                    ui_other = true;
                    dc.image_infos.emplace_back(VK_NULL_HANDLE, *view.image_view, region->backing->state.layout);
                    set_ok = false;
                    if (facts) {
                        facts->own_view = *view.image_view;
                        facts->view = *view.image_view;
                        facts->layout = region->backing->state.layout;
                    }
                    continue;
                }
            }
            // The image is either bound as storage in a separate descriptor or bound as render
            // target in feedback loop. Depth images are excluded because they can't be bound as
            // storage and feedback loop doesn't make sense for them
            const u64 transit_start = census_row ? __rdtsc() : 0;
            if ((binding.force_general || binding.is_target) && !image.info.props.is_depth) {
                if (instance.IsAttachmentFeedbackLoopLayoutSupported() && image.binding.is_target) {
                    barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT,
                        vk::PipelineStageFlagBits2::eAllGraphics, vk::AccessFlagBits2::eShaderRead);
                } else {
                    barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite);
                }
            } else {
                if (is_storage) {
                    barrier |= runtime.Transit(
                        &image, vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                        desc.view_info.range);
                } else {
                    const auto new_layout = image.info.props.is_depth
                                                ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                                : vk::ImageLayout::eShaderReadOnlyOptimal;
                    barrier |= runtime.Transit(
                        &image, new_layout, vk::PipelineStageFlagBits2::eAllCommands,
                        vk::AccessFlagBits2::eShaderRead, desc.view_info.range);
                }
            }
            if (census_row) [[unlikely]] {
                census_row->cycles[BbEngine::DispatchCensus::Transit] += __rdtsc() - transit_start;
            }
            image.usage.storage |= is_storage;
            image.usage.texture |= !is_storage;
            ui_other |= !is_storage;
            if (FrameCapture::Active()) {
                FrameCapture::Sampled(image.info, is_storage);
            }

            vk::ImageView view = *image_view.image_view;
            vk::ImageLayout layout = image.backing->state.layout;
            if (upscaler->Enabled()) {
                // bbport: the display pass reads the upscaled frame (scaled presets).
                upscaler->RedirectSampled(image_id, image_view.info, view, layout);
            }
            dc.image_infos.emplace_back(VK_NULL_HANDLE, view, layout);
            if (facts) {
                facts->own_view = *image_view.image_view;
                facts->view = view;
                facts->layout = layout;
            }
            if (set_ok && binding_index < resolved.size()) {
                resolved[binding_index] = {image_id, resolved[binding_index].found,
                                           *image_view.image_view, image.backing,
                                           desc.view_info.range};
                set_ok = !is_storage && !binding.force_general && !binding.is_target;
            }
        }
    }
    if (time_slow) {
        pass2_stamps.push_back(__rdtsc());
        ReportSlowTextureBind(stage, full_start, {pass1_stamps.data(), pass1_stamps.size()},
                              {pass2_stamps.data(), pass2_stamps.size()});
    }
    if (set_ok && dc.image_bindings.size() == stage.images.size()) {
        // Remember the set: the same T#s resolve the same way while no image is (un)registered,
        // and with exact matches while their images stay registered (RevalidateTextureSet).
        set_slot->generation = texture_cache.RegistryGeneration();
        set_slot->scene_generation = scene_targets->Generation();
        set_slot->count = static_cast<u32>(stage.images.size());
        set_slot->exact = set_exact;
        std::copy_n(resolved.begin(), set_slot->count, set_slot->entries.begin());
        std::copy_n(resolved_uids.begin(), set_slot->count, set_slot->found_uids.begin());
        set_slot->held_mask = stageb_counts ? HeldMask(*set_slot) : 0;
    } else if (set_slot) {
        set_slot->key = 0;
    }

    u32 image_info_idx = first_image_idx;
    u32 image_binding_idx = 0;
    for (u32 array_size : image_descriptor_array_sizes) {
        const auto& desc = *dc.image_bindings[image_binding_idx].second;
        const bool is_storage = desc.type == VideoCore::TextureCache::BindingType::Storage;
        auto& set_write = dc.set_writes[write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = array_size;
        set_write.descriptorType =
            is_storage ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage;
        set_write.pImageInfo = &dc.image_infos[image_info_idx];

        image_info_idx += array_size;
        image_binding_idx += array_size;
        binding.unified += array_size;
    }

    finish_objects();
    // The samplers aren't tied to the images here: with another image bound, its sampler may be
    // the one changed, so the replacement is then sampled as the game's own textures are.
    BindSamplers(stage, prepared, binding, write_index, ui_replaced && !ui_other);
}

// bbport: the PS4 build samples most scene textures with little or no anisotropic filtering.
// Behind the temporal upscaler the output shows the detail of the output's mip level, and
// surfaces seen at a grazing angle (stairs, floors, walls along the view) stay blurred.
// Mipmapped linear samplers of graphics draws get BB_ANISO (16; 0 = the game's) times.
void Rasterizer::ForceAnisotropy(AmdGpu::Sampler& sharp, bool is_depth) const {
    auto& dc = Dc();
    if (!is_depth && !dc.pipeline_is_compute) {
        // The game's filters, once per kind: min filter, mip filter, ratio.
        static std::atomic<u64> seen{0};
        const u32 kind = u32(sharp.xy_min_filter.Value()) * 3 * 5 + u32(sharp.mip_filter.Value()) * 5 +
                         u32(sharp.max_aniso.Value());
        // A plain load first: the locked read-modify-write ran for every sampler of every draw.
        if (kind < 64 && !(seen.load(std::memory_order_relaxed) & (1ull << kind)) &&
            !(seen.fetch_or(1ull << kind) & (1ull << kind))) {
            std::printf("Sampler: game uses min filter %u, mip filter %u, anisotropy %.0fx\n",
                        u32(sharp.xy_min_filter.Value()), u32(sharp.mip_filter.Value()),
                        sharp.MaxAniso());
        }
    }
    ApplyForcedAnisotropy(sharp, is_depth, dc.pipeline_is_compute);
}

void Rasterizer::ApplyForcedAnisotropy(AmdGpu::Sampler& sharp, bool is_depth, bool compute) {
    const int forced = BbSettings::Get().aniso.load(std::memory_order_relaxed);
    if (!BbSettings::AnisoForced(forced) || is_depth || compute || BbToggle::Disabled(BbToggle::ForcedAniso) ||
        sharp.mip_filter == AmdGpu::MipFilter::None ||
        (sharp.xy_min_filter != AmdGpu::Filter::Bilinear &&
         sharp.xy_min_filter != AmdGpu::Filter::AnisoLinear)) {
        return;
    }
    const auto ratio = forced >= 16 ? AmdGpu::AnisoRatio::Sixteen
        : forced >= 8 ? AmdGpu::AnisoRatio::Eight
        : forced >= 4 ? AmdGpu::AnisoRatio::Four : AmdGpu::AnisoRatio::Two;
    if (AmdGpu::IsAnisoFilter(sharp.xy_min_filter) && sharp.MaxAniso() >= forced) {
        return;
    }
    sharp.xy_min_filter.Assign(AmdGpu::Filter::AnisoLinear);
    if (sharp.xy_mag_filter == AmdGpu::Filter::Bilinear) {
        sharp.xy_mag_filter.Assign(AmdGpu::Filter::AnisoLinear);
    }
    sharp.max_aniso.Assign(ratio);
}

// Scaleform samples its sheets and glyphs with point filtering and no mip filter, made for a 1080p
// stage drawn texel for texel. With 4K menus the art it samples is four times larger and drawn at a
// quarter of its size (and Sharp UI scales the stage to the output): point sampling skipped most of
// its texels and the menus came out blocky. Draws of a replacement filter linearly, between mips
// too. While 4K menus are loaded, the menu draws of the game's own textures (the HUD's sheet is
// never replaced: key prompts are drawn into it) filter linearly as well, as Sharp UI scales them
// up to the output, except additive ones: their sheets' transparent gaps carry colour, and
// filtering read it past the sprite's edge (a faint box around the HUD bars' glows).
// BB_UI_SMOOTH=0 keeps the game's.
float Rasterizer::SmoothUiSampler(AmdGpu::Sampler& sharp, bool is_depth, bool ui_replaced) const {
    auto& dc = Dc();
    static const bool enabled = [] {
        const char* env = std::getenv("BB_UI_SMOOTH");
        return !(env && env[0] == '0');
    }();
    // The replacements' mip bias. A menu draws them at a fraction of their size, between two
    // levels, and the linear mip filter blends in the smaller one, which has hardly more detail
    // than the game's own texture; biased, the sharper level dominates.
    static const float bias = [] {
        const char* env = std::getenv("BB_UI_LOD_BIAS");
        return env && *env ? std::clamp(std::strtof(env, nullptr), -2.0f, 0.0f) : -0.5f;
    }();
    const bool own_texture = dc.ui_movie_draw && !dc.ui_additive && VideoCore::TextureCache::UiReplacementsLoaded();
    if (is_depth || !enabled || !(ui_replaced || own_texture)) {
        return 0.0f;
    }
    const auto smooth = [](AmdGpu::Filter filter) {
        return filter == AmdGpu::Filter::Point       ? AmdGpu::Filter::Bilinear
               : filter == AmdGpu::Filter::AnisoPoint ? AmdGpu::Filter::AnisoLinear
                                                      : filter;
    };
    sharp.xy_min_filter.Assign(smooth(sharp.xy_min_filter));
    sharp.xy_mag_filter.Assign(smooth(sharp.xy_mag_filter));
    if (ui_replaced) {
        // The game's LOD range was set for a single level; the replacement's view bounds the chain.
        sharp.mip_filter.Assign(AmdGpu::MipFilter::Linear);
        sharp.min_lod.Assign(0);
        sharp.max_lod.Assign(0xfff);
        return bias;
    }
    return 0.0f;
}

vk::Sampler Rasterizer::CachedSampler(const AmdGpu::Sampler& sharp, bool is_depth,
                                      float lod_bias) {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_SAMPLER_MEMO");
        return !(env && env[0] == '0');
    }();
    if (!enabled) {
        u64 serial = 0;
        const vk::Sampler handle =
            texture_cache.GetSampler(sharp, Regs().ta_bc_base, is_depth, lod_bias, nullptr, &serial);
        if (DrawPipe::OnStageB() && presolve_noting) [[unlikely]] {
            NotePresolveSampler(sharp, is_depth, lod_bias, serial);
        }
        return handle;
    }
    static_assert(sizeof(AmdGpu::Sampler) == sizeof(SamplerMemoEntry::sharp));
    std::array<u64, 2> words;
    std::memcpy(words.data(), &sharp, sizeof(words));
    const u64 variant = u64(is_depth) << 32 | std::bit_cast<u32>(lod_bias);
    u64 hash = (words[0] ^ std::rotl(words[1], 29) ^ variant) * 0x9E3779B97F4A7C15ull;
    hash ^= hash >> 32;
    auto& entry = sampler_memo[hash % sampler_memo.size()];
    // Read here, not after GetSampler: only the collector changes them, never while this runs.
    const u64 generation = texture_cache.SamplerGeneration();
    const u64 tick = texture_cache.GcTick();
    if (entry.generation == generation && entry.sharp == words && entry.variant == variant) {
        if (entry.touched_tick != tick) {
            texture_cache.TouchSampler(entry.lru_id);
            entry.touched_tick = tick;
        }
        ++sampler_memo_hits;
        if (DrawPipe::OnStageB() && presolve_noting) [[unlikely]] {
            NotePresolveSampler(sharp, is_depth, lod_bias, entry.serial);
        }
        return entry.handle;
    }
    ++sampler_memo_misses;
    size_t lru_id = 0;
    u64 serial = 0;
    const vk::Sampler handle =
        texture_cache.GetSampler(sharp, Regs().ta_bc_base, is_depth, lod_bias, &lru_id, &serial);
    entry = {words, variant, handle, lru_id, generation, tick, serial};
    if (DrawPipe::OnStageB() && presolve_noting) [[unlikely]] {
        NotePresolveSampler(sharp, is_depth, lod_bias, serial);
    }
    return handle;
}

// bbport: a pass at the native size (graphics after the upscaler has run, compute) that reads a
// reduced scene proxy through a point-filtered sampler upscales it nearest-neighbour: 17 such
// post-processing passes made effects and the moon's edge blocky at every reduced preset. The
// stage reads the native images instead, resolved from the proxies with linear filtering
// (SceneTargets::Copy). Bilinear samplers keep reading the proxy (the same upscale, no resolve).
// The sampler that reads each image is not known here: any point sampler counts.
// BB_PROXY_POINT_NATIVE=0 (or experiment bit 0): proxies are read regardless, as before.
bool Rasterizer::PointReadsNative(const Shader::Info& stage, const PreparedStage* prepared) const {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_PROXY_POINT_NATIVE");
        return !(env && env[0] == '0');
    }();
    // Experiment bit 0 of BB_TOGGLE_FILE: proxies read regardless (A/B while the game runs).
    if (!enabled || BbToggle::Experiment(1) ||
        (stage.sw_stage != Shader::SwStage::Compute && upscaler->RasterScaling())) {
        return false;
    }
    for (u32 i = 0; i < stage.samplers.size(); ++i) {
        // A local set (BindTextures, unprepared stage) has image sharps only.
        const auto sharp = prepared && prepared->sampler_sharps ? prepared->sampler_sharps[i]
                                                                : stage.samplers[i].GetSharp(stage);
        if (sharp.xy_mag_filter == AmdGpu::Filter::Point ||
            sharp.xy_mag_filter == AmdGpu::Filter::AnisoPoint) {
            return true;
        }
    }
    return false;
}

void Rasterizer::BindSamplers(const Shader::Info& stage, const PreparedStage* prepared,
                              Shader::Backend::Bindings& binding, u32& write_index,
                              bool ui_replaced) {
    auto& dc = Dc();
    BB_SECTION(Samplers);
    for (u32 sampler_index = 0; sampler_index < stage.samplers.size(); ++sampler_index) {
        const auto& sampler = stage.samplers[sampler_index];
        auto ssharp =
            prepared ? prepared->sampler_sharps[sampler_index] : sampler.GetSharp(stage);
        ForceAnisotropy(ssharp, sampler.is_depth);
        const float ui_bias = SmoothUiSampler(ssharp, sampler.is_depth, ui_replaced);
        const auto vk_sampler = CachedSampler(ssharp, sampler.is_depth,
                                              sampler.is_depth ? 0.0f : dc.sampler_lod_bias + ui_bias);
        dc.image_infos.emplace_back(vk_sampler, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
        auto& set_write = dc.set_writes[write_index++];
        set_write.dstSet = VK_NULL_HANDLE;
        set_write.dstBinding = binding.unified++;
        set_write.dstArrayElement = 0;
        set_write.descriptorCount = 1;
        set_write.descriptorType = vk::DescriptorType::eSampler;
        set_write.pImageInfo = &dc.image_infos.back();
    }
}

Rasterizer::BeginSignature Rasterizer::MakeBeginSignature(const GraphicsPipeline* pipeline) const {
    const auto& key = pipeline->GetGraphicsKey();
    const auto& regs = Regs();
    BeginSignature sig;
    const u32 num_color = std::bit_width(key.mrt_mask);
    for (u32 cb = 0; cb < num_color && cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        sig.ids[cb] = cb_descs[cb].first;
        if (cb_descs[cb].first) {
            sig.views[cb] = cb_descs[cb].second.view_info;
        }
        sig.color_samples[cb] = key.color_samples[cb];
    }
    sig.ids[AmdGpu::NUM_COLOR_BUFFERS] = db_desc.first;
    if (db_desc.first) {
        sig.views[AmdGpu::NUM_COLOR_BUFFERS] = db_desc.second.view_info;
    }
    sig.mrt_mask = key.mrt_mask;
    sig.num_samples = key.num_samples;
    sig.motion = (key.motion_vectors & Shader::MotionVectors::VertexOutputs) != 0;
    sig.scene_started = scene_started;
    sig.raster_scaling = upscaler->RasterScaling();
    sig.upscaler_state = upscaler->RedirectState();
    sig.generation = texture_cache.RegistryGeneration();
    const auto* fields = DrawFields(BbEngine::GxDrawState::Reader::MakeBeginSignature);
    std::memcpy(&sig.depth_control, fields ? &fields->depth_control : &regs.depth_control, sizeof(u32));
    sig.depth_valid = regs.depth_buffer.DepthValid();
    sig.stencil_valid = regs.depth_buffer.StencilValid();
    return sig;
}

bool Rasterizer::RevalidateTextureSet(TextureSet& set, u64 generation) {
    // Images were (un)registered since the set was remembered. Its lookups were exact matches:
    // FindImage would find the same images again while each is still registered (uids: slots
    // are reused) and has no depth redirect (TextureCache::IsExactMatch). Views and backings
    // belong to those images, so the per-image checks of a hit stay as they are.
    if (!set.exact || set.generation == ~0ull || !MemoRevalidation()) {
        return false;
    }
    for (u32 i = 0; i < set.count; ++i) {
        const auto& entry = set.entries[i];
        if (!entry.id) {
            continue; // a null T#
        }
        if (entry.found != entry.id ||
            !texture_cache.IsRegisteredImage(entry.found, set.found_uids[i]) ||
            texture_cache.GetAssociatedDepth(texture_cache.GetImage(entry.found))) {
            set.exact = false;
            return false;
        }
    }
    set.generation = generation;
    ++texture_set_revalidated;
    return true;
}

Rasterizer::TrySet Rasterizer::TryTextureSet(const Shader::Info& stage,
                                             const PreparedStage* prepared, TrySetInfos& infos) {
    const u32 count = static_cast<u32>(stage.images.size());
    if (!prepared || count == 0 || count > TextureSet::MaxImages ||
        BbToggle::Disabled(BbToggle::TextureSetMemo) || FrameCapture::Active()) {
        return TrySet::Skip;
    }
    for (const auto& image : stage.images) {
        if (image.is_written || image.mip_fallback_mode != Shader::MipStorageFallbackMode::None) {
            return TrySet::Skip;
        }
    }
    const bool point_native = scene_targets->Reduced() && PointReadsNative(stage, prepared);
    u64 key = XXH3_64bits_withSeed(prepared->image_hashes, count * sizeof(u64),
                                   reinterpret_cast<u64>(&stage) ^ (point_native ? 2 : 0));
    key |= 1;
    const auto& set = texture_sets[key % texture_sets.size()];
    if (set.key != key || set.stage != &stage || set.count != count ||
        set.scene_generation != scene_targets->Generation() ||
        !std::equal(set.hashes.begin(), set.hashes.begin() + count, prepared->image_hashes)) {
        return TrySet::Miss;
    }
    if (set.generation != texture_cache.RegistryGeneration()) {
        static const bool revalidate = [] {
            const char* env = std::getenv("LANTERN_TEXSET_REVALIDATE");
            return env && env[0] == '1';
        }();
        if (!revalidate || !set.exact || set.generation == ~0ull || !MemoRevalidation()) {
            return TrySet::Miss;
        }
        for (u32 i = 0; i < set.count; ++i) {
            const auto& entry = set.entries[i];
            if (entry.id && (entry.found != entry.id ||
                             !texture_cache.IsRegisteredImage(entry.found, set.found_uids[i]) ||
                             texture_cache.GetAssociatedDepth(texture_cache.GetImage(entry.found)))) {
                return TrySet::Miss;
            }
        }
    }
    const bool proxies_on = !BbToggle::Disabled(BbToggle::SampleSceneProxies);
    for (u32 i = 0; i < count; ++i) {
        const auto& entry = set.entries[i];
        if (!entry.id) {
            infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
            continue;
        }
        const auto& image = texture_cache.GetImage(entry.id);
        if (image.backing != entry.backing || image.binding.needs_rebind ||
            image.binding.is_target || !texture_cache.IsUpToDate(entry.id) ||
            (!entry.proxy && image.scene_proxy && proxies_on && !point_native) ||
            (upscaler->Enabled() && upscaler->RedirectsSampled(entry.id))) {
            return TrySet::Check;
        }
        if (entry.proxy || image.scene_proxy) {
            return TrySet::Proxy;
        }
        const auto layout = image.info.props.is_depth
                                ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                : vk::ImageLayout::eShaderReadOnlyOptimal;
        const auto settled = [&](const auto& state) {
            return state.layout == layout &&
                   state.access_mask == vk::AccessFlags2{vk::AccessFlagBits2::eShaderRead};
        };
        const auto& states = image.backing->subresource_states;
        bool all_settled = true;
        if (states.empty()) {
            all_settled = settled(image.backing->state);
        } else {
            const bool partial = entry.range.base != VideoCore::SubresourceBase{} ||
                                 entry.range.extent != image.info.resources;
            const u32 layers = image.info.resources.layers;
            const u32 first_mip = partial ? entry.range.base.level : 0;
            const u32 num_mips = partial ? entry.range.extent.levels : image.info.resources.levels;
            const u32 first_layer = partial ? entry.range.base.layer : 0;
            const u32 num_layers = partial ? entry.range.extent.layers : layers;
            for (u32 mip = first_mip; all_settled && mip < first_mip + num_mips; ++mip) {
                for (u32 layer = first_layer; layer < first_layer + num_layers; ++layer) {
                    const std::size_t index = std::size_t(mip) * layers + layer;
                    if (index >= states.size() || !settled(states[index])) {
                        all_settled = false;
                        break;
                    }
                }
            }
        }
        if (!all_settled) {
            return TrySet::Transit;
        }
        infos.emplace_back(VK_NULL_HANDLE, entry.view, image.backing->state.layout);
    }
    return TrySet::Clean;
}

bool Rasterizer::BindTexturesFromSet(const Shader::Info& stage, const PreparedStage* prepared,
                                     u32 first_image_idx, bool& barrier, TextureSet*& slot) {
    if (!VideoCore::BufferCache::TryCompare()) {
        return BindTexturesFromSetGeneral(stage, prepared, first_image_idx, barrier, slot);
    }
    auto& dc = Dc();
    TrySetInfos tried;
    const TrySet result = TryTextureSet(stage, prepared, tried);
    const std::size_t before = dc.image_infos.size();
    bool needed_barrier = false;
    const bool hit =
        BindTexturesFromSetGeneral(stage, prepared, first_image_idx, needed_barrier, slot);
    barrier |= needed_barrier;
    ++try_set_counts[static_cast<u32>(result)];
    if (result != TrySet::Clean && !stage.images.empty()) {
        VideoCore::BufferCache::try_dirty = true;
    }
    if (result == TrySet::Clean) {
        bool same = hit && !needed_barrier && dc.image_infos.size() - before == tried.size();
        for (std::size_t i = 0; same && i < tried.size(); ++i) {
            const auto& real = dc.image_infos[before + i];
            same = real.sampler == tried[i].sampler && real.imageView == tried[i].imageView &&
                   real.imageLayout == tried[i].imageLayout;
        }
        try_set_differ += !same;
    }
    return hit;
}

bool Rasterizer::BindTexturesFromSetGeneral(const Shader::Info& stage,
                                            const PreparedStage* prepared, u32 first_image_idx,
                                            bool& barrier, TextureSet*& slot) {
    auto& dc = Dc();
    BB_SECTION(TexSet);
    const u32 count = static_cast<u32>(stage.images.size());
    if (!prepared || count == 0 || count > TextureSet::MaxImages ||
        BbToggle::Disabled(BbToggle::TextureSetMemo) || FrameCapture::Active()) {
        ++texture_set_skip[count == 0 ? 1 : !prepared ? 0 : count > TextureSet::MaxImages ? 2 : 4];
        return false;
    }
    for (const auto& image : stage.images) {
        if (image.is_written || image.mip_fallback_mode != Shader::MipStorageFallbackMode::None) {
            ++texture_set_skip[3];
            return false;
        }
    }
    // Point-sampling stages in native passes read native images (PointReadsNative): sets of
    // their own, whose native entries stand even for images with a current proxy.
    const bool point_native = scene_targets->Reduced() && PointReadsNative(stage, prepared);
    u64 key = XXH3_64bits_withSeed(prepared->image_hashes, count * sizeof(u64),
                                   reinterpret_cast<u64>(&stage) ^ (point_native ? 2 : 0));
    key |= 1; // 0 marks an empty slot
    auto& set = texture_sets[key % texture_sets.size()];
    slot = &set;
    const u64 generation = texture_cache.RegistryGeneration();
    const bool same_set = set.key == key && set.stage == &stage && set.count == count &&
                          set.scene_generation == scene_targets->Generation() &&
                          std::equal(set.hashes.begin(), set.hashes.begin() + count,
                                     prepared->image_hashes);
    const bool match =
        same_set && (set.generation == generation || RevalidateTextureSet(set, generation));
    if (!match) {
        const bool generation_miss = set.key == key && set.stage == &stage && set.count == count &&
                                     set.generation != generation;
        if (generation_miss && VideoCore::ImageOverlapLogging()) {
            static std::atomic<u64> generation_diag_count{0};
            const u64 diag_index =
                generation_diag_count.fetch_add(1, std::memory_order_relaxed);
            if (diag_index < 256 || (diag_index % 1024) == 0) {
                std::printf(
                    "TextureDiag set-generation[%llu]: key=0x%llx old_gen=%llu new_gen=%llu "
                    "old_scene_gen=%llu new_scene_gen=%llu count=%u\n",
                    static_cast<unsigned long long>(diag_index),
                    static_cast<unsigned long long>(key),
                    static_cast<unsigned long long>(set.generation),
                    static_cast<unsigned long long>(generation),
                    static_cast<unsigned long long>(set.scene_generation),
                    static_cast<unsigned long long>(scene_targets->Generation()), set.count);
                for (u32 i = 0; i < set.count; ++i) {
                    const auto& entry = set.entries[i];
                    std::printf(
                        "  TextureDiag entry[%u]: image=%u backing=%p view=0x%llx "
                        "mip=%u+%u layer=%u+%u proxy=%u\n",
                        i, entry.id.index, entry.backing,
                        static_cast<unsigned long long>(
                            reinterpret_cast<uintptr_t>(static_cast<VkImageView>(entry.view))),
                        entry.range.base.level, entry.range.extent.levels,
                        entry.range.base.layer, entry.range.extent.layers,
                        entry.proxy ? 1u : 0u);
                }
                std::fflush(stdout);
            }
        }
        ++texture_set_why[set.key != key ? 0 : set.generation != generation ? 1 : 3];
        ++texture_set_misses;
        set.key = key;
        set.stage = &stage;
        set.count = 0;
        set.generation = ~0ull;
        set.exact = false;
        std::copy_n(prepared->image_hashes, count, set.hashes.begin());
        return false;
    }
    // Every image still has the backing its view belongs to and needs no refresh.
    BbSections::Scope check_scope{BbSections::TexSetCheck};
    for (u32 i = 0; i < count; ++i) {
        const auto& entry = set.entries[i];
        if (!entry.id) {
            continue;
        }
        const auto& image = texture_cache.GetImage(entry.id);
        // Proxy entries need a current proxy; native entries of a proxied image go through
        // BindTextures, which may sample the proxy instead.
        const bool proxies_on = !BbToggle::Disabled(BbToggle::SampleSceneProxies);
        if (image.backing != entry.backing || image.binding.needs_rebind ||
            image.binding.is_target || !texture_cache.IsUpToDate(entry.id) ||
            (entry.proxy ? !proxies_on ||
                               !scene_targets->ProxyCurrent(image, entry.range.base.level,
                                                            entry.range.extent.levels)
                         : image.scene_proxy && proxies_on && !point_native) ||
            (upscaler->Enabled() && upscaler->RedirectsSampled(entry.id))) {
            ++texture_set_why[2];
            ++texture_set_misses;
            set.generation = ~0ull;
            set.exact = false;
            return false;
        }
    }
    check_scope.End();
    ++texture_set_hits;
    slot = nullptr;
    BB_SECTION(TexSetApply);
    u32 moved_mask = 0;
    for (u32 i = 0; i < count; ++i) {
        const auto& entry = set.entries[i];
        if (!entry.id) {
            dc.image_infos.emplace_back(VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral);
            continue;
        }
        texture_cache.MarkFound(entry.id);
        auto& image = texture_cache.GetImage(entry.id);
        image.binding.is_bound = 1u;
        dc.bound_images.emplace_back(entry.id);
        image.usage.texture = 1u;
        if (texture_object_collect && i < texture_object_facts.size()) {
            texture_object_facts[i] = {.id = entry.id,
                                       .view = entry.view,
                                       .own_view = entry.view,
                                       .layout = image.backing->state.layout,
                                       .range = entry.range,
                                       .filled = true,
                                       .exact = set.exact && entry.found == entry.id,
                                       .force_general = image.binding.force_general,
                                       .proxy = entry.proxy,
                                       .ui = image.ui_key != 0,
                                       .depth_redirect = entry.found != entry.id};
        }
        if (entry.proxy) {
            dc.image_infos.emplace_back(VK_NULL_HANDLE, entry.view,
                                     scene_targets->PrepareSample(image, entry.range.base.level));
            ++proxy_samples;
            continue;
        }
        const auto new_layout = image.info.props.is_depth
                                    ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                    : vk::ImageLayout::eShaderReadOnlyOptimal;
        const bool moved =
            texset_light == BbEngine::TexsetLight::Off
                ? runtime.Transit(&image, new_layout, vk::PipelineStageFlagBits2::eAllCommands,
                                  vk::AccessFlagBits2::eShaderRead, entry.range)
                : TransitSetImage(image, new_layout, entry.range);
        barrier |= moved;
        moved_mask |= u32(moved) << i;
        dc.image_infos.emplace_back(VK_NULL_HANDLE, entry.view, image.backing->state.layout);
        if (texture_object_collect && i < texture_object_facts.size()) {
            texture_object_facts[i].layout = image.backing->state.layout;
        }
    }
    if (stageb_counts) [[unlikely]] {
        CountStaticSet(set, moved_mask);
    }
    (void)first_image_idx;
    return true;
}

BbEngine::GxTextureBind::Mode Rasterizer::TextureObjectMode(const Shader::Info& stage,
                                                            const PreparedStage* images,
                                                            bool on_helper) const {
    namespace Bind = BbEngine::GxTextureBind;
    if (!texture_objects || !BbEngine::GxObjects::TexturesOwned()) {
        return Bind::Off;
    }
    const auto mode = BbEngine::ProofBox::Live(Lantern::Steps::Get(Lantern::StepId::gx_texture_bind));
    if (mode == Lantern::Mode::Off) {
        return Bind::Off;
    }
    Bind::StageFacts facts{.images = static_cast<u32>(stage.images.size()),
                           .sharps_known = images != nullptr,
                           .on_helper = on_helper,
                           .capture = FrameCapture::Active(),
                           .revalidation = MemoRevalidation()};
    for (const auto& image : stage.images) {
        facts.any_written |= image.is_written;
        facts.any_mip_override |= image.mip_fallback_mode != Shader::MipStorageFallbackMode::None;
    }
    return Bind::StageEligible(facts) ? Bind::Mode(mode) : Bind::Off;
}

u64 Rasterizer::TextureViewGuestHash(const VideoCore::Image& image) const {
    const VAddr address = image.info.guest_address;
    const u64 bytes = image.info.guest_size;
    if (!address || !bytes || !memory->IsValidGpuMapping(address, 0) || memory->ClampRangeSize(address, bytes) != bytes) {
        return 0;
    }
    return BbEngine::GxTextureViews::GuestHash(reinterpret_cast<const u8*>(address), bytes);
}

bool Rasterizer::JudgeTextureObjects(const Shader::Info& stage, const PreparedStage& images,
                                     TextureObjectJudged& judged) {
    namespace Bind = BbEngine::GxTextureBind;
    namespace Views = BbEngine::GxTextureViews;
    auto& counts = texture_object_counts;
    auto& slot = Lantern::Steps::Slot();
    const auto& objects = *texture_objects;
    const bool redirects = upscaler->Enabled();
    const u32 count = static_cast<u32>(stage.images.size());
    const bool views = texture_views_mode != Views::Off;
    const u32 epoch = views ? Views::Epoch() : 0;
    const u32 tick = views ? u32(texture_cache.GcTick()) : 0;
    texture_view_check_count = 0;
    ++counts.stages;
    const auto facts_of = [&](const Bind::Object& object, Bind::Now& now, VideoCore::ImageId id) -> const VideoCore::Image* {
        if (now.key_same && object.state == Bind::State::Served) {
            now.registered = texture_cache.IsRegisteredImage(id, object.image_uid);
        }
        if (!now.registered) {
            return nullptr;
        }
        const VideoCore::Image* image = &texture_cache.GetImage(id);
        now.same_backing = image->backing == object.backing;
        now.same_layout = image->layout_version == object.layout_version;
        now.up_to_date = texture_cache.IsUpToDate(id);
        now.target = image->binding.is_target;
        now.force_general = image->binding.force_general;
        now.rebind = image->binding.needs_rebind;
        now.proxy = image->scene_proxy;
        now.depth = bool(image->depth_id);
        now.redirected = redirects && upscaler->RedirectsSampled(id);
        return image;
    };
    for (u32 i = 0; i < count; ++i) {
        const auto& sharp = images.image_sharps[i];
        if (Bind::NullBinding(sharp.Address(), sharp.GetDataFmt() == AmdGpu::DataFormat::FormatInvalid)) {
            judged.infos[i] = vk::DescriptorImageInfo{VK_NULL_HANDLE, VK_NULL_HANDLE, vk::ImageLayout::eGeneral};
            judged.ids[i] = {};
            judged.versions[i] = 0;
            continue;
        }
        const u32 object_slot = Bind::SlotOf(images.image_hashes[i]);
        const Bind::Object& object = objects[object_slot];
        Bind::Sharp key;
        std::memcpy(key.data(), &sharp, sizeof(key));
        const auto& res = stage.images[i];
        const u8 view_flags = Bind::ViewFlags(res.is_depth, res.is_array);
        Views::Entry* entry = views ? &(*texture_views)[object_slot] : nullptr;
        Views::Answer answer = Views::Empty;
        if (entry) {
            answer = Views::Look(*entry, key, view_flags, epoch, tick);
            ++texture_view_counts.looked;
            ++texture_view_counts.answers[answer];
            if (answer == Views::Hit && texture_views_mode == Views::On &&
                !(redirects && upscaler->RedirectsSampled(VideoCore::ImageId{entry->image_index}))) {
                judged.infos[i] = vk::DescriptorImageInfo{VK_NULL_HANDLE, vk::ImageView{std::bit_cast<VkImageView>(entry->view)},
                                                          vk::ImageLayout(entry->layout)};
                judged.ids[i] = VideoCore::ImageId{entry->image_index};
                judged.versions[i] = entry->layout_version;
                continue;
            }
        }
        Bind::Now now;
        now.key_same = Bind::SameKey(object, key, view_flags);
        now.state = object.state;
        const VideoCore::ImageId id{object.image_index};
        const VideoCore::Image* image = facts_of(object, now, id);
        const Bind::Miss miss = Bind::Judge(now);
        if (entry && answer == Views::Hit && texture_views_mode == Views::Compare) {
            Views::Old old;
            old.other_key = !now.key_same;
            old.served = miss == Bind::Served && image;
            texture_view_checks[texture_view_check_count++] = {i, Views::DescriptorHash(0, entry->view, entry->layout)};
            if (image) {
                old.s = {object.view, object.layout, object.image_index, image->layout_version};
            }
            auto& proof = (*texture_view_proofs)[object_slot];
            bool guest_checked = false, guest_changed = false;
            if (proof.hash && (++texture_view_hash_turn % Views::kHashEvery) == 0) {
                const VideoCore::Image& held = texture_cache.GetImage(VideoCore::ImageId{entry->image_index});
                const u64 hash = TextureViewGuestHash(held);
                if (hash) {
                    guest_checked = true;
                    guest_changed = hash != proof.hash;
                    ++texture_view_counts.guest_checked;
                    if (guest_changed && old.served) {
                        ++texture_view_counts.guest_unseen;
                        proof.hash = hash;
                    }
                }
            }
            const Views::Difference d = Views::Contrast(*entry, old, guest_checked, guest_changed);
            Views::Count(texture_view_counts, d);
            if (d != Views::Same && !texture_view_first_logged) {
                texture_view_first_logged = true;
                std::printf("Texture view entries (LANTERN_GX_TEXTURE_VIEWS=2): first difference, %s: shader %016llx binding %u at "
                            "%#llx, entry view %#llx layout %u image %u, object path %s view %#llx layout %u image %u (%s)\n",
                            Views::kDifferenceNames[d], static_cast<unsigned long long>(stage.pgm_hash), i,
                            static_cast<unsigned long long>(sharp.Address()), static_cast<unsigned long long>(entry->view),
                            entry->layout, entry->image_index, old.served ? "served" : "refused",
                            static_cast<unsigned long long>(old.s.view), old.s.layout, old.s.image_index, Bind::kMissNames[miss]);
            }
        }
        if (miss != Bind::Served || !image) {
            ++counts.misses[miss];
            Lantern::Steps::Covered(slot, Lantern::StepId::gx_texture_bind, false);
            Lantern::Steps::FellBack(slot, Lantern::StepId::gx_texture_bind, Bind::kStepReason[miss]);
            return false;
        }
        judged.infos[i] = vk::DescriptorImageInfo{VK_NULL_HANDLE, vk::ImageView{std::bit_cast<VkImageView>(object.view)},
                                                  vk::ImageLayout(object.layout)};
        judged.ids[i] = id;
        judged.versions[i] = image->layout_version;
        if (entry && answer != Views::Hit) {
            auto& held = texture_cache.GetImage(id);
            Views::Hold(held.view_entry);
            const u32 filled_epoch = Views::Epoch();
            Bind::Now again;
            again.key_same = now.key_same;
            again.state = object.state;
            if (facts_of(object, again, id) && Bind::Judge(again) == Bind::Served) {
                Views::Fill(*entry, key, view_flags, {object.view, object.layout, object.image_index, held.layout_version},
                            filled_epoch, tick);
                ++texture_view_counts.fills;
                if (texture_view_proofs) {
                    auto& proof = (*texture_view_proofs)[object_slot];
                    proof.address = held.info.guest_address;
                    proof.bytes = held.info.guest_size;
                    proof.hash = TextureViewGuestHash(held);
                }
            } else {
                ++texture_view_counts.fill_refused;
            }
        }
    }
    ++counts.served;
    Lantern::Steps::Covered(slot, Lantern::StepId::gx_texture_bind, true);
    return true;
}

void Rasterizer::ApplyTextureObjects(const Shader::Info& stage, const TextureObjectJudged& judged) {
    auto& dc = Dc();
    const u32 count = static_cast<u32>(stage.images.size());
    for (u32 i = 0; i < count; ++i) {
        if (const auto id = judged.ids[i]) {
            texture_cache.MarkFound(id);
            auto& image = texture_cache.GetImage(id);
            image.binding.is_bound = 1u;
            image.usage.texture = 1u;
            dc.bound_images.emplace_back(id);
        }
        dc.image_infos.emplace_back(judged.infos[i]);
    }
    texture_object_counts.bindings_served += count;
    Lantern::Steps::Used(Lantern::Steps::Slot(), Lantern::StepId::gx_texture_bind);
}

void Rasterizer::CompareTextureViews(const Shader::Info& stage, u32 first_image_idx) {
    namespace Views = BbEngine::GxTextureViews;
    const u32 checks = texture_view_check_count;
    texture_view_check_count = 0;
    const auto& infos = Dc().image_infos;
    for (u32 c = 0; c < checks; ++c) {
        const auto [binding, entry_hash] = texture_view_checks[c];
        if (first_image_idx + binding >= infos.size()) {
            continue;
        }
        const auto& bound = infos[first_image_idx + binding];
        const u64 view = std::bit_cast<u64>(static_cast<VkImageView>(bound.imageView));
        const u64 bound_hash =
            Views::DescriptorHash(std::bit_cast<u64>(static_cast<VkSampler>(bound.sampler)), view, u32(bound.imageLayout));
        const bool same = Views::SameBytes(entry_hash, bound_hash);
        Views::CountBytes(texture_view_counts, same);
        if (!same && !texture_view_bytes_logged) {
            texture_view_bytes_logged = true;
            std::printf("Texture view entries (LANTERN_GX_TEXTURE_VIEWS=2): first descriptor bytes difference: shader %016llx binding %u, "
                        "entry hash %016llx, bound view %#llx layout %u hash %016llx\n",
                        static_cast<unsigned long long>(stage.pgm_hash), binding, static_cast<unsigned long long>(entry_hash),
                        static_cast<unsigned long long>(view), u32(bound.imageLayout), static_cast<unsigned long long>(bound_hash));
        }
    }
}

void Rasterizer::CompareTextureObjects(const Shader::Info& stage, const PreparedStage& images,
                                       u32 first_image_idx, const TextureObjectJudged& judged) {
    namespace Bind = BbEngine::GxTextureBind;
    auto& dc = Dc();
    const u32 count = static_cast<u32>(stage.images.size());
    const auto bits = [](vk::ImageView view) { return std::bit_cast<u64>(static_cast<VkImageView>(view)); };
    bool same = dc.image_infos.size() >= first_image_idx + count;
    u32 bad = 0;
    bool bad_moved = false;
    for (u32 i = 0; same && i < count; ++i) {
        const auto& old = dc.image_infos[first_image_idx + i];
        const auto& mine = judged.infos[i];
        const auto id = judged.ids[i];
        const bool moved = id && texture_cache.GetImage(id).layout_version != judged.versions[i];
        if (!Bind::SameBinding({bits(mine.imageView), u32(mine.imageLayout)},
                               {bits(old.imageView), u32(old.imageLayout)}, moved)) {
            same = false;
            bad = i;
            bad_moved = moved;
        }
    }
    ++texture_object_counts.checked;
    texture_object_counts.differ += !same;
    Lantern::Evidence evidence;
    evidence.what = "texture binding from its GX texture object (view, layout) vs the old path";
    if (count) {
        evidence.address = images.image_sharps[bad].Address();
        evidence.size = bad;
        evidence.new_value[0] = bits(judged.infos[bad].imageView);
        evidence.new_value[1] = u32(judged.infos[bad].imageLayout);
    }
    if (count && dc.image_infos.size() > first_image_idx + bad) {
        const auto& old = dc.image_infos[first_image_idx + bad];
        evidence.old_value[0] = bits(old.imageView);
        evidence.old_value[1] = u32(old.imageLayout);
    }
    evidence.extra = bad_moved;
    Lantern::Steps::Checked(Lantern::Steps::Slot(), Lantern::StepId::gx_texture_bind, same, evidence,
                            __rdtsc() - judged.start);
    if (texture_bind_step) {
        BbEngine::Batch::Note(texture_bind_step, same);
    }
    if (!same && !texture_object_first_logged) {
        texture_object_first_logged = true;
        std::printf("GX texture binds (LANTERN_GX_TEXTURE_BIND=2): shader %016llx binding %u at %#llx: object view "
                    "%#llx layout %u, old path view %#llx layout %u%s\n",
                    static_cast<unsigned long long>(stage.pgm_hash), bad,
                    static_cast<unsigned long long>(evidence.address),
                    static_cast<unsigned long long>(evidence.new_value[0]), u32(evidence.new_value[1]),
                    static_cast<unsigned long long>(evidence.old_value[0]), u32(evidence.old_value[1]),
                    bad_moved ? "; the old path changed the image's layout state although it was judged settled" : "");
    }
}

void Rasterizer::SettleTextureObjects(const Shader::Info& stage, const PreparedStage& images) {
    namespace Bind = BbEngine::GxTextureBind;
    namespace Light = BbEngine::TexsetLight;
    using State = VideoCore::Image::State;
    constexpr vk::AccessFlags2 transit_writes = vk::AccessFlagBits2::eTransferWrite |
                                                vk::AccessFlagBits2::eShaderWrite |
                                                vk::AccessFlagBits2::eMemoryWrite;
    auto& objects = *texture_objects;
    auto& counts = texture_object_counts;
    const u32 count = static_cast<u32>(stage.images.size());
    for (u32 i = 0; i < count && i < texture_object_facts.size(); ++i) {
        const auto& facts = texture_object_facts[i];
        if (!facts.filled || !facts.id) {
            continue;
        }
        auto& image = texture_cache.GetImage(facts.id);
        Bind::Object& object = objects[Bind::SlotOf(images.image_hashes[i])];
        Bind::Sharp key;
        std::memcpy(key.data(), &images.image_sharps[i], sizeof(key));
        const u8 view_flags = Bind::ViewFlags(stage.images[i].is_depth, stage.images[i].is_array);
        if (Bind::SameKey(object, key, view_flags) && object.image_index == facts.id.index &&
            Bind::Unchanged(object, image.image_uid, image.backing, image.layout_version)) {
            continue;
        }
        const vk::ImageLayout read_layout = image.info.props.is_depth
                                                ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                                : vk::ImageLayout::eShaderReadOnlyOptimal;
        const State target{.pl_stage = vk::PipelineStageFlagBits2::eAllCommands,
                           .access_mask = vk::AccessFlagBits2::eShaderRead,
                           .layout = read_layout};
        Bind::Settle settle{
            .exact = facts.exact,
            .storage = facts.storage,
            .target = facts.target,
            .force_general = facts.force_general,
            .proxy = facts.proxy || image.scene_proxy,
            .ui = facts.ui || image.ui_key != 0,
            .depth_redirect = facts.depth_redirect,
            .own_view = facts.view == facts.own_view && bool(facts.view) && facts.layout == read_layout,
            .redirected = upscaler->Enabled() && upscaler->RedirectsSampled(facts.id),
            .settled = Light::NothingToDo<State>(
                image.backing->state, std::span<const State>(image.backing->subresource_states),
                Light::Extent{image.info.resources.levels, image.info.resources.layers},
                Light::Range{facts.range.base.level, facts.range.extent.levels, facts.range.base.layer,
                             facts.range.extent.layers},
                target, transit_writes, image.scene_proxy),
            .held = true};
        Bind::Refusal refusal = Bind::Admit(settle);
        if (refusal == Bind::Admitted) {
            const auto held = BbEngine::GxObjects::TexturesOwned()
                                  ? BbEngine::GxObjects::HeldAt(image.info.guest_address)
                                  : BbEngine::GxObjects::HeldImage{};
            settle.held = held.object && held.uid == image.image_uid;
            refusal = Bind::Admit(settle);
        }
        if (texture_views) {
            (*texture_views)[Bind::SlotOf(images.image_hashes[i])].filled = 0;
        }
        object = Bind::Object{.sharp = key,
                              .image_uid = image.image_uid,
                              .backing = image.backing,
                              .view = std::bit_cast<u64>(static_cast<VkImageView>(facts.view)),
                              .image_index = facts.id.index,
                              .layout_version = image.layout_version,
                              .layout = u32(facts.layout),
                              .view_flags = view_flags,
                              .state = refusal == Bind::Admitted ? Bind::State::Served : Bind::State::Refused};
        if (refusal == Bind::Admitted) {
            ++counts.settled;
        } else {
            ++counts.refusals[refusal];
        }
    }
}

bool Rasterizer::TransitSetImage(VideoCore::Image& image, vk::ImageLayout layout,
                                 const VideoCore::SubresourceRange& range) {
    namespace Light = BbEngine::TexsetLight;
    using State = VideoCore::Image::State;
    constexpr vk::AccessFlags2 transit_writes = vk::AccessFlagBits2::eTransferWrite |
                                                vk::AccessFlagBits2::eShaderWrite |
                                                vk::AccessFlagBits2::eMemoryWrite;
    const State target{.pl_stage = vk::PipelineStageFlagBits2::eAllCommands,
                       .access_mask = vk::AccessFlagBits2::eShaderRead,
                       .layout = layout};
    const auto states = [&image] {
        return std::span<const State>(image.backing->subresource_states);
    };
    runtime.BeforeImageAccess();
    const bool nothing_to_do = Light::NothingToDo<State>(
        image.backing->state, states(),
        Light::Extent{image.info.resources.levels, image.info.resources.layers},
        Light::Range{range.base.level, range.extent.levels, range.base.layer, range.extent.layers},
        target, transit_writes, image.scene_proxy);
    const Light::Use use = Light::Judge(texset_light, nothing_to_do);
    if (use == Light::Use::Skip) {
        ++texset_light_counts.skipped;
        return false;
    }
    const u64 before =
        use == Light::Use::TransitAndCheck ? Light::Fingerprint<State>(image.backing->state, states()) : 0;
    const bool moved = runtime.Transit(&image, layout, target.pl_stage, target.access_mask, range);
    ++texset_light_counts.transits;
    if (use != Light::Use::TransitAndCheck) {
        return moved;
    }
    const u64 after = Light::Fingerprint<State>(image.backing->state, states());
    const bool differ = Light::Differs(moved, before, after);
    ++texset_light_counts.checked;
    texset_light_counts.differ += differ;
    if (texset_light_step) {
        BbEngine::Batch::Note(texset_light_step, !differ);
    }
    if (differ && !texset_light_counts.first_reported) {
        texset_light_counts.first_reported = true;
        std::printf("Texture-set hits (LANTERN_TEXSET_LIGHT=2): image uid %llu %ux%u (%u mips, %u layers), mips %u+%u "
                    "layers %u+%u, layout %s: judged settled but Transit %s (state print %016llx -> %016llx, "
                    "%zu per-mip states). Transit stays on in this mode; set LANTERN_TEXSET_LIGHT=0 to keep "
                    "1 from skipping it\n",
                    static_cast<unsigned long long>(image.image_uid), image.info.size.width,
                    image.info.size.height, image.info.resources.levels, image.info.resources.layers,
                    range.base.level, range.extent.levels, range.base.layer, range.extent.layers,
                    vk::to_string(layout).c_str(), moved ? "made a barrier" : "changed the state",
                    static_cast<unsigned long long>(before), static_cast<unsigned long long>(after),
                    image.backing->subresource_states.size());
    }
    return moved;
}

std::uint16_t Rasterizer::HeldMask(const TextureSet& set) {
    if (!BbEngine::GxObjects::TexturesOwned()) {
        return 0;
    }
    std::uint16_t mask = 0;
    for (u32 i = 0; i < set.count; ++i) {
        const auto& entry = set.entries[i];
        if (!entry.id || entry.proxy) {
            continue;
        }
        const auto& image = texture_cache.GetImage(entry.id);
        const auto held = BbEngine::GxObjects::HeldAt(image.info.guest_address);
        if (held.object && held.uid == image.image_uid) {
            mask |= std::uint16_t(1u << i);
        }
    }
    return mask;
}

void Rasterizer::CountStaticSet(const TextureSet& set, u32 moved_mask) {
    namespace Static = BbEngine::TexsetStatic;
    const auto me = std::this_thread::get_id();
    if (texset_static_writer == std::thread::id{}) {
        texset_static_writer = me;
    } else if (texset_static_writer != me) {
        ++texset_static.other_writers;
    }
    std::array<Static::ImageFacts, TextureSet::MaxImages> facts{};
    for (u32 i = 0; i < set.count; ++i) {
        const auto& entry = set.entries[i];
        if (!entry.id) {
            facts[i].null = true;
            continue;
        }
        const auto& image = texture_cache.GetImage(entry.id);
        facts[i].proxy = entry.proxy || image.scene_proxy;
        facts[i].target = image.usage.render_target || image.usage.depth_target || image.usage.storage ||
                          image.usage.vo_surface || image.binding.is_target || image.binding.force_general;
        facts[i].moved = (moved_mask >> i) & 1u;
        facts[i].held = (set.held_mask >> i) & 1u;
    }
    texset_static.held_required = BbEngine::GxObjects::TexturesOwned();
    Static::Add(texset_static,
                Static::ClassifySet(std::span(facts.data(), set.count), texset_static.held_required));
}

void Rasterizer::RememberBeginTargets() {
    const auto& ids = begin_memo.signature.ids;
    for (u32 i = 0; i < ids.size(); ++i) {
        begin_memo.uids[i] = ids[i] ? texture_cache.ImageUid(ids[i]) : 0;
        begin_memo.backings[i] = ids[i] ? texture_cache.GetImage(ids[i]).backing : nullptr;
    }
    begin_memo.scene_generation = scene_targets->Generation();
}

bool Rasterizer::RevalidateBeginMemo(const BeginSignature& signature) {
    // Images were (un)registered since the memo: it holds when nothing else changed and every
    // target is still the same registered image with the same backing (its views, layouts).
    if (signature.generation == begin_memo.signature.generation || !MemoRevalidation() ||
        begin_memo.scene_generation != scene_targets->Generation()) {
        return false;
    }
    BeginSignature same = signature;
    same.generation = begin_memo.signature.generation;
    if (!(same == begin_memo.signature)) {
        return false;
    }
    for (u32 i = 0; i < signature.ids.size(); ++i) {
        const auto id = signature.ids[i];
        if (id && (!texture_cache.IsRegisteredImage(id, begin_memo.uids[i]) ||
                   texture_cache.GetImage(id).backing != begin_memo.backings[i])) {
            return false;
        }
    }
    begin_memo.signature.generation = signature.generation;
    ++begin_memo_revalidated;
    return true;
}

// bbport: a draw into the upscaler's output-size images (BeginRenderingFull's redirected passes):
// its scale, offset and full scissor from this draw's own viewport. Made for every draw, also
// those the render state memo continues a pass with: a UI pass mixes viewports, and the scale of
// the pass's first draw was kept for all of them.
void Rasterizer::UpdateUiTransform(const GraphicsPipeline* pipeline) {
    target_scale = {1.0f, 1.0f};
    target_offset = {0, 0};
    ui_full_scissor = {};
    if (!ui_pass.active) {
        return;
    }
    const auto& regs = Regs();
    const auto [gw, gh] = ui_pass.guest;
    const auto [ow, oh] = ui_pass.output;
    // The UI movie viewport is now 1920x1080 even when the scene is 960x540.
    // A native viewport (or native window-space UI vertices) must not be doubled
    // again. The final display copy still uses the guest render-size coordinates.
    const auto* fields = DrawFields(BbEngine::GxDrawState::Reader::UpdateUiTransform);
    const auto& viewport = fields ? fields->viewports0 : regs.viewports[0];
    const auto& vp_ctl = fields ? fields->viewport_control : regs.viewport_control;
    const bool clip_disabled = fields ? fields->IsClipDisabled() : regs.IsClipDisabled();
    const float vw = viewport.xscale * 2, vh = viewport.yscale * 2;
    const bool window_space = clip_disabled && !vp_ctl.xscale_enable && !vp_ctl.yscale_enable;
    const bool sharp_ui = UiComposition::StageScale(UiComposition::UiSize()) > 1.0f;
    const bool movie_viewport = UiComposition::NativeViewport(vw, vh);
    // Sharp UI: a viewport of its own inside the UI viewport (an item icon's rectangle, which the
    // game places in the movie viewport's pixels) is in those pixels too. Only the viewport over
    // the whole guest target is in the target's (render-size) pixels; scaled by the output over
    // the render size, the icons came out up to three times their size, spread from the top left.
    const bool inner_viewport =
        sharp_ui && !window_space && UiComposition::InnerViewport(vw, vh, gw, gh);
    const bool native_coordinates =
        ui_pass.native_ui && (movie_viewport || window_space || inner_viewport);
    // The stage's own 1920x1080 viewport is centred; the widened one (UiComposition::UiSize,
    // Widescreen on another screen shape) fills the image, its sides included. Vertices in
    // window space are in the UI viewport's pixels whatever the viewport registers still
    // hold (with Sharp UI the item icons were drawn twice their size from the top left).
    const bool stage_viewport = !(window_space && sharp_ui) &&
                                UiComposition::ViewportIs(vw, vh, {1920.0f, 1080.0f});
    const auto ui = stage_viewport ? std::array<float, 2>{1920.0f, 1080.0f} : UiComposition::UiSize();
    target_scale = UiComposition::Scale(gw, gh, ow, oh, native_coordinates, ui);
    // A 16:9 viewport of the output's size (Sharp UI) is stretched like the 1920x1080 one.
    if (native_coordinates && (BbSettings::Get().widescreen || ui[0] * 1080.0f != ui[1] * 1920.0f)) {
        const auto fit = UiComposition::Fit(ow, oh, ui);
        target_scale = fit.scale;
        target_offset = fit.offset;
        // A scissor over the whole guest target or viewport is the whole image: the
        // widened viewport can be wider than the scene's target it was set from.
        if (!stage_viewport && (ui[0] != 1920.0f || ui[1] != 1080.0f)) {
            ui_full_scissor = {std::min(u32(ui[0]), gw), std::min(u32(ui[1]), gh)};
        }
    }
    // BB_UI_VIEWPORT_LOG=1: each kind of draw of these passes once (vertex shader, viewport, the
    // pixels its vertices are taken in), to see which path a screen's pictures take.
    static const bool log = [] {
        const char* value = std::getenv("BB_UI_VIEWPORT_LOG");
        return value && value[0] == '1';
    }();
    if (log) {
        static std::unordered_set<u64> seen;
        const u32 space = !ui_pass.native_ui ? 0
                          : window_space     ? 1
                          : stage_viewport   ? 2
                          : movie_viewport   ? 3
                          : inner_viewport   ? 4
                                             : 5;
        const u64 vs = pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash;
        const u64 key = (vs * 0x9E3779B97F4A7C15ull) ^ (u64(std::lround(std::abs(vw))) << 36) ^
                        (u64(std::lround(std::abs(vh))) << 16) ^ space;
        if (seen.size() < 512 && seen.insert(key).second) {
            static constexpr const char* names[] = {
                "display pass",         "window space, UI viewport pixels",
                "stage 1920x1080",      "UI movie viewport",
                "own rectangle, UI viewport pixels", "guest target pixels"};
            std::printf("UI pass: vs %08llx viewport %.0fx%.0f at %.0f,%.0f%s: %s, scale %.3fx%.3f "
                        "offset %.0f,%.0f (guest %ux%u, image %ux%u)\n",
                        static_cast<unsigned long long>(vs), vw, vh,
                        viewport.xoffset - viewport.xscale, viewport.yoffset - viewport.yscale,
                        regs.IsClipDisabled() ? ", clip off" : "", names[space], target_scale[0],
                        target_scale[1], target_offset[0], target_offset[1], gw, gh, ow, oh);
        }
    }
}

RenderState Rasterizer::BeginRendering(const GraphicsPipeline* pipeline) {
    auto& dc = Dc();
    BB_SECTION(BeginRendering);
    // bbport: RenderStateMemo (see BeginMemo).
    const bool memo_on = !BbToggle::Disabled(BbToggle::RenderStateMemo) && !FrameCapture::Active();
    if (BbStats::enabled && ((begin_memo_hits + begin_memo_misses) & 0x3FFFF) == 0x3FFFF) {
        if (range_binds) {
            std::printf("Vertex and index binds by range: %llu looked up, %llu reused (%llu checked, "
                        "%llu differ)\n",
                        static_cast<unsigned long long>(range_binds),
                        static_cast<unsigned long long>(range_hits),
                        static_cast<unsigned long long>(range_checked),
                        static_cast<unsigned long long>(range_differ));
        }
        std::printf("Render state memo: %llu hits (%llu revalidated), %llu misses; texture sets: "
                    "%llu hits (%llu revalidated), %llu misses; lookups revalidated: textures "
                    "%llu, targets %llu\n",
                    static_cast<unsigned long long>(begin_memo_hits),
                    static_cast<unsigned long long>(begin_memo_revalidated),
                    static_cast<unsigned long long>(begin_memo_misses),
                    static_cast<unsigned long long>(texture_set_hits),
                    static_cast<unsigned long long>(texture_set_revalidated),
                    static_cast<unsigned long long>(texture_set_misses),
                    static_cast<unsigned long long>(texture_lookups_revalidated),
                    static_cast<unsigned long long>(target_lookups_revalidated));
        std::printf("  texture set misses: other key %llu, generation %llu, image check %llu, "
                    "other %llu\n",
                    (unsigned long long)texture_set_why[0], (unsigned long long)texture_set_why[1],
                    (unsigned long long)texture_set_why[2], (unsigned long long)texture_set_why[3]);
        std::printf("  texture set skips: unprepared %llu, no images %llu, over 16 images %llu, "
                    "storage or mip override %llu, memo off %llu\n",
                    (unsigned long long)texture_set_skip[0], (unsigned long long)texture_set_skip[1],
                    (unsigned long long)texture_set_skip[2], (unsigned long long)texture_set_skip[3],
                    (unsigned long long)texture_set_skip[4]);
        texture_set_skip = {};
        if (stageb_counts) {
            const u32 frame = BbStats::frame_number.load(std::memory_order_relaxed);
            char line[640];
            BbEngine::TexsetStatic::Format(line, sizeof line, texset_static, frame - texset_static_frame);
            std::printf("%s\n", line);
            texset_static = {};
            texset_static_frame = frame;
        }
        std::printf("  scene proxies sampled directly: %llu bindings\n",
                    static_cast<unsigned long long>(proxy_samples));
        std::printf("  samplers: %llu memo hits, %llu looked up\n",
                    static_cast<unsigned long long>(sampler_memo_hits),
                    static_cast<unsigned long long>(sampler_memo_misses));
        sampler_memo_hits = sampler_memo_misses = 0;
        proxy_samples = 0;
        texture_set_why = {};
        begin_memo_hits = begin_memo_misses = texture_set_hits = texture_set_misses = 0;
        begin_memo_revalidated = texture_set_revalidated = texture_lookups_revalidated = 0;
        target_lookups_revalidated = 0;
    }
    BeginSignature signature;
    if (memo_on) {
        const bool fast = whole_b.draw_carried && WholeBeginFast(pipeline);
        if (!fast) {
            signature = MakeBeginSignature(pipeline);
        }
        const auto& regs = Regs();
        bool usable = begin_memo.valid && scheduler.IsRenderingWith(begin_memo.state) &&
                      !regs.depth_render_control.depth_clear_enable &&
                      !regs.depth_render_control.stencil_clear_enable &&
                      (fast || signature == begin_memo.signature || RevalidateBeginMemo(signature));
        for (const auto id : fast ? begin_memo.signature.ids : signature.ids) {
            if (usable && id) {
                const auto& image = texture_cache.GetImage(id);
                usable = !image.binding.is_bound && !image.binding.needs_rebind;
            }
        }
        if (usable) {
            ++begin_memo_hits;
            attachment_feedback_loop = false;
            dc.push_data.scene_size = begin_memo.scene_size;
            target_scale = begin_memo.target_scale;
            target_offset=begin_memo.target_offset;
            ui_full_scissor = begin_memo.ui_full_scissor;
            // The same pass, not the same viewport: a UI pass mixes the movie viewport,
            // window-space vertices, the stage's viewport and item icons' own rectangles.
            ui_pass = begin_memo.ui_pass;
            if (ui_pass.active) {
                UpdateUiTransform(pipeline);
            }
            BbEngine::GxWholeTargets::BeginConfirmed(whole_t.chain);
            return begin_memo.state;
        }
        ++begin_memo_misses;
    }
    begin_memo.valid = false;
    RenderState state = BeginRenderingFull(pipeline);
    if (memo_on && !attachment_feedback_loop) {
        // (is_clear of the depth attachment shares its bytes with has_depth.)
        bool clears = state.depth_stencil_attachment.depth_clear ||
                      state.depth_stencil_attachment.stencil_clear;
        for (u32 i = 0; i < state.num_color_attachments; ++i) {
            clears |= state.color_attachments[i].is_clear != 0;
        }
        if (!clears) {
            // Recomputed after the full path: it may have started the scene (scene_started).
            begin_memo = {true, MakeBeginSignature(pipeline), state, dc.push_data.scene_size,
                          target_scale,target_offset,ui_full_scissor};
            begin_memo.ui_pass = ui_pass;
            RememberBeginTargets();
            BbEngine::GxWholeTargets::BeginConfirmed(whole_t.chain);
        }
    }
    return state;
}

RenderState Rasterizer::BeginRenderingFull(const GraphicsPipeline* pipeline) {
    auto& dc = Dc();
    attachment_feedback_loop = false;
    using VulkanUpscalerTarget = TemporalUpscaler::Target;
    VulkanUpscalerTarget redirect{};
    bool color_redirected = false, depth_redirected = false;
    std::pair<u32, u32> guest_extent{1, 1};
    std::pair<vk::ImageView, vk::ImageLayout> original_color{};
    const auto& regs = Regs();
    const auto& key = pipeline->GetGraphicsKey();
    if (std::popcount(key.mrt_mask & 0x7f) >= 5 && db_desc.first &&
        scene_targets->EligibleScene(texture_cache.GetImage(db_desc.first))) scene_started = true;
    // A proxy attachment cannot represent MSAA or a feedback loop that reads the
    // same image through the guest's native descriptor during this draw.
    bool reduced = scene_started && upscaler->RasterScaling() && key.num_samples == 1;
    // BB_SCENE_DEBUG=<file>: once the file exists, why the passes of one frame keep the
    // native size (see NoteFrameStart).
    const bool debug_pass = scene_debug_frame && scene_started;
    std::string why;
    if (debug_pass) {
        why = fmt::format("pass vs {:08x} ps {:08x} mrt {:#x} samples {} raster_scaling {}:",
                          pipeline->GetStage(Shader::SwStage::Vertex).pgm_hash,
                          key.mrt_mask ? pipeline->GetStage(Shader::SwStage::Fragment).pgm_hash
                                       : 0,
                          key.mrt_mask, u32(key.num_samples), upscaler->RasterScaling());
    }
    // Only this pass's attachments: slots past the mask's width keep earlier passes' targets,
    // often the G-buffer images the lighting passes sample (bound), which kept those native.
    const u32 num_attachments = BbToggle::Disabled(BbToggle::SceneAttachmentsOnly)
                                    ? u32(cb_descs.size())
                                    : u32(std::bit_width(key.mrt_mask));
    // All attachments of a reduced pass share one proxy size (scene or half resolution).
    std::optional<SceneResolution::Size> pass_size;
    const auto same_size = [&](const VideoCore::Image& image, u32 level) {
        const auto proxy = scene_targets->ProxySize(image, level);
        if (!pass_size) pass_size = proxy;
        return *pass_size == proxy;
    };
    for (u32 cb = 0; cb < num_attachments; ++cb) {
        const auto& [id, desc] = cb_descs[cb];
        if (id) {
            const auto& image = texture_cache.GetImage(id);
            // Mip levels of eligible chains have their own proxies (SceneTargets::Get).
            if (!scene_targets->Eligible(image) || image.binding.is_bound ||
                image.binding.needs_rebind || desc.view_info.range.base.layer ||
                !same_size(image, desc.view_info.range.base.level)) reduced = false;
            if (debug_pass) {
                why += fmt::format(" [{} {}x{} eligible {} bound {} rebind {} level {} layer {}]",
                                   vk::to_string(image.info.pixel_format), image.info.size.width,
                                   image.info.size.height, scene_targets->Eligible(image),
                                   u32(image.binding.is_bound), u32(image.binding.needs_rebind),
                                   desc.view_info.range.base.level,
                                   desc.view_info.range.base.layer);
            }
        }
    }
    if (db_desc.first && (!scene_targets->Eligible(texture_cache.GetImage(db_desc.first)) ||
                          !same_size(texture_cache.GetImage(db_desc.first), 0))) {
        reduced = false;
    }
    if (debug_pass) {
        if (db_desc.first) {
            const auto& depth = texture_cache.GetImage(db_desc.first);
            why += fmt::format(" depth [{} {}x{} eligible {}]",
                               vk::to_string(depth.info.pixel_format), depth.info.size.width,
                               depth.info.size.height, scene_targets->Eligible(depth));
        }
        std::printf("Scene pass: reduced %d %s\n", reduced, why.c_str());
    }
    dc.push_data.scene_size = reduced ? SceneResolution::Pack(scene_targets->Size()) : 0;
    if (BbStats::enabled) {
        BbStats::reduced_draws.fetch_add(reduced, std::memory_order_relaxed);
        BbStats::scene_draws.fetch_add(scene_started, std::memory_order_relaxed);
    }
    RenderState state;
    state.width = instance.GetMaxFramebufferWidth();
    state.height = instance.GetMaxFramebufferHeight();
    state.num_layers = std::numeric_limits<u16>::max();
    state.num_color_attachments = std::bit_width(key.mrt_mask);
    std::array<BbEngine::ImageBounds::Extent, AmdGpu::NUM_COLOR_BUFFERS + 1> real_extent;
    real_extent.fill({~0u, ~0u, 1});
    const auto backing_extent = [](const VideoCore::Image& image, u32 mip) {
        const auto& e = image.backing->image.image_ci.extent;
        return BbEngine::ImageBounds::MipExtent({e.width, e.height, 1}, mip);
    };
    for (auto cb = 0u; cb < state.num_color_attachments; ++cb) {
        auto& [image_id, desc] = cb_descs[cb];
        if (!image_id) {
            state.color_attachments[cb] = {};
            continue;
        }
        auto* image = &texture_cache.GetImage(image_id);
        if (image->binding.needs_rebind) {
            last_targets[cb].generation = ~0ULL; // FindImage may rewrite the description
            BbEngine::GxWholeTargets::Rebound(whole_t.chain);
            BbEngine::TargetRun::Drop(target_run_saved, BbEngine::TargetRun::Rebound);
            image_id = dc.bound_images.emplace_back(texture_cache.FindImage(desc));
            image = &texture_cache.GetImage(image_id);
            if (cb == 0) {
                cb0_uid = image->image_uid;
            }
        }
        texture_cache.UpdateImage(image_id);
        runtime.SetBackingSamples(image, key.color_samples[cb]);
        const auto& image_view = texture_cache.FindRenderTarget(image_id, desc);
        const auto slice = image_view.info.range.base.layer;
        const auto mip = image_view.info.range.base.level;

        const auto& col_buf = regs.color_buffers[cb];
        const bool is_clear = texture_cache.IsMetaCleared(col_buf.CmaskAddress(), slice);
        texture_cache.TouchMeta(col_buf.CmaskAddress(), slice, false);

        if (reduced) {
            // The native image is resolved lazily when a shader/copy actually reads it.
        } else if (image->binding.is_bound) {
            ASSERT_MSG(!image->binding.force_general,
                       "Having image both as storage and render target is unsupported");
            runtime.FlushBarriers();
            dc.needs_barrier |=
                runtime.Transit(image,
                                instance.IsAttachmentFeedbackLoopLayoutSupported()
                                    ? vk::ImageLayout::eAttachmentFeedbackLoopOptimalEXT
                                    : vk::ImageLayout::eGeneral,
                                vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                vk::AccessFlagBits2::eColorAttachmentWrite |
                                    vk::AccessFlagBits2::eColorAttachmentRead);
            attachment_feedback_loop = true;
        } else {
            dc.needs_barrier |= runtime.Transit(image, vk::ImageLayout::eColorAttachmentOptimal,
                                             vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                             vk::AccessFlagBits2::eColorAttachmentWrite |
                                                 vk::AccessFlagBits2::eColorAttachmentRead,
                                             desc.view_info.range);
        }

        state.width = std::min<u32>(state.width, std::max(image->info.size.width >> mip, 1u));
        state.height = std::min<u32>(state.height, std::max(image->info.size.height >> mip, 1u));
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);
        real_extent[cb] = backing_extent(*image, mip);

        const auto clear_value =
            is_clear ? LiverpoolToVK::ColorBufferClearValue(col_buf) : vk::ClearValue{};
        auto& attachment = state.color_attachments[cb];
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image->backing->state.layout;
        attachment.clear_value = clear_value.color.uint32;
        attachment.is_clear = is_clear;

        if (reduced) {
            const auto target = scene_targets->Attachment(image_id, desc.view_info);
            attachment.image_view = target.view;
            attachment.image_layout = target.layout;
            real_extent[cb] = {target.extent.width, target.extent.height, 1};
        }
        image->usage.render_target = 1u;
        if (cb == 0 && upscaler->Enabled()) {
            color_redirected = upscaler->RedirectColor(image_id, desc.view_info, redirect);
            if (color_redirected) {
                guest_extent = {image->info.size.width, image->info.size.height};
                original_color = {attachment.image_view, attachment.image_layout};
                attachment.image_view = redirect.view;
                attachment.image_layout = redirect.layout;
            }
        }
    }
    for (u32 cb = state.num_color_attachments; cb < state.color_attachments.size(); ++cb) {
        state.color_attachments[cb] = {};
    }

    if (auto image_id = db_desc.first; image_id) {
        auto& desc = db_desc.second;
        const auto* fields = DrawFields(BbEngine::GxDrawState::Reader::BeginRenderingFull);
        const auto& depth_ctl = fields ? fields->depth_control : regs.depth_control;
        const auto htile_address = regs.depth_htile_data_base.GetAddress();
        const auto& image_view = texture_cache.FindDepthTarget(image_id, desc);
        auto& image = texture_cache.GetImage(image_id);

        const auto slice = image_view.info.range.base.layer;
        const bool is_depth_clear =
            (regs.depth_render_control.depth_clear_enable && depth_ctl.depth_enable &&
             depth_ctl.depth_write_enable) ||
            texture_cache.IsMetaCleared(htile_address, slice);
        const bool is_stencil_clear = regs.depth_render_control.stencil_clear_enable;
        texture_cache.TouchMeta(htile_address, slice, false);
        ASSERT(desc.view_info.range.extent.levels == 1 && !image.binding.needs_rebind);

        const bool has_stencil = image.info.props.has_stencil;
        // Stencil writes can be enabled while depth writes are off.
        const bool stencil_write =
            has_stencil && depth_ctl.stencil_enable && !desc.view_info.is_storage;
        const auto new_layout = desc.view_info.is_storage
                                    ? has_stencil ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                                  : vk::ImageLayout::eDepthAttachmentOptimal
                                : stencil_write
                                    ? vk::ImageLayout::eDepthReadOnlyStencilAttachmentOptimal
                                : has_stencil ? vk::ImageLayout::eDepthStencilReadOnlyOptimal
                                              : vk::ImageLayout::eDepthReadOnlyOptimal;
        if (!reduced) dc.needs_barrier |= runtime.Transit(&image, new_layout,
                                         vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                             vk::PipelineStageFlagBits2::eLateFragmentTests,
                                         vk::AccessFlagBits2::eDepthStencilAttachmentWrite |
                                             vk::AccessFlagBits2::eDepthStencilAttachmentRead,
                                         desc.view_info.range);

        state.width = std::min<u32>(state.width, image.info.size.width);
        state.height = std::min<u32>(state.height, image.info.size.height);
        state.num_layers = std::min<u32>(state.num_layers, image_view.info.range.extent.layers);
        real_extent[AmdGpu::NUM_COLOR_BUFFERS] = backing_extent(image, 0);

        auto& attachment = state.depth_stencil_attachment;
        attachment.image_view = *image_view.image_view;
        attachment.image_layout = image.backing->state.layout;
        attachment.clear_value = {};
        attachment.is_clear = 0;

        if (regs.depth_buffer.DepthValid()) {
            attachment.clear_value[0] = is_depth_clear ? std::bit_cast<u32>(regs.depth_clear) : 0u;
            attachment.has_depth = true;
            attachment.depth_clear = is_depth_clear;
        }
        if (regs.depth_buffer.StencilValid()) {
            attachment.clear_value[1] = is_stencil_clear ? regs.stencil_clear : 0u;
            attachment.has_stencil = true;
            attachment.stencil_clear = is_stencil_clear;
        }

        if (reduced) {
            const auto target = scene_targets->Attachment(image_id, desc.view_info);
            attachment.image_view = target.view;
            attachment.image_layout = target.layout;
            real_extent[AmdGpu::NUM_COLOR_BUFFERS] = {target.extent.width, target.extent.height, 1};
        }
        image.usage.depth_target = true;
        if (upscaler->Enabled()) {
            VulkanUpscalerTarget depth_redirect;
            depth_redirected = upscaler->RedirectDepth(image_id, depth_redirect);
            if (depth_redirected) {
                guest_extent = {image.info.size.width, image.info.size.height};
                attachment.image_view = depth_redirect.view;
                attachment.image_layout = depth_redirect.layout;
                redirect = depth_redirect;
            }
        }
    } else {
        state.depth_stencil_attachment = {};
    }

    // bbport: a pass drawn into the upscaler's output-size images (UI, display pass): every
    // attachment must be redirected, viewports and scissors are scaled.
    target_scale = {1.0f, 1.0f};
    target_offset={0,0};
    ui_full_scissor = {};
    ui_pass = {};
    if (color_redirected || depth_redirected) {
        u32 color_targets = 0;
        for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
            color_targets += state.color_attachments[cb].image_view ? 1 : 0;
        }
        const bool has_depth = bool(db_desc.first);
        if ((color_targets > 0 && !color_redirected) || (has_depth && !depth_redirected) ||
            color_targets > 1) {
            static u32 warned = 0;
            if (warned < 8) {
                ++warned;
                const auto describe = [&](VideoCore::ImageId id) {
                    if (!id) {
                        return std::string{"-"};
                    }
                    const auto& info = texture_cache.GetImage(id).info;
                    return fmt::format("{:#x} {}x{} {}", info.guest_address, info.size.width,
                                       info.size.height, vk::to_string(info.pixel_format));
                };
                std::printf("Upscaler: pass not redirected (color %s: %s, depth %s: %s, %u "
                            "targets)\n",
                            color_redirected ? "yes" : "no", describe(cb_descs[0].first).c_str(),
                            depth_redirected ? "yes" : "no", describe(db_desc.first).c_str(),
                            state.num_color_attachments);
            }
            if (color_redirected) {
                state.color_attachments[0].image_view = original_color.first;
                state.color_attachments[0].image_layout = original_color.second;
            }
            if (depth_redirected) {
                auto& depth_image = texture_cache.GetImage(db_desc.first);
                state.depth_stencil_attachment.image_view =
                    *texture_cache.FindDepthTarget(db_desc.first, db_desc.second).image_view;
                state.depth_stencil_attachment.image_layout = depth_image.backing->state.layout;
            }
        } else {
            state.width = redirect.width;
            state.height = redirect.height;
            if (color_redirected) {
                real_extent[0] = {redirect.width, redirect.height, 1};
            }
            if (depth_redirected) {
                real_extent[AmdGpu::NUM_COLOR_BUFFERS] = {redirect.width, redirect.height, 1};
            }
            // Viewports and scissors follow each draw's viewport (UpdateUiTransform).
            ui_pass = {true, redirect.native_ui, {guest_extent.first, guest_extent.second},
                       {redirect.width, redirect.height}};
            UpdateUiTransform(pipeline);
        }
    }

    if (state.num_layers == std::numeric_limits<u16>::max()) {
        state.num_layers = 1;
    }

    if (reduced) {
        // Half-resolution passes keep the scene's factor (proxy / native = scene / 1920).
        const auto size = scene_targets->Size();
        const auto proxy = pass_size.value_or(size);
        state.width = proxy.width;
        state.height = proxy.height;
        const auto native = SceneResolution::Native();
        target_scale = {float(size.width) / float(native.width), float(size.height) / float(native.height)};
        ui_pass.active = false; // the memo keeps this scale for the pass
    }
    {
        namespace Bounds = BbEngine::ImageBounds;
        Bounds::Extent area{state.width, state.height, 1};
        for (const auto& e : real_extent) {
            area = Bounds::AreaOf(area, e);
        }
        if (area.width != state.width || area.height != state.height) {
            if (Bounds::Get().ShouldReport(Bounds::Site::RenderArea)) {
                std::printf("Bounds: %s %ux%u over attachments as small as %ux%u (reduced %d, redirected %d/%d); "
                            "clamped\n",
                            Bounds::SiteName(Bounds::Site::RenderArea), u32(state.width), u32(state.height),
                            area.width, area.height, int(reduced), int(color_redirected), int(depth_redirected));
                std::fflush(stdout);
            }
            state.width = u16(area.width);
            state.height = u16(area.height);
        }
    }
    if (FrameCapture::Active()) {
        std::array<const VideoCore::ImageInfo*, AmdGpu::NUM_COLOR_BUFFERS> colors{};
        for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
            if (cb_descs[cb].first) {
                colors[cb] = &texture_cache.GetImage(cb_descs[cb].first).info;
            }
        }
        const auto* depth =
            db_desc.first ? &texture_cache.GetImage(db_desc.first).info : nullptr;
        FrameCapture::BeginPass(colors.data(), state.num_color_attachments, depth);
    }
    // bbport: object motion vector attachment of G-buffer pipelines.
    if (key.motion_vectors & Shader::MotionVectors::VertexOutputs) {
        object_motion->Attach(state, state.width, state.height);
    }
    return state;
}

void Rasterizer::Resolve() {
    const auto& mrt0_hint = CbExtent(0);
    const auto& mrt1_hint = CbExtent(1);
    VideoCore::TextureCache::ImageDesc mrt0_desc{Regs().color_buffers[0], mrt0_hint};
    VideoCore::TextureCache::ImageDesc mrt1_desc{Regs().color_buffers[1], mrt1_hint};
    auto& mrt0_image = texture_cache.GetImage(texture_cache.FindImage(mrt0_desc, true));
    auto& mrt1_image = texture_cache.GetImage(texture_cache.FindImage(mrt1_desc, true));

    ScopeMarkerBegin(fmt::format("Resolve:MRT0={:#x}:MRT1={:#x}",
                                 Regs().color_buffers[0].Address(),
                                 Regs().color_buffers[1].Address()));
    runtime.ResolveImage(&mrt0_image, &mrt1_image, mrt0_desc.view_info.range,
                         mrt1_desc.view_info.range);
    ScopeMarkerEnd();
}

void Rasterizer::DepthStencilCopy(bool is_depth, bool is_stencil) {
    auto& regs = Regs();
    const auto* fields = DrawFields(BbEngine::GxDrawState::Reader::DepthStencilCopy);
    const auto& depth_ctl = fields ? fields->depth_control : regs.depth_control;

    auto read_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, depth_ctl,
        regs.depth_htile_data_base.GetAddress(), DbExtent(), false);
    auto write_desc = VideoCore::TextureCache::ImageDesc(
        regs.depth_buffer, regs.depth_view, depth_ctl,
        regs.depth_htile_data_base.GetAddress(), DbExtent(), true);

    auto& read_image = texture_cache.GetImage(texture_cache.FindImage(read_desc));
    auto& write_image = texture_cache.GetImage(texture_cache.FindImage(write_desc));

    VideoCore::SubresourceRange sub_range;
    sub_range.base.layer = Regs().depth_view.slice_start;
    sub_range.extent.layers = Regs().depth_view.NumSlices() - sub_range.base.layer;

    ScopeMarkerBegin(fmt::format(
        "DepthStencilCopy:DR={:#x}:SR={:#x}:DW={:#x}:SW={:#x}", regs.depth_buffer.DepthAddress(),
        regs.depth_buffer.StencilAddress(), regs.depth_buffer.DepthWriteAddress(),
        regs.depth_buffer.StencilWriteAddress()));

    runtime.CopyDepthStencil(&read_image, &write_image, sub_range);

    ScopeMarkerEnd();
}

void Rasterizer::FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds, bool waited) {
    NoteConstantsWritten();
    DrainDrawPipe();
    ASSERT_MSG(address % 4 == 0 && num_bytes % 4 == 0,
               "FillBuffer address and size must be a multiple of 4 bytes");
    if (!is_gds) {
        texture_cache.ClearMeta(address);
        // bbport BB_GUEST_IN_PLACE: memory the GPU uses in place is filled by the GPU in stream order
        // (a fill on the CPU now would land before earlier draws read the old data). Elsewhere
        // (VRAM copies, unbound memory: shader code, descriptors this thread reads) on the CPU in
        // decode order, as before; the VRAM copy follows through write tracking.
        if (!buffer_cache.IsAnyInPlace(address, num_bytes) &&
            !buffer_cache.IsRegionGpuModified(address, num_bytes)) {
            if (!waited) {
                WaitBeforeDmaStore(address, num_bytes, 0, 0);
            }
            BbFreeCheck::Check(address, num_bytes, &value, BbFreeCheck::DmaFill);
            if (homes && constant_homes != BbEngine::GxConstantHomes::Off) {
                HomesCopyIn(address, num_bytes, nullptr, true, value);
            }
            u32* buffer = std::bit_cast<u32*>(address);
            std::fill(buffer, buffer + (num_bytes / sizeof(u32)), value);
            BbWriteLog::Note(address, buffer, num_bytes, BbWriteLog::Dma);
            if (!VideoCore::WriteTracking()) {
                NoteAssetWrite(address, num_bytes);
            }
            if (homes && constant_homes != BbEngine::GxConstantHomes::Off) {
                BbEngine::GxObjects::HomesCopyWindow(0, 0);
            }
            return;
        }
        if (homes && constant_homes != BbEngine::GxConstantHomes::Off) {
            HomesWrittenOnGpu(address, num_bytes);
        }
    }
    const auto [buffer, offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (is_gds) {
            return {buffer_cache.GetGdsBuffer(), address};
        }
        return buffer_cache.ObtainBuffer(address, num_bytes, true);
    }();
    runtime.FillBuffer(buffer, offset, num_bytes, value);
}

bool Rasterizer::DmaMayWriteOnCpu(VAddr dst, u32 num_bytes) {
    // The first condition of both: false only where they record a GPU fill or copy. The model
    // of 0.3 keeps its waits (the new memory and translation model only).
    if (!VideoCore::GuestInPlace()) {
        return true;
    }
    return !buffer_cache.IsAnyInPlace(dst, num_bytes) &&
           !buffer_cache.IsRegionGpuModified(dst, num_bytes);
}

bool Rasterizer::DmaWritesOnCpu(VAddr dst, u32 num_bytes, bool fill, VAddr src, bool src_gds) {
    static const bool all = [] {
        const char* env = std::getenv("BB_DMA_WAITS");
        return env && std::string_view{env} == "all";
    }();
    bool on_cpu = true;
    if (!all) {
        // FillBuffer's and CopyBuffer's tests for their CPU store.
        on_cpu = !buffer_cache.IsAnyInPlace(dst, num_bytes) &&
                 !buffer_cache.IsRegionGpuModified(dst, num_bytes) &&
                 (fill || (!src_gds && !buffer_cache.IsRegionGpuModified(src, num_bytes) &&
                           !texture_cache.FindImageFromRange(src, num_bytes)));
    }
    if (BbStats::enabled) {
        (on_cpu ? BbStats::dma_on_cpu : BbStats::dma_on_gpu).fetch_add(1, std::memory_order_relaxed);
    }
    return on_cpu;
}

void Rasterizer::WaitBeforeDmaStore(VAddr dst, u32 num_bytes, VAddr src, u32 src_size) {
    WaitHostCopiesFor(dst, num_bytes, BbStats::WaitDma);
    WaitDeferredSignalsFor(BbStats::WaitDma, dst, num_bytes, src, src_size);
}

void Rasterizer::CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds,
                            bool waited) {
    NoteConstantsWritten();
    DrainDrawPipe();
    // bbport BB_GUEST_IN_PLACE: see FillBuffer (in place: the GPU, in stream order).
    if (!dst_gds && !buffer_cache.IsAnyInPlace(dst, num_bytes) &&
        !buffer_cache.IsRegionGpuModified(dst, num_bytes)) {
        if (!src_gds && !buffer_cache.IsRegionGpuModified(src, num_bytes) &&
            !texture_cache.FindImageFromRange(src, num_bytes)) {
            if (!waited) {
                WaitBeforeDmaStore(dst, num_bytes, src, num_bytes);
            }
            // Both buffers were not transferred to GPU yet. Can safely copy in host memory.
            BbFreeCheck::Check(dst, num_bytes, std::bit_cast<const void*>(src), BbFreeCheck::DmaCopy);
            if (homes && constant_homes != BbEngine::GxConstantHomes::Off) {
                HomesCopyIn(dst, num_bytes, std::bit_cast<const void*>(src), false, 0);
            }
            std::memcpy(std::bit_cast<void*>(dst), std::bit_cast<void*>(src), num_bytes);
            BbWriteLog::Note(dst, std::bit_cast<const void*>(dst), num_bytes, BbWriteLog::Dma);
            if (!VideoCore::WriteTracking()) {
                NoteAssetWrite(dst, num_bytes);
            }
            if (homes && constant_homes != BbEngine::GxConstantHomes::Off) {
                BbEngine::GxObjects::HomesCopyWindow(0, 0);
            }
            return;
        }
    }
    if (!dst_gds && homes && constant_homes != BbEngine::GxConstantHomes::Off) {
        HomesWrittenOnGpu(dst, num_bytes);
    }
    {
        const VideoCore::InvalidateReason reason{"DMA copy"};
        texture_cache.InvalidateMemoryFromGPU(dst, num_bytes);
    }
    const auto* gds_buffer = buffer_cache.GetGdsBuffer();
    const auto [src_buffer, src_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (src_gds) {
            return {gds_buffer, src};
        }
        return buffer_cache.ObtainBuffer(src, num_bytes, false, true);
    }();
    const auto [dst_buffer, dst_offset] = [&] -> std::pair<const VideoCore::Buffer*, u64> {
        if (dst_gds) {
            return {gds_buffer, dst};
        }
        return buffer_cache.ObtainBuffer(dst, num_bytes, true, true);
    }();
    const vk::BufferCopy copy = {
        .srcOffset = src_offset,
        .dstOffset = dst_offset,
        .size = num_bytes,
    };
    runtime.CopyBuffer(src_buffer, dst_buffer, std::span{&copy, 1});
}

u32 Rasterizer::ReadDataFromGds(u32 gds_offset) {
    DrainDrawPipe();
    auto* gds_buf = buffer_cache.GetGdsBuffer();
    u32 value;
    std::memcpy(&value, gds_buf->mapped_data.data() + gds_offset, sizeof(u32));
    return value;
}

bool Rasterizer::InvalidateMemory(VAddr addr, u64 size, bool assume_locks) {
    DrainDrawPipe();
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.InvalidateMemory(addr, size, assume_locks);
    texture_cache.InvalidateMemory(addr, size);
    return true;
}

void Rasterizer::NoteAssetWrite(VAddr addr, u64 size) {
    const VideoCore::InvalidateReason reason{"asset or DMA"};
    buffer_cache.NoteAssetWrite(addr, size);
    InvalidateAfterWrite(addr, size);
}

void Rasterizer::InvalidateAfterWrite(VAddr addr, u64 size) {
    if (VideoCore::WriteTracking() || !buffer_cache.IsRegionGpuModified(addr, size)) {
        InvalidateMemory(addr, size);
        return;
    }
    // GPU data beside the bytes the CPU wrote lives in VRAM: an invalidation would read it back
    // (a 512 KiB window, whole pages) and upload pages over what the GPU writes meanwhile.
    // Exactly the CPU's bytes go into VRAM instead; images over them are refreshed.
    DrainDrawPipe();
    buffer_cache.NotePreciseUpload(addr, size);
    texture_cache.InvalidateMemory(addr, size);
}

void Rasterizer::NoteCommandWrite(VAddr addr, const void* data, u64 size, bool recording_thread) {
    NoteConstantsWritten();
    const VideoCore::InvalidateReason reason{"command"};
    if (VideoCore::WriteTracking() || !IsMapped(addr, size)) {
        return; // tracking catches it, or the GPU does not use it
    }
    if (!recording_thread) {
        DrainDrawPipe();
    }
    buffer_cache.DropShadows(addr, size);
    // An invalidation would read the GPU's data back over these bytes first (a readback).
    if (!buffer_cache.UpdateGpuWritten(addr, std::span{static_cast<const u8*>(data), size})) {
        buffer_cache.InvalidateMemory(addr, size, recording_thread);
    }
    texture_cache.InvalidateMemory(addr, size);
}

void Rasterizer::OnCpuWrite(VAddr addr, u64 size) {
    const VideoCore::InvalidateReason reason{"CPU note"};
    BbStats::cpu_write_notes.fetch_add(1, std::memory_order_relaxed);
    BbStats::cpu_write_note_bytes.fetch_add(size, std::memory_order_relaxed);
    if (IsMapped(addr, size)) {
        InvalidateAfterWrite(addr, size);
        buffer_cache.NoteCpuWriteRange(addr, size);
    }
}

bool Rasterizer::FaultSkipsTextureCache() {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_FAULT_SKIP_TEXTURES");
        return !(env && env[0] == '0');
    }();
    return enabled;
}

bool Rasterizer::OnWriteFault(VAddr addr, bool assume_locks, u64 guest_rip) {
    const VideoCore::InvalidateReason reason{"page fault"};
    DrainDrawPipe();
    // bbport: within the faulting page. 8 bytes from a write to the last bytes of a mapping
    // reached past its end: IsMapped failed and the fault went unhandled (the game ended).
    const u64 size = std::min<u64>(8, VideoCore::PageManager::GetNextPageAddr(addr) - addr);
    static const bool census = BbEngine::VertexCensus::On();
    const bool in_sealed = census && BbEngine::GxObjects::SealedAt(addr);
    // bbport: a page no tracked image watches (a buffer's page: most faults) needs nothing from
    // the texture cache, whose lock the draw recording thread holds while it creates or uploads
    // an image: a guest thread writing its constants waited for that (0.6 s with memory short:
    // the frame with it). Images learn of CPU writes through their own page protection only
    // (WatchedPages). BB_FAULT_SKIP_TEXTURES=0: the lock is taken for every fault, as before.
    if (FaultSkipsTextureCache() && !texture_cache.WatchesPages(addr, size)) {
        if (!IsMapped(addr, size)) {
            return false;
        }
        buffer_cache.InvalidateMemory(addr, size, assume_locks);
    } else if (!InvalidateMemory(addr, size, assume_locks)) {
        return false;
    }
    buffer_cache.ExtendWriteFault(addr, guest_rip);
    if (in_sealed) {
        BbEngine::GxObjects::NoteSealedFault(BbEngine::GxObjects::SealedAt(addr));
    }
    return true;
}

bool Rasterizer::ReadMemory(VAddr addr, u64 size, bool assume_locks) {
    DrainDrawPipe();
    if (!IsMapped(addr, size)) {
        // Not GPU mapped memory, can skip invalidation logic entirely.
        return false;
    }
    buffer_cache.ReadMemory(addr, size, false, assume_locks);
    return true;
}

void Rasterizer::ProcessDownloadImages() {
    DrainDrawPipe();
    texture_cache.ProcessDownloadImages();
}

bool Rasterizer::IsMapped(VAddr addr, u64 size) {
    if (size == 0) {
        // There is no memory, so not mapped.
        return false;
    }
    if (static_cast<u64>(addr) > std::numeric_limits<u64>::max() - size) {
        // Memory range wrapped the address space, cannot be mapped.
        return false;
    }
    const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);

    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    return boost::icl::contains(mapped_ranges, range);
}

void Rasterizer::MapMemory(VAddr addr, u64 size) {
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges += decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
    buffer_cache.NotePreuploadMapping(addr, size, true);
}

void Rasterizer::RegisterMemory(VAddr addr, u64 size) {
    page_manager.OnGpuMap(addr, size);
}

void Rasterizer::UnmapMemory(VAddr addr, u64 size) {
    BbEngine::GxObjects::NoteHomesUnmap(addr, size);
    buffer_cache.NotePreuploadMapping(addr, size, false);
    buffer_cache.UnmapInPlace(addr, size);
    buffer_cache.DropTwins(addr, size);
    DrainDrawPipe();
    buffer_cache.InvalidateMemory(addr, size);
    texture_cache.UnmapMemory(addr, size);
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges -= decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
}

namespace {
namespace Dss = BbEngine::DynamicStateSkip;

#define BB_DSS_FIELD(field)                                                                        \
    Dss::WordRange {                                                                               \
        u32(offsetof(AmdGpu::Regs, field) / sizeof(u32)),                                          \
            u32((sizeof(AmdGpu::Regs::field) + sizeof(u32) - 1) / sizeof(u32))                     \
    }
constexpr std::array kDssRanges{
    BB_DSS_FIELD(depth_render_control), BB_DSS_FIELD(depth_bounds_min),
    BB_DSS_FIELD(depth_bounds_max),     BB_DSS_FIELD(screen_scissor),
    BB_DSS_FIELD(depth_buffer),         BB_DSS_FIELD(window_offset),
    BB_DSS_FIELD(window_scissor),       BB_DSS_FIELD(generic_scissor),
    BB_DSS_FIELD(viewport_scissors),    BB_DSS_FIELD(primitive_restart_index),
    BB_DSS_FIELD(blend_constants),      BB_DSS_FIELD(stencil_control),
    BB_DSS_FIELD(stencil_ref_front),    BB_DSS_FIELD(stencil_ref_back),
    BB_DSS_FIELD(viewports),            BB_DSS_FIELD(depth_control),
    BB_DSS_FIELD(clipper_control),      BB_DSS_FIELD(polygon_control),
    BB_DSS_FIELD(viewport_control),     BB_DSS_FIELD(line_control),
    BB_DSS_FIELD(mode_control),         BB_DSS_FIELD(enable_primitive_restart),
    BB_DSS_FIELD(poly_offset),          BB_DSS_FIELD(primitive_type),
};
#undef BB_DSS_FIELD
static_assert(Dss::TotalWords(kDssRanges) <= Dss::kMaxRegWords);

constexpr u32 kDssExtraWords = 12 + AmdGpu::NUM_COLOR_BUFFERS;
static_assert(kDssExtraWords <= Dss::kMaxExtraWords);
static_assert(sizeof(vk::ColorComponentFlags) == sizeof(u32));

struct DynamicStateSkipState {
    std::atomic<u8> mode{Dss::Off};
    bool census = false;
    BbEngine::Batch::Step* step = nullptr;
    Dss::Snapshot snapshot{};
    Dss::Totals totals{};

    DynamicStateSkipState() {
        const auto mode_value = Dss::Mode(BbEngine::Batch::Switch("LANTERN_DYNAMIC_STATE_SKIP"));
        mode.store(mode_value, std::memory_order_relaxed);
        census = Lantern::DrawDiag();
        if (mode_value != Dss::Off) {
            step = BbEngine::Batch::Register("dynamic state skip (unchanged inputs: kept state vs computed)",
                                             BbEngine::Batch::Mode(mode_value));
        }
    }
};
DynamicStateSkipState g_dss;
Dss::ThreadTally& DssTally() {
    thread_local Dss::ThreadTally tally{&g_dss.totals};
    return tally;
}

u64 DssDrawNumber() {
    return g_dss.totals.published[Dss::Draws].load(std::memory_order_relaxed) +
           DssTally().counts[Dss::Draws];
}

struct DssField {
    const char* name = nullptr;
    const void* kept = nullptr;
    const void* computed = nullptr;
    u32 bytes = 0;
};

DssField DssFirstDifference(const DynamicState& kept, const DynamicState& computed) {
#define BB_DSS_SAME(field)                                                                         \
    if (!(kept.field == computed.field)) {                                                         \
        return {#field, &kept.field, &computed.field, u32(sizeof(kept.field))};                    \
    }
    if (!std::ranges::equal(kept.viewports, computed.viewports)) {
        return {"viewports", kept.viewports.data(), computed.viewports.data(),
                u32(std::min(kept.viewports.size(), computed.viewports.size()) * sizeof(vk::Viewport))};
    }
    if (!std::ranges::equal(kept.scissors, computed.scissors)) {
        return {"scissors", kept.scissors.data(), computed.scissors.data(),
                u32(std::min(kept.scissors.size(), computed.scissors.size()) * sizeof(vk::Rect2D))};
    }
    BB_DSS_SAME(depth_test_enabled)
    BB_DSS_SAME(depth_write_enabled)
    BB_DSS_SAME(depth_compare_op)
    BB_DSS_SAME(depth_bounds_test_enabled)
    BB_DSS_SAME(depth_bounds_min)
    BB_DSS_SAME(depth_bounds_max)
    BB_DSS_SAME(depth_bias_enabled)
    BB_DSS_SAME(depth_bias_constant)
    BB_DSS_SAME(depth_bias_clamp)
    BB_DSS_SAME(depth_bias_slope)
    BB_DSS_SAME(stencil_test_enabled)
    BB_DSS_SAME(stencil_front_ops)
    BB_DSS_SAME(stencil_front_reference)
    BB_DSS_SAME(stencil_front_write_mask)
    BB_DSS_SAME(stencil_front_compare_mask)
    BB_DSS_SAME(stencil_back_ops)
    BB_DSS_SAME(stencil_back_reference)
    BB_DSS_SAME(stencil_back_write_mask)
    BB_DSS_SAME(stencil_back_compare_mask)
    BB_DSS_SAME(primitive_restart_enable)
    BB_DSS_SAME(rasterizer_discard_enable)
    BB_DSS_SAME(cull_mode)
    BB_DSS_SAME(front_face)
    BB_DSS_SAME(blend_constants)
    BB_DSS_SAME(color_write_masks)
    BB_DSS_SAME(line_width)
    BB_DSS_SAME(feedback_loop_enabled)
#undef BB_DSS_SAME
    return {};
}

void DssPrintWords(const char* label, const void* data, u32 bytes) {
    std::printf(" %s", label);
    const auto* raw = static_cast<const u8*>(data);
    const u32 shown = std::min<u32>(bytes, 64);
    for (u32 at = 0; at + sizeof(u32) <= shown; at += sizeof(u32)) {
        u32 word;
        std::memcpy(&word, raw + at, sizeof(word));
        std::printf(" %08x", word);
    }
    for (u32 at = shown & ~3u; at < shown; ++at) {
        std::printf(" %02x", raw[at]);
    }
}

void DssNoteCompare(const DynamicState& kept, const DynamicState& computed, const Dss::Facts& facts,
                    u32 primitive_type) {
    const DssField field = DssFirstDifference(kept, computed);
    if (g_dss.step) {
        BbEngine::Batch::Note(g_dss.step, field.name == nullptr);
    }
    if (!field.name) {
        return;
    }
    ++DssTally().counts[Dss::Differ];
    const Dss::DifferenceOutcome outcome = Dss::OnDifference(facts.mode, g_dss.totals);
    if (outcome.turn_off) {
        g_dss.mode.store(Dss::Off, std::memory_order_relaxed);
    }
    if (!outcome.print) {
        return;
    }
    if (outcome.turn_off) {
        std::printf("Dynamic state skip: first difference at draw %llu (primitive type %u, %u skips since "
                    "the last check): %s, state kept by a skip vs computed:",
                    static_cast<unsigned long long>(DssDrawNumber()), primitive_type,
                    facts.skips_since_check, field.name);
    } else {
        std::printf("Dynamic state compare: first difference at draw %llu (primitive type %u): %s, the "
                    "previous draw's state vs computed:",
                    static_cast<unsigned long long>(DssDrawNumber()), primitive_type, field.name);
    }
    DssPrintWords("kept", field.kept, field.bytes);
    DssPrintWords("| computed", field.computed, field.bytes);
    if (outcome.turn_off) {
        std::printf(". LANTERN_DYNAMIC_STATE_SKIP is off for the rest of this session; to keep it off "
                    "at the next start set LANTERN_DYNAMIC_STATE_SKIP=0\n");
    } else {
        std::printf(". LANTERN_DYNAMIC_STATE_SKIP=2 keeps comparing and counting; later differences "
                    "are counted in the report line only\n");
    }
    std::fflush(stdout);
}

void DssReport(u64 frame) {
    const Dss::Claim claim = Dss::ClaimReport(g_dss.totals, frame);
    if (!claim.due) {
        return;
    }
    Dss::Publish(DssTally());
    std::array<u64, Dss::kTallies> d{};
    for (u32 i = 0; i < Dss::kTallies; ++i) {
        d[i] = Dss::TakeDelta(g_dss.totals.shown[i],
                              g_dss.totals.published[i].load(std::memory_order_relaxed));
    }
    const auto n = [&](u32 i) { return static_cast<unsigned long long>(d[i]); };
    const auto mode = Dss::Mode(g_dss.mode.load(std::memory_order_relaxed));
    std::printf("Dynamic state (LANTERN_DYNAMIC_STATE_SKIP=%u, %llu frames): %llu draws; covered %llu "
                "(%.1f%%: every input word unchanged since the last draw on the same state in the same "
                "command buffer); recomputed for: first use %llu, other state object %llu, new command "
                "buffer or invalidated %llu, register words changed %llu, other inputs changed %llu; "
                "skipped %llu, computed and compared %llu, differ %llu (this thread to now, another "
                "draw thread until its next publish: every %u draws, its first draw in a new window, "
                "its exit)\n",
                u32(mode), static_cast<unsigned long long>(claim.frames), n(Dss::Draws),
                n(Dss::Unchanged),
                d[Dss::Draws] ? 100.0 * double(d[Dss::Unchanged]) / double(d[Dss::Draws]) : 0.0,
                n(Dss::FirstUse), n(Dss::OtherObject), n(Dss::Invalidated), n(Dss::RegsChanged),
                n(Dss::ExtrasChanged), n(Dss::Skipped), n(Dss::Compared), n(Dss::Differ),
                Dss::kPublishEvery);
    const Dss::WindowCounts counts{d[Dss::Draws], d[Dss::Unchanged], d[Dss::Compared], d[Dss::Differ]};
    if (Dss::Suspect(mode, counts)) {
        std::printf("Dynamic state: INSTRUMENT SUSPECT (draws %llu, covered %llu, compared %llu, differ "
                    "%llu)\n",
                    n(Dss::Draws), n(Dss::Unchanged), n(Dss::Compared), n(Dss::Differ));
    }
}
}

void Rasterizer::UpdateDynamicState(const GraphicsPipeline* pipeline, const bool is_indexed,
                                    const RenderState& state) const {
    BB_SECTION(UpdateDynamicState);
    auto& dynamic_state = scheduler.GetDynamicState();
    const auto compute = [&] {
        UpdateViewportScissorState(state.width, state.height);
        UpdateDepthStencilState();
        UpdatePrimitiveState(is_indexed);
        UpdateRasterizationState();
        UpdateColorBlendingState(pipeline);
    };
    const auto mode = Dss::Mode(g_dss.mode.load(std::memory_order_relaxed));
    if (mode == Dss::Off && !g_dss.census) [[likely]] {
        compute();
    } else {
        const auto& dc = Dc();
        const auto& masks = pipeline->GetGraphicsKey().write_masks;
        std::array<u32, kDssExtraWords> extras{
            std::bit_cast<u32>(target_scale[0]),   std::bit_cast<u32>(target_scale[1]),
            std::bit_cast<u32>(target_offset[0]),  std::bit_cast<u32>(target_offset[1]),
            std::bit_cast<u32>(dc.draw_jitter[0]), std::bit_cast<u32>(dc.draw_jitter[1]),
            ui_full_scissor[0],                    ui_full_scissor[1],
            u32(attachment_feedback_loop),         u32(is_indexed),
            u32(state.width),                      u32(state.height)};
        for (u32 i = 0; i < AmdGpu::NUM_COLOR_BUFFERS; ++i) {
            extras[12 + i] = std::bit_cast<u32>(masks[i]);
        }
        const auto& regs = Regs();
        const Dss::Facts facts =
            Dss::Observe(g_dss.snapshot, mode, &dynamic_state, dynamic_state.dirty_state.viewports,
                         regs.reg_array.data(), kDssRanges, extras);
        const Dss::Action action = Dss::Decide(facts);
        if (action == Dss::Action::Compute) {
            compute();
        } else if (action == Dss::Action::ComputeAndCompare) {
            const DynamicState kept = dynamic_state;
            compute();
            const auto* fields = DrawFields(BbEngine::GxDrawState::Reader::UpdateDynamicState);
            DssNoteCompare(kept, dynamic_state, facts, u32(fields ? fields->primitive_type : regs.primitive_type));
        }
        Dss::Settle(g_dss.snapshot, action, &dynamic_state);
        const u64 frame = BbStats::gpu_frames.load(std::memory_order_relaxed);
        Dss::Count(DssTally(), facts.reason, action, frame);
        if (g_dss.mode.load(std::memory_order_relaxed) != mode) {
            Dss::Publish(DssTally());
        }
        DssReport(frame);
    }
    dynamic_state.CommitWith(instance.IsDepthBoundsSupported(),
                             instance.IsDynamicColorWriteMaskSupported(),
                             instance.IsAttachmentFeedbackLoopLayoutSupported(),
                             [&](auto&& command) { scheduler.Record(std::move(command)); });
}

vk::Rect2D Rasterizer::DrawScissor(u32 i) const {
    const auto& regs = Regs();
    const auto* fields = DrawFields(BbEngine::GxDrawState::Reader::DrawScissor);
    const auto& screen = fields ? fields->screen_scissor : regs.screen_scissor;
    const auto& mode = fields ? fields->mode_control : regs.mode_control;
    const auto& entry = fields && i == 0 ? fields->viewport_scissors0 : regs.viewport_scissors[i];

    const auto combined_scissor_value_tl = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::max({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const auto combined_scissor_value_br = [](s16 scr, s16 win, s16 gen, s16 win_offset) {
        return std::min({scr, s16(win + win_offset), s16(gen + win_offset)});
    };
    const bool enable_offset = !regs.window_scissor.window_offset_disable;

    AmdGpu::Scissor scsr{};
    scsr.top_left_x = combined_scissor_value_tl(
        screen.top_left_x, s16(regs.window_scissor.top_left_x),
        s16(regs.generic_scissor.top_left_x),
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.top_left_y = combined_scissor_value_tl(
        screen.top_left_y, s16(regs.window_scissor.top_left_y),
        s16(regs.generic_scissor.top_left_y),
        enable_offset ? regs.window_offset.window_y_offset : 0);
    scsr.bottom_right_x = combined_scissor_value_br(
        screen.bottom_right_x, regs.window_scissor.bottom_right_x,
        regs.generic_scissor.bottom_right_x,
        enable_offset ? regs.window_offset.window_x_offset : 0);
    scsr.bottom_right_y = combined_scissor_value_br(
        screen.bottom_right_y, regs.window_scissor.bottom_right_y,
        regs.generic_scissor.bottom_right_y,
        enable_offset ? regs.window_offset.window_y_offset : 0);

    if (mode.vport_scissor_enable) {
        scsr.top_left_x = std::max(scsr.top_left_x, s16(entry.top_left_x));
        scsr.top_left_y = std::max(scsr.top_left_y, s16(entry.top_left_y));
        scsr.bottom_right_x = std::min(AmdGpu::Scissor::Clamp(scsr.bottom_right_x),
                                       entry.bottom_right_x);
        scsr.bottom_right_y = std::min(AmdGpu::Scissor::Clamp(scsr.bottom_right_y),
                                       entry.bottom_right_y);
    }
    if (ui_full_scissor[0] && scsr.top_left_x <= 0 && scsr.top_left_y <= 0 &&
        scsr.top_left_x + s32(scsr.GetWidth()) >= s32(ui_full_scissor[0]) &&
        scsr.top_left_y + s32(scsr.GetHeight()) >= s32(ui_full_scissor[1])) {
        return {.offset = {0, 0}, .extent = {16384, 16384}};
    }
    if (target_scale[0] != 1.0f || target_scale[1] != 1.0f || target_offset[0] || target_offset[1]) {
        const auto scale = [](s32 v, float f) { return s32(std::lround(float(v) * f)); };
        const s32 x0 = std::max(0, scale(scsr.top_left_x, target_scale[0]) + s32(target_offset[0]));
        const s32 y0 = std::max(0, scale(scsr.top_left_y, target_scale[1]) + s32(target_offset[1]));
        const s32 x1 = scale(scsr.top_left_x + s32(scsr.GetWidth()), target_scale[0]) + s32(target_offset[0]);
        const s32 y1 = scale(scsr.top_left_y + s32(scsr.GetHeight()), target_scale[1]) + s32(target_offset[1]);
        return {.offset = {x0, y0}, .extent = {u32(std::max(x1 - x0, 0)), u32(std::max(y1 - y0, 0))}};
    }
    return {.offset = {scsr.top_left_x, scsr.top_left_y},
            .extent = {scsr.GetWidth(), scsr.GetHeight()}};
}

void Rasterizer::UpdateViewportScissorState(u32 area_width, u32 area_height) const {
    auto& dc = Dc();
    const auto& regs = Regs();
    const auto* fields = DrawFields(BbEngine::GxDrawState::Reader::UpdateViewportScissorState);
    const auto& polygon = fields ? fields->polygon_control : regs.polygon_control;
    const auto& clipper = fields ? fields->clipper_control : regs.clipper_control;
    const bool clip_disabled = fields ? fields->IsClipDisabled() : regs.IsClipDisabled();

    boost::container::static_vector<vk::Viewport, AmdGpu::NUM_VIEWPORTS> viewports;
    boost::container::static_vector<vk::Rect2D, AmdGpu::NUM_VIEWPORTS> scissors;

    if (polygon.enable_window_offset &&
        (regs.window_offset.window_x_offset != 0 || regs.window_offset.window_y_offset != 0)) {
        LOG_ERROR(Render_Vulkan,
                  "PA_SU_SC_MODE_CNTL.VTX_WINDOW_OFFSET_ENABLE support is not yet implemented.");
    }

    const auto& vp_ctl = fields ? fields->viewport_control : regs.viewport_control;
    for (u32 i = 0; i < AmdGpu::NUM_VIEWPORTS; i++) {
        const auto& vp = fields && i == 0 ? fields->viewports0 : regs.viewports[i];
        const auto& vp_d = fields && i == 0 ? fields->viewport_depths0 : regs.viewport_depths[i];
        if (vp.xscale == 0) {
            continue;
        }

        const auto zoffset = vp_ctl.zoffset_enable ? vp.zoffset : 0.f;
        const auto zscale = vp_ctl.zscale_enable ? vp.zscale : 1.f;

        vk::Viewport viewport{};

        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_pipeline_graphics.c#L688-689
        // https://gitlab.freedesktop.org/mesa/mesa/-/blob/209a0ed/src/amd/vulkan/radv_cmd_buffer.c#L3103-3109
        // When the clip space is ranged [-1...1], the zoffset is centered.
        // By reversing the above viewport calculations, we get the following:
        if (clipper.clip_space == AmdGpu::ClipSpace::MinusWToW) {
            viewport.minDepth = zoffset - zscale;
            viewport.maxDepth = zoffset + zscale;
        } else {
            viewport.minDepth = zoffset;
            viewport.maxDepth = zoffset + zscale;
        }

        if (!instance.IsDepthRangeUnrestrictedSupported()) {
            // Unrestricted depth range not supported by device. Restrict to valid range.
            viewport.minDepth = std::max(viewport.minDepth, 0.f);
            viewport.maxDepth = std::min(viewport.maxDepth, 1.f);
        }

        if (clip_disabled) {
            // In case if clipping is disabled we patch the shader to convert vertex position
            // from screen space coordinates to NDC by defining a render space as full hardware
            // window range [0..16383, 0..16383] and setting the viewport to its size.
            viewport.x = 0.f;
            viewport.y = 0.f;
            viewport.width = float(std::min<u32>(instance.GetMaxViewportWidth(), 16_KB));
            viewport.height = float(std::min<u32>(instance.GetMaxViewportHeight(), 16_KB));
        } else {
            const auto xoffset = vp_ctl.xoffset_enable ? vp.xoffset : 0.f;
            const auto xscale = vp_ctl.xscale_enable ? vp.xscale : 1.f;
            const auto yoffset = vp_ctl.yoffset_enable ? vp.yoffset : 0.f;
            const auto yscale = vp_ctl.yscale_enable ? vp.yscale : 1.f;

            // bbport: sub-pixel jitter of scene geometry for the temporal upscaler; the same
            // shift as jittering the projection.
            viewport.x = (xoffset - xscale) * target_scale[0] + target_offset[0]+dc.draw_jitter[0];
            viewport.y = (yoffset - yscale) * target_scale[1] + target_offset[1]+dc.draw_jitter[1];
            viewport.width = xscale * 2.0f * target_scale[0];
            viewport.height = yscale * 2.0f * target_scale[1];
        }

        viewports.push_back(viewport);

        const vk::Rect2D drawn = DrawScissor(i);
        const auto inside = BbEngine::ScissorArea::Clamp(
            {drawn.offset.x, drawn.offset.y, drawn.extent.width, drawn.extent.height}, area_width,
            area_height);
        scissors.push_back({.offset = {inside.x, inside.y}, .extent = {inside.width, inside.height}});
    }

    if (viewports.empty()) {
        // Vulkan requires providing at least one viewport.
        constexpr vk::Viewport empty_viewport = {
            .x = -1.0f,
            .y = -1.0f,
            .width = 1.0f,
            .height = 1.0f,
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
        constexpr vk::Rect2D empty_scissor = {
            .offset = {0, 0},
            .extent = {1, 1},
        };
        viewports.push_back(empty_viewport);
        scissors.push_back(empty_scissor);
    }

    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetViewports(viewports);
    dynamic_state.SetScissors(scissors);
}

void Rasterizer::UpdateDepthStencilState() const {
    const auto& regs = Regs();
    auto& dynamic_state = scheduler.GetDynamicState();
    const auto* fields = DrawFields(BbEngine::GxDrawState::Reader::UpdateDepthStencilState);
    const auto& depth = fields ? fields->depth_control : regs.depth_control;
    const auto& polygon = fields ? fields->polygon_control : regs.polygon_control;
    const auto& offset = fields ? fields->poly_offset : regs.poly_offset;
    const auto& stencil = fields ? fields->stencil_control : regs.stencil_control;
    const auto& ref_front = fields ? fields->stencil_ref_front : regs.stencil_ref_front;
    const auto& ref_back = fields ? fields->stencil_ref_back : regs.stencil_ref_back;
    const auto bounds_min = fields ? fields->depth_bounds_min : regs.depth_bounds_min;
    const auto bounds_max = fields ? fields->depth_bounds_max : regs.depth_bounds_max;

    const auto depth_test_enabled =
        depth.depth_enable && regs.depth_buffer.DepthValid();
    dynamic_state.SetDepthTestEnabled(depth_test_enabled);
    if (depth_test_enabled) {
        dynamic_state.SetDepthWriteEnabled(depth.depth_write_enable &&
                                           !regs.depth_render_control.depth_clear_enable);
        dynamic_state.SetDepthCompareOp(LiverpoolToVK::CompareOp(depth.depth_func));
    }

    const auto depth_bounds_test_enabled = depth.depth_bounds_enable;
    dynamic_state.SetDepthBoundsTestEnabled(depth_bounds_test_enabled);
    if (depth_bounds_test_enabled) {
        dynamic_state.SetDepthBounds(bounds_min, bounds_max);
    }

    const auto depth_bias_enabled = polygon.NeedsBias();
    dynamic_state.SetDepthBiasEnabled(depth_bias_enabled);
    if (depth_bias_enabled) {
        const bool front = polygon.enable_polygon_offset_front;
        dynamic_state.SetDepthBias(
            front ? offset.front_offset : offset.back_offset,
            offset.depth_bias,
            (front ? offset.front_scale : offset.back_scale) / 16.f);
    }

    const auto stencil_test_enabled =
        depth.stencil_enable && regs.depth_buffer.StencilValid();
    dynamic_state.SetStencilTestEnabled(stencil_test_enabled);
    if (stencil_test_enabled) {
        const StencilOps front_ops{
            .fail_op = LiverpoolToVK::StencilOp(stencil.stencil_fail_front),
            .pass_op = LiverpoolToVK::StencilOp(stencil.stencil_zpass_front),
            .depth_fail_op = LiverpoolToVK::StencilOp(stencil.stencil_zfail_front),
            .compare_op = LiverpoolToVK::CompareOp(depth.stencil_ref_func),
        };
        const StencilOps back_ops = depth.backface_enable ? StencilOps{
            .fail_op = LiverpoolToVK::StencilOp(stencil.stencil_fail_back),
            .pass_op = LiverpoolToVK::StencilOp(stencil.stencil_zpass_back),
            .depth_fail_op = LiverpoolToVK::StencilOp(stencil.stencil_zfail_back),
            .compare_op = LiverpoolToVK::CompareOp(depth.stencil_bf_func),
        } : front_ops;
        dynamic_state.SetStencilOps(front_ops, back_ops);

        const bool stencil_clear = regs.depth_render_control.stencil_clear_enable;
        const auto front = ref_front;
        const auto back =
            depth.backface_enable ? ref_back : ref_front;
        // GCN REPLACE_OP writes DB_STENCILREFMASK.STENCILOPVAL, so a face whose stencil ops
        // include ReplaceOp takes its Vulkan reference from op_val.
        const auto& sc = stencil;
        const auto uses_op_val = [](AmdGpu::StencilFunc fail, AmdGpu::StencilFunc zpass,
                                    AmdGpu::StencilFunc zfail) {
            return fail == AmdGpu::StencilFunc::ReplaceOp ||
                   zpass == AmdGpu::StencilFunc::ReplaceOp ||
                   zfail == AmdGpu::StencilFunc::ReplaceOp;
        };
        const bool front_op =
            uses_op_val(sc.stencil_fail_front, sc.stencil_zpass_front, sc.stencil_zfail_front);
        const bool back_op =
            depth.backface_enable
                ? uses_op_val(sc.stencil_fail_back, sc.stencil_zpass_back, sc.stencil_zfail_back)
                : front_op;
        const auto ref_conflict = [](AmdGpu::CompareFunc func, const AmdGpu::StencilRefMask& ref) {
            return func != AmdGpu::CompareFunc::Always && func != AmdGpu::CompareFunc::Never &&
                   ref.stencil_test_val != ref.stencil_op_val;
        };
        if ((front_op && ref_conflict(depth.stencil_ref_func, front)) ||
            (back_op && depth.backface_enable &&
             ref_conflict(depth.stencil_bf_func, back))) {
            LOG_WARNING(Render_Vulkan, "Stencil test requires test_val while ReplaceOp requires "
                                       "op_val; the stencil test will use op_val");
        }
        dynamic_state.SetStencilReferences(front_op ? front.stencil_op_val : front.stencil_test_val,
                                           back_op ? back.stencil_op_val : back.stencil_test_val);
        dynamic_state.SetStencilWriteMasks(!stencil_clear ? front.stencil_write_mask : 0U,
                                           !stencil_clear ? back.stencil_write_mask : 0U);
        dynamic_state.SetStencilCompareMasks(front.stencil_mask, back.stencil_mask);
    }
}

void Rasterizer::UpdatePrimitiveState(const bool is_indexed) const {
    const auto& regs = Regs();
    auto& dynamic_state = scheduler.GetDynamicState();

    const auto is_list_topology = [](const AmdGpu::PrimitiveType type) {
        const auto topology = LiverpoolToVK::PrimitiveType(type);
        return topology == vk::PrimitiveTopology::ePointList ||
               topology == vk::PrimitiveTopology::eLineList ||
               topology == vk::PrimitiveTopology::eTriangleList ||
               topology == vk::PrimitiveTopology::eLineListWithAdjacency ||
               topology == vk::PrimitiveTopology::eTriangleListWithAdjacency;
    };
    const auto is_patch_list_topology = [](const AmdGpu::PrimitiveType type) {
        // Quad and rect lists are emulated using tessellation.
        return type == AmdGpu::PrimitiveType::PatchPrimitive ||
               type == AmdGpu::PrimitiveType::QuadList || type == AmdGpu::PrimitiveType::RectList;
    };

    const auto* fields = DrawFields(BbEngine::GxDrawState::Reader::UpdatePrimitiveState);
    const auto primitive = fields ? fields->primitive_type : regs.primitive_type;
    const auto& polygon = fields ? fields->polygon_control : regs.polygon_control;
    const auto& clipper = fields ? fields->clipper_control : regs.clipper_control;
    const auto prim_restart =
        (regs.enable_primitive_restart & 1) != 0 &&
        (instance.IsListRestartSupported() || !is_list_topology(primitive)) &&
        (instance.IsPatchListRestartSupported() || !is_patch_list_topology(primitive));
    ASSERT_MSG(!is_indexed || !prim_restart || regs.primitive_restart_index == 0xFFFF ||
                   regs.primitive_restart_index == 0xFFFFFFFF,
               "Primitive restart index other than -1 is not supported yet");

    const auto cull_mode = LiverpoolToVK::IsPrimitiveCulled(primitive)
                               ? LiverpoolToVK::CullMode(polygon.CullingMode())
                               : vk::CullModeFlagBits::eNone;
    const auto front_face = LiverpoolToVK::FrontFace(polygon.front_face);

    dynamic_state.SetPrimitiveRestartEnabled(prim_restart);
    dynamic_state.SetRasterizerDiscardEnabled(clipper.dx_rasterization_kill);
    dynamic_state.SetCullMode(cull_mode);
    dynamic_state.SetFrontFace(front_face);
}

void Rasterizer::UpdateRasterizationState() const {
    const auto& regs = Regs();
    auto& dynamic_state = scheduler.GetDynamicState();
    dynamic_state.SetLineWidth(regs.line_control.Width());
}

void Rasterizer::UpdateColorBlendingState(const GraphicsPipeline* pipeline) const {
    const auto& regs = Regs();
    auto& dynamic_state = scheduler.GetDynamicState();
    const auto* fields = DrawFields(BbEngine::GxDrawState::Reader::UpdateColorBlendingState);
    dynamic_state.SetBlendConstants(fields ? fields->blend_constants : regs.blend_constants);
    dynamic_state.SetColorWriteMasks(pipeline->GetGraphicsKey().write_masks);
    dynamic_state.SetAttachmentFeedbackLoopEnabled(attachment_feedback_loop);
}

void Rasterizer::ScopeMarkerBegin(const std::string_view& str, bool from_guest) {
    DrainDrawPipe();
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopeMarkerEnd(bool from_guest) {
    DrainDrawPipe();
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.endDebugUtilsLabelEXT();
}

void Rasterizer::ScopedMarkerInsert(const std::string_view& str, bool from_guest) {
    DrainDrawPipe();
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
    });
}

void Rasterizer::ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                         bool from_guest) {
    DrainDrawPipe();
    if ((from_guest && !EmulatorSettings.IsVkGuestMarkersEnabled()) ||
        (!from_guest && !EmulatorSettings.IsVkHostMarkersEnabled())) {
        return;
    }
    const auto cmdbuf = scheduler.CommandBuffer();
    cmdbuf.insertDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{
        .pLabelName = str.data(),
        .color = std::array<f32, 4>(
            {(f32)((color >> 16) & 0xff) / 255.0f, (f32)((color >> 8) & 0xff) / 255.0f,
             (f32)(color & 0xff) / 255.0f, (f32)((color >> 24) & 0xff) / 255.0f})});
}

std::thread::id Rasterizer::GetGpuCommandProcessorThread() {
    return liverpool->GetGpuCommandProcessorThread();
}

#ifdef __linux__
u32 Rasterizer::GetGpuCommandProcessorThreadId() {
    return liverpool->GetGpuCommandProcessorThreadId();
}
#endif

} // namespace Vulkan

namespace Vulkan {

void Rasterizer::MarkPass(const GraphicsPipeline* pipeline, const RenderState& state) {
    auto* profiler = GpuProfiler::Get();
    if (!profiler || !scheduler.WillBeginRendering(state)) {
        return;
    }
    const auto& vs = pipeline->GetStage(Shader::SwStage::Vertex);
    const auto* ps = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    std::array<u64, AmdGpu::NUM_COLOR_BUFFERS + 6> parts{};
    parts[0] = state.width | u64(state.height) << 32;
    parts[1] = vs.pgm_hash;
    parts[2] = ps ? ps->pgm_hash : 0;
    parts[3] = db_desc.first ? u64(texture_cache.GetImage(db_desc.first).info.pixel_format) : 0;
    for (u32 cb = 0; cb < state.num_color_attachments && cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        parts[4 + cb] = cb_descs[cb].first
                            ? u64(texture_cache.GetImage(cb_descs[cb].first).info.pixel_format) + 1
                            : 0;
    }
    const u64 key = XXH3_64bits(parts.data(), sizeof(parts));
    profiler->Mark(key, [&] {
        std::string targets;
        for (u32 cb = 0; cb < state.num_color_attachments; ++cb) {
            targets += cb_descs[cb].first
                           ? vk::to_string(texture_cache.GetImage(cb_descs[cb].first).info.pixel_format)
                           : std::string{"-"};
            targets += ' ';
        }
        return fmt::format("pass {}x{} [{}] depth {} vs {:016x} ps {:016x}", state.width,
                           state.height, targets,
                           db_desc.first ? vk::to_string(
                                               texture_cache.GetImage(db_desc.first).info.pixel_format)
                                         : std::string{"-"},
                           vs.pgm_hash, ps ? ps->pgm_hash : 0);
    });
}

void Rasterizer::ReportUboStats() {
    const bool enabled = Lantern::Switches::Get().frame_stats;
    static u32 frames = 0;
    if (!enabled || ++frames < 300) {
        return;
    }
    const auto& s = ubo_stats;
    std::printf("Uniform buffers per frame: %.0f from the constant ring, %.0f in place, %.0f in "
                "place with an offset, %.0f copied by the CPU and %.0f by the GPU to an aligned "
                "place\n",
                s.ring / double(frames), s.in_place / double(frames), s.offset / double(frames),
                s.staged / double(frames), s.copied / double(frames));
    ubo_stats = {};
    frames = 0;
}

void Rasterizer::ReportSealedBinds() {
    static u32 frames = 0;
    if (own_buffers_mode == BbEngine::Batch::Off && torn_vsharps.load(std::memory_order_relaxed) == 0) {
        return;
    }
    if (++frames < 600) {
        return;
    }
    frames = 0;
    std::printf("Sealed binds (LANTERN_GX_OWN_BUFFERS=%d): %llu hits, %llu misses, %llu past the seal's end, %llu not clean, "
                "%llu streamed, %llu split draws; %llu torn record V#s\n",
                int(own_buffers_mode), (unsigned long long)sealed_hits, (unsigned long long)sealed_misses,
                (unsigned long long)sealed_past_end, (unsigned long long)sealed_not_clean,
                (unsigned long long)sealed_streamed, (unsigned long long)sealed_split_draws,
                (unsigned long long)torn_vsharps.load(std::memory_order_relaxed));
}

void Rasterizer::NoteFrameStart() {
    if (auto* profiler = GpuProfiler::Get()) {
        profiler->BeginFrame();
    }
    ReportUboStats();
    ReportSealedBinds();
    const u64 frame = BbStats::gpu_frames.fetch_add(1, std::memory_order_relaxed) + 1;
    BbEngine::GxConstantHomes::g_frames.fetch_add(1, std::memory_order_relaxed);
    // BB_BUFFER_STATS=1: how many earlier frames the GPU has not finished when the GPU thread
    // starts a frame — the lag that decides whether guest memory can be read in place.
    static const bool stats = [] {
        const char* value = std::getenv("BB_BUFFER_STATS");
        return value && value[0] == '1';
    }();
    if (!stats) {
        return;
    }
    static std::array<u64, 16> frame_ticks{};
    static std::array<u64, 17> lag_histogram{};
    u32 lag = 0;
    for (u32 back = 1; back < frame_ticks.size() && back < frame; ++back) {
        const u64 tick = frame_ticks[(frame - back) % frame_ticks.size()];
        if (tick && !scheduler.IsFree(tick)) {
            lag = back;
        }
    }
    ++lag_histogram[lag];
    frame_ticks[frame % frame_ticks.size()] = scheduler.CurrentTick();
    if (frame % 600 == 0) {
        std::printf("GPU lag at frame start (frames not finished: count):");
        for (u32 i = 0; i < lag_histogram.size(); ++i) {
            if (lag_histogram[i]) {
                std::printf(" %u:%llu", i, static_cast<unsigned long long>(lag_histogram[i]));
            }
        }
        std::printf("\n");
        lag_histogram = {};
    }
}

} // namespace Vulkan
