// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include "common/recursive_lock.h"
#include "engine/ring_constants.h"
#include "engine/image_holders.h"
#include "engine/const_skip.h"
#include "engine/texset_light.h"
#include "engine/gx_texture_bind.h"
#include "engine/gx_texture_views.h"
#include "engine/range_by_object.h"
#include "engine/target_run.h"
#include "engine/const_submit.h"
#include "engine/gx_index_handle.h"
#include "engine/gx_buffer_handles.h"
#include "engine/gx_constant_homes.h"
#include "engine/batch.h"
#include "engine/gx_whole_census.h"
#include "engine/gx_whole_stageb.h"
#include "engine/gx_whole_targets.h"
#include "engine/gx_body_hooks.h"
#include "engine/gx_draw_state_hooks.h"
#include "engine/gx_whole_binds.h"
#include "engine/gx_whole_owed_blocks.h"
#include "engine/gx_whole_proof.h"
#include "engine/proof_box.h"
#include "engine/dispatch_census.h"
#include "engine/gx_dispatch_bind.h"
#include "engine/gx_dispatch_tokens_hooks.h"
#include "engine/gx_copy_tokens_hooks.h"
#include "engine/texset_static.h"
#include "engine/stageb_counts.h"
#include "engine/presolve.h"
#include "common/shared_first_mutex.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/page_manager.h"
#include "video_core/renderer_vulkan/vk_bind_helper.h"
#include "video_core/renderer_vulkan/vk_camera_motion.h"
#include "video_core/renderer_vulkan/vk_contact_shadow.h"
#include "video_core/renderer_vulkan/rt_live_rules.h"
#include "video_core/renderer_vulkan/vk_rt_shadow.h"
#include "video_core/renderer_vulkan/vk_point_shadow.h"
#include "video_core/renderer_vulkan/vk_ssgi.h"
#include "video_core/renderer_vulkan/vk_ao_spatial.h"
#include "video_core/renderer_vulkan/vk_rt_reflections.h"
#include "video_core/renderer_vulkan/vk_ssr_temporal.h"
#include "video_core/renderer_vulkan/vk_volumetric_light.h"
#include "video_core/renderer_vulkan/vk_constant_ring.h"
#include "video_core/renderer_vulkan/vk_scene_resolution.h"
#include "video_core/renderer_vulkan/vk_object_motion.h"
#include "video_core/renderer_vulkan/vk_draw_pipe.h"
#include "video_core/renderer_vulkan/vk_draw_prep.h"
#include "video_core/renderer_vulkan/vk_temporal_upscaler.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"

namespace AmdGpu {
struct Liverpool;
}

namespace Core {
class MemoryManager;
}

namespace Vulkan {

class GraphicsPipeline;
class Occlusion;
class Runtime;

class Rasterizer {
public:
    explicit Rasterizer(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                        AmdGpu::Liverpool* liverpool);
    ~Rasterizer();

    [[nodiscard]] Runtime& GetRuntime() noexcept {
        return runtime;
    }

    [[nodiscard]] VideoCore::BufferCache& GetBufferCache() noexcept {
        return buffer_cache;
    }

    [[nodiscard]] TemporalUpscaler& GetUpscaler() noexcept {
        return *upscaler;
    }

    /// bbport: native HDR output's gain maps (vk_hdr_native.h), taken by the presenter.
    [[nodiscard]] HdrNative& GetHdrNative() noexcept {
        return *hdr_native;
    }

    [[nodiscard]] VideoCore::TextureCache& GetTextureCache() noexcept {
        return texture_cache;
    }

    void Draw(bool is_indexed, u32 index_offset = 0, const PreparedDraw* prepared = nullptr,
              u64 gx_record = 0);

    /// bbport: draw preparation workers (vk_draw_prep.h), fed and consumed by Liverpool.
    DrawPreparation& GetDrawPreparation() {
        return *draw_prep;
    }
    void DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 size, u32 max_count,
                      VAddr count_address, u16 vertex_sgpr_offset, u16 instance_sgpr_offset);

    void DispatchDirect();
    void DispatchIndirect(VAddr address, u32 offset, u32 size);
    u32 DispatchReads() const noexcept {
        return dispatch_reads;
    }
    const BbEngine::GxCopyTokens::Partner& CopyPartner() const noexcept {
        return copy_partner;
    }

    /// bbport (GPU command thread): a ZPASS_DONE dump of `pipes` DBs to `va`, handed to the
    /// recording side in order; false when the real counts are off (the caller writes the fake).
    bool OcclusionDump(VAddr va, u32 pipes);
    /// bbport (GPU command thread): SET_PREDICATION (its two body words); false when off.
    bool OcclusionPredication(const u32* body);
    /// bbport (GPU command thread): a guest submission starts: a predication region left open
    /// by the previous one is closed.
    void OcclusionSubmissionStart();
    void ConstantsSubmissionStart() {
        ++const_submission;
    }
    void NoteConstantsWritten() {
        if (const_submit != BbEngine::ConstSubmit::Off) {
            const_gpu_writes.fetch_add(1, std::memory_order_relaxed);
        }
    }
    /// bbport (GPU command thread, drained): dumps wait for the submission being recorded.
    bool OcclusionUnsubmitted() const;

    void ScopeMarker(fmt::string_view fmt, fmt::format_args args, auto&& func) {
        if (host_markers_enabled) {
            ScopeMarkerBegin(fmt::vformat(fmt, args));
            func();
            ScopeMarkerEnd();
        } else {
            func();
        }
    }

    void ScopeMarkerBegin(const std::string_view& str, bool from_guest = false);
    void ScopeMarkerEnd(bool from_guest = false);
    void ScopedMarkerInsert(const std::string_view& str, bool from_guest = false);
    void ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                 bool from_guest = false);

    /// bbport: `waited` false: the caller (RunDmaData) skipped the waits a CPU store needs, as
    /// DmaWritesOnCpu said the GPU writes it; should the store be made on the CPU after all,
    /// they are made here first.
    void FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds, bool waited = true);
    void CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds,
                    bool waited = true);
    /// bbport: whether FillBuffer/CopyBuffer into guest memory at `dst` may write it on the CPU
    /// now (otherwise the GPU writes it, in stream order).
    [[nodiscard]] bool DmaMayWriteOnCpu(VAddr dst, u32 num_bytes);
    /// bbport (BB_DMA_WAITS, default: only when needed; =all: every DMA into memory waits as
    /// before): whether a DMA into guest memory at `dst` will store with the CPU: the same tests
    /// FillBuffer (`fill`) and CopyBuffer make. Recorded for the GPU it writes no guest memory now
    /// and lands after the submission, which goes out after the copies and fences before it: it
    /// needs neither WaitHostCopiesFor nor WaitDeferredSignals. Stage B owns what it tests.
    [[nodiscard]] bool DmaWritesOnCpu(VAddr dst, u32 num_bytes, bool fill, VAddr src,
                                      bool src_gds);
    /// bbport: what a DMA stored by the CPU into [dst, dst + num_bytes) waits for first: host
    /// copies still reading it, and the deferred fences it must follow (reading [src, src +
    /// src_size) for a copy).
    void WaitBeforeDmaStore(VAddr dst, u32 num_bytes, VAddr src, u32 src_size);
    u32 ReadDataFromGds(u32 gsd_offset);
    bool InvalidateMemory(VAddr addr, u64 size, bool assume_locks = false);
    /// bbport: data written into GPU memory by a path we hear of (file reads, the game's resource
    /// loaders, DMA on the CPU): invalidated, and an asset for the buffer cache.
    void NoteAssetWrite(VAddr addr, u64 size);
    /// bbport: the CPU has written [addr, addr + size): invalidated, its bytes kept over GPU data that
    /// is read back first.
    void InvalidateAfterWrite(VAddr addr, u64 size);
    /// bbport (any thread): the command processor wrote these bytes outside the command stream
    /// (labels, timestamps, occlusion results): VRAM copies of them get them too.
    void NoteLateCommandWrite(VAddr addr, const void* data, u64 size) {
        buffer_cache.NoteLateCommandWrite(addr, data, size);
    }
    /// bbport: the command processor wrote `size` bytes of `data` at addr with the CPU in decode order
    /// (WriteData, a constant RAM dump; the decoder reads them there). Where the GPU's own data there
    /// is in VRAM the bytes go into it in stream order, else the caches are invalidated (no write
    /// tracking). `recording_thread`: the draw recording thread, which owns the caches (no drain).
    void NoteCommandWrite(VAddr addr, const void* data, u64 size, bool recording_thread);
    /// bbport (stage A, BB_CONSTRAM_PIPE, default on): before the command processor writes guest
    /// memory with the CPU (a constant RAM dump), waits until the recording thread has run the
    /// queued packets that read those bytes (their buffer bindings, DMA), not all of them.
    void WaitForPendingReads(VAddr address, u64 size);
    /// NoteCommandWrite for a write made on stage A: handed to the recording thread in order (a copy
    /// of the bytes) instead of draining it first.
    void NoteCommandWriteInOrder(VAddr addr, const void* data, u64 size);
    /// bbport: a guest thread wrote [addr, addr + size) with a libc import (memcpy, memset, memmove)
    /// over pages the caches watch (no write tracking): what a write fault did.
    void OnCpuWrite(VAddr addr, u64 size);
    /// GPU thread, before a write the guest can observe (see Scheduler::WaitHostCopies).
    /// `site`: the caller (BbStats::WaitSite, frame statistics).
    void WaitHostCopies(u32 site = BbStats::WaitOther) {
        DrainDrawPipe();
        scheduler.WaitHostCopies(site);
    }
    /// Before a write into [address, address + size): waits only when a host copy may still read
    /// it (Scheduler::WaitHostCopiesFor). BB_HOST_COPY_WAITS=all: always (the old behaviour).
    void WaitHostCopiesFor(VAddr address, u64 size, u32 site = BbStats::WaitOther) {
        DrainDrawPipe();
        static const bool all = [] {
            const char* env = std::getenv("BB_HOST_COPY_WAITS");
            return env && std::string_view{env} == "all";
        }();
        if (all) {
            scheduler.WaitHostCopies(site);
        } else {
            scheduler.WaitHostCopiesFor(address, size, site);
        }
    }
    /// Notes the guest memory a host copy issued now reads (see Scheduler::NoteHostCopySource).
    void NoteHostCopySource(VAddr address, u64 size) {
        scheduler.NoteHostCopySource(address, size);
    }

    /// bbport: GPU command thread: waits until the draw recording thread has recorded every
    /// draw handed to it (vk_draw_pipe.h); no-op on other threads.
    /// `line`/`function`: the caller, for the statistics of where stage A waits.
    void DrainDrawPipe(u32 reason = DrawPipe::ReasonRasterizer, u32 line = __builtin_LINE(),
                       const char* function = __builtin_FUNCTION());
    /// Runs `task(rasterizer, copy of data)` in order with the draws: on the draw recording
    /// thread while the draw pipeline is in use (PipelinedTasks), else here after a drain.
    using OrderedTask = void (*)(Rasterizer& rasterizer, const u8* data);
    /// Returns true when the task was handed to the recording thread (not run yet).
    /// `reads_guest_memory`: the task may read guest memory (a CPU write on stage A over memory
    /// waits for it, WaitForPendingReads); false for fences, flips and signals.
    /// `name`: the task in the "stage B tasks" statistics (BB_SECTIONS).
    bool RunInOrder(OrderedTask task, const void* data, u32 size,
                    u64 toggle = BbToggle::PipelinedTasks, bool reads_guest_memory = true,
                    const char* name = nullptr);
    /// Stage A: the draw pipe position after the last handed-over packet, and whether the
    /// recording thread has run everything before a position.
    [[nodiscard]] u64 DrawPipeHead() const {
        return draw_pipe ? draw_pipe->Head() : 0;
    }
    [[nodiscard]] bool DrawPipeReached(u64 position) const {
        return !draw_pipe || draw_pipe->Reached(position);
    }
    /// Stage A: no draws waiting for the recording thread.
    [[nodiscard]] bool DrawPipeIdle() const {
        return !draw_pipe || draw_pipe->Idle();
    }
    /// Stage A, end of a submission: its prepared draws stay alive until the recording thread
    /// has recorded them (instead of a drain).
    void RetireSubmission();
    /// Stage A: guest memory the recording thread will write for work handed to it (storage
    /// buffers, DMA, WriteData, fences); constants overlapping it are bound there, not copied here.
    void NotePendingGpuWrite(VAddr address, u64 size, u8 writer = BbEngine::RingConstants::WriterShader);
    /// Stage A: guest memory the recording thread will read for the next packet (buffer bindings).
    void NotePendingRead(VAddr address, u64 size);
    /// Before a guest-visible write: fences deferred earlier are written first.
    void WaitDeferredSignals(u32 site = BbStats::WaitOther) {
        scheduler.WaitDeferredSignals(site);
    }
    /// bbport: before a CPU write of the command processor (WriteData, DMA): only the deferred
    /// fences it must follow (Scheduler::WaitDeferredSignalsFor, BB_FENCE_ORDER).
    void WaitDeferredSignalsFor(u32 site, VAddr address, u64 size, VAddr src = 0,
                                u64 src_size = 0) {
        scheduler.WaitDeferredSignalsFor(site, address, size, src, src_size);
    }
    /// bbport (stage A): a WaitRegMem was met by a fence still deferred: the command processor
    /// would have waited for it here (Scheduler::NoteSignalBarrier, in order on stage B).
    void NoteFenceBarrier();
    /// Runs `signal` after the guest memory copies issued so far, without waiting here.
    /// `kick` false: another one is queued right after (Scheduler::SignalAfterHostCopies).
    /// `label`, `label_size`: the guest memory it writes (none: unknown).
    template <typename Func>
    void SignalAfterHostCopies(Func&& signal, bool kick = true, VAddr label = 0,
                               u32 label_size = 0) {
        scheduler.SignalAfterHostCopies(std::forward<Func>(signal), kick, label, label_size);
    }
    /// Stage B, running a packet: whether the next one is already committed and is ordered
    /// task `task` (it runs right after this one).
    [[nodiscard]] bool NextPacketIsTask(OrderedTask task) const;
    /// Stage B: fences handed to the recording threads together with the next one (statistics).
    std::atomic<u64> merged_fence_kicks{0};
    /// bbport BB_HONEST_LABELS=1: runs `signal` once the GPU has finished every command recorded
    /// before this call (the submission of the current tick), in call order, on a thread that
    /// waits on the work semaphore: fences the guest sees when the work is done, not when it is
    /// recorded. `label` and `value`: the fence it writes (PendingSignalValue).
    void SignalAfterGpu(std::function<void()> signal, VAddr label = 0, u64 value = 0);
    /// Whether signals wait for work not submitted yet (the GPU command thread submits it when
    /// it runs out of work, or the guest could wait for them forever).
    bool HasUnsubmittedSignals();
    /// bbport BB_GUEST_IN_PLACE (draw recording thread): `data` written into the game's memory by the
    /// GPU in stream order, like the command processor's writes; false when the range is not
    /// bound in place (the caller writes it with the CPU).
    bool WriteGuestMemory(VAddr address, const void* data, u32 size);
    /// bbport BB_GUEST_IN_PLACE (in stream order: the recording thread): a WRITE_DATA performed by
    /// the GPU, as the command processor does, instead of a CPU store now (ahead of the GPU work
    /// recorded before it). Values of up to 8 bytes are registered for WAIT_REG_MEM until the GPU
    /// has written them. False: not in place (or BB_GPU_COMMAND_WRITES=0), the caller stores it.
    bool WriteDataOnGpu(VAddr address, const void* data, u32 size);
    /// End of a guest submission: submits the work recorded so far when signals wait for it and
    /// the last submission is BB_HONEST_FLUSH_US (1000) old: the GPU starts on it as the hardware
    /// would, instead of at the end of the frame, and the guest's mid-frame waits end sooner.
    void SubmitForSignals();
    /// bbport BB_PIPE_SIGNALS (default on with honest labels; 0: off): on the GPU command thread with
    /// the draw pipe, fences, the GPU idle and frame signals and the submissions for them are
    /// handed to the draw recording thread as ordered tasks instead of that thread being drained
    /// first (the GPU command thread waited for it ~15 times a frame and the GPU ran dry meanwhile).
    bool PipeSignals() const;
    /// Stage A: the fences the recording thread ran up to `position` are in the signal queue (or
    /// written): a fence it ran but holds still (PublishSignals) is not visible there yet.
    bool SignalsPublished(u64 position) const;
    /// Stage A (BB_PIPE_SIGNALS): the recording thread hands over its signals and submits the work
    /// they wait for, in order, when it gets there (one request in flight at a time).
    void RequestSignalFlush();
    u64 CurrentTick() const {
        return scheduler.CurrentTick();
    }
    /// The newest queued value of the fence at `address` (a WaitRegMem in the same stream is met
    /// by it in stream order).
    bool PendingSignalValue(VAddr address, u64& value);
    static bool HonestLabels();
    /// The GPU command thread or the draw recording thread (fault handling runs inline there).
    bool IsGpuSideThread() const;
    bool IsGpuSideThreadId(u32 tid) const;
    /// A guest write hit a protected page.
    /// `guest_rip`: the guest instruction that wrote (0: unknown), see BufferCache::NoteCpuWrite.
    bool OnWriteFault(VAddr addr, bool assume_locks, u64 guest_rip = 0);
    /// bbport: write faults on pages no tracked image watches skip the texture cache
    /// (BB_FAULT_SKIP_TEXTURES=0: they take its lock as before).
    static bool FaultSkipsTextureCache();
    bool ReadMemory(VAddr addr, u64 size, bool assume_locks = false);
    void ProcessDownloadImages();
    bool IsMapped(VAddr addr, u64 size);
    void MapMemory(VAddr addr, u64 size);
    void RegisterMemory(VAddr addr, u64 size);
    void UnmapMemory(VAddr addr, u64 size);

    u64 Flush();
    void Finish();
    void OnSubmit();

    PipelineCache& GetPipelineCache() {
        return pipeline_cache;
    }

    template <typename Func>
    void ForEachMappedRangeInRange(VAddr addr, u64 size, Func&& func) {
        const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
        Common::RecursiveSharedLock lock{mapped_ranges_mutex};
        for (const auto& mapped_range : (mapped_ranges & range)) {
            func(mapped_range);
        }
    }

    std::thread::id GetGpuCommandProcessorThread();
    BbEngine::GxWholeCensus::Verdict TakeGxWholeVerdict() {
        const BbEngine::GxWholeCensus::Verdict verdict = gx_whole_verdict;
        gx_whole_verdict = {};
        return verdict;
    }
#ifdef __linux__
    u32 GetGpuCommandProcessorThreadId();
#endif

private:
    void PrepareRenderState(const GraphicsPipeline* pipeline);
    void NotifyUiDraw(const GraphicsPipeline* pipeline);
    RenderState BeginRendering(const GraphicsPipeline* pipeline);
    RenderState BeginRenderingFull(const GraphicsPipeline* pipeline);
    /// bbport: a pass drawn into the upscaler's output-size images (UI, display pass): what its
    /// draws' transform is made from. The scale, offset and full scissor follow each draw's own
    /// viewport (UpdateUiTransform), also for draws the render state memo continues the pass with.
    struct UiPass {
        bool active = false;
        bool native_ui = false;
        std::array<u32, 2> guest{1, 1};  ///< the guest target's size
        std::array<u32, 2> output{1, 1}; ///< the redirected image's size
    };
    void UpdateUiTransform(const GraphicsPipeline* pipeline);
    /// bbport: a draw continuing the open render pass with the same inputs gets the same render
    /// state (RenderStateMemo); nothing can have broken the pass in between (barriers, copies and
    /// dispatches end it).
    struct BeginSignature {
        std::array<VideoCore::ImageId, AmdGpu::NUM_COLOR_BUFFERS + 1> ids{};
        std::array<VideoCore::ImageViewInfo, AmdGpu::NUM_COLOR_BUFFERS + 1> views{};
        u32 mrt_mask = 0;
        u32 num_samples = 0;
        std::array<u8, AmdGpu::NUM_COLOR_BUFFERS> color_samples{};
        bool motion = false;
        bool scene_started = false;
        bool raster_scaling = false;
        u64 upscaler_state = 0;
        u64 generation = 0;
        u32 depth_control = 0;
        bool depth_valid = false;
        bool stencil_valid = false;
        bool operator==(const BeginSignature&) const = default;
    };
    BeginSignature MakeBeginSignature(const GraphicsPipeline* pipeline) const;
    struct BeginMemo {
        bool valid = false;
        BeginSignature signature;
        RenderState state;
        u32 scene_size = 0;
        std::array<float, 2> target_scale{};
        std::array<float,2> target_offset{};
        std::array<u32, 2> ui_full_scissor{};
        /// The targets' images as memoized (signature.ids): after other images were
        /// (un)registered the memo still holds while each is the same registered image with
        /// the same backing (RevalidateBeginMemo).
        std::array<u64, AmdGpu::NUM_COLOR_BUFFERS + 1> uids{};
        std::array<const void*, AmdGpu::NUM_COLOR_BUFFERS + 1> backings{};
        u64 scene_generation = 0; ///< SceneTargets::Generation (proxy attachments)
        UiPass ui_pass{}; ///< active: the transform is made again for each draw
    } begin_memo;
    u64 begin_memo_hits = 0, begin_memo_misses = 0;
    u64 begin_memo_revalidated = 0; ///< hits after a registry generation change
    /// Takes begin_memo into `signature`'s registry generation when nothing else differs and
    /// its targets are unchanged.
    bool RevalidateBeginMemo(const BeginSignature& signature);
    void RememberBeginTargets();
    /// bbport: BB_MEMO_REVALIDATE=0 drops memoized texture/target lookups on every image
    /// (un)registration as before, instead of revalidating them (IsExactMatch).
    static bool MemoRevalidation();
    void Resolve();
    void DepthStencilCopy(bool is_depth, bool is_stencil);
    void EliminateFastClear();

    void UpdateDynamicState(const GraphicsPipeline* pipeline, bool is_indexed,
                            const RenderState& state) const;
    void UpdateViewportScissorState(u32 area_width, u32 area_height) const;
    vk::Rect2D DrawScissor(u32 viewport) const;
    void EffectsOnFrameEnd();
    void FollowRayScene();
    [[nodiscard]] bool BindCaptureAddresses(const GraphicsPipeline* pipeline);
    void EffectsCaptureDraw(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline, bool is_indexed,
                            u32 index_offset);
    void EffectsBeforeTargets(const GraphicsPipeline* pipeline);
    void EffectsAfterTargets(const GraphicsPipeline* pipeline);
    void EffectsBlendedScene();
    void EffectsBeforeUpscaler(u64 compute_hash);
    void EffectsBeforeResources(const GraphicsPipeline* pipeline);
    void LogWaterDraw(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline, u64 hash);
    void EffectsBeforeBind(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline, bool is_indexed,
                           u32 index_offset, u32 first_vertex);
    vk::Rect2D EffectTile(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline, bool is_indexed,
                          u32 index_offset, u32 first_vertex) const;
    void EffectsAfterDraw(const AmdGpu::Regs& regs, const GraphicsPipeline* pipeline, bool is_indexed, u32 num_indices,
                          u32 num_instances, u32 first_vertex);
    void HqAoAfterDraw(const GraphicsPipeline* pipeline, const RenderState& state);
    void UpdateDepthStencilState() const;
    void UpdatePrimitiveState(bool is_indexed) const;
    void UpdateRasterizationState() const;
    void UpdateColorBlendingState(const GraphicsPipeline* pipeline) const;

    bool FilterDraw();
    bool FilterDrawPasses() const;
    /// Everything of a direct draw after the pipeline selection (GPU thread or stage B).
    void DrawRecord(const GraphicsPipeline* pipeline, const PreparedDraw* used_prepared,
                    bool is_indexed, u32 index_offset);
    struct GxRegister {
        u16 index;
        u32 value;
    };
    std::array<GxRegister, 160> gx_registers{};
    u32 num_gx_registers = 0;
    const void* gx_state = nullptr;
    BbEngine::GxWholeCensus::Verdict gx_whole_verdict;
    static constexpr u8 WholeNotCounted = 0xff;
    u8 whole_cover = WholeNotCounted;
    BbEngine::GxWholeStageB::Carried whole_carried{};
    struct WholeStageB {
        BbEngine::GxWholeStageB::Counts counts{};
        BbEngine::GxWholeStageB::Counts shown{};
        std::array<BbEngine::GxWholeStageB::Saved, BbEngine::GxWholeStageB::kMaxValues> saved{};
        std::array<bool, BbEngine::GxWhole::kFields> logged{};
        std::array<bool, BbEngine::GxWhole::kUnusedClasses> unused_logged{};
        std::thread::id writer{};
        u64 covered_index = 0;
        u64 next_report_frame = 0;
        bool take_off = false;
        const BbEngine::GxWholeStageB::Carried* draw_carried = nullptr;
        BbEngine::GxWholeStageB::Action draw_action = BbEngine::GxWholeStageB::Action::Register;
    };
    WholeStageB whole_b;
    struct WholeTargetsState {
        BbEngine::GxWholeTargets::Chain chain{};
        BbEngine::GxWholeTargets::Counts counts{};
        BbEngine::GxWholeTargets::Counts shown{};
        bool hit = false;
        u64 report_tsc = 0;
        std::chrono::steady_clock::time_point report_time{};
    };
    WholeTargetsState whole_t;
    struct WholeBindsState {
        BbEngine::GxWholeBinds::VertexKey key{};
        BbEngine::GxWholeBinds::VertexChain chain{};
        u64 motion_geometry = 0;
        bool index_valid = false;
        BbEngine::GxWholeBinds::IndexKey index_key{};
        const VideoCore::Buffer* index_buffer = nullptr;
        u64 index_offset = 0;
        bool index_in_place = false;
        BbEngine::GxWholeBinds::SealCache index_seals{};
        BbEngine::GxWholeBinds::Counts counts{};
        BbEngine::GxWholeBinds::Counts shown{};
    };
    WholeBindsState whole_v;
    void ResolveVertexBuffersRegister(const GraphicsPipeline* pipeline, const PreparedDraw* prepared);
    void WholeVertexBinds(const GraphicsPipeline* pipeline, const PreparedDraw* prepared);
    void WholeIndexBind(VAddr address, u32 bytes, vk::IndexType type);
    BbEngine::GxWholeBinds::Miss WholeTakeMiss(std::span<const BbEngine::GxWholeBinds::Stream> streams,
                                               std::span<const BbEngine::GxWholeBinds::Range> ranges,
                                               BbEngine::GxWholeBinds::SealCache& seals);
    void FindTargets(const GraphicsPipeline* pipeline);
    void LookUpTargets(const GraphicsPipeline* pipeline);
    void RunTargets(const GraphicsPipeline* pipeline);
    void TakeRunTargets(u32 colors);
    BbEngine::TargetRun::Answer TargetAnswer(u32 colors);
    void WholeTargets(const GraphicsPipeline* pipeline);
    bool WholeBeginFast(const GraphicsPipeline* pipeline);
    bool BeginScalarsSame(const GraphicsPipeline* pipeline) const;
    void WholeTakeOff(const char* what);
    u8 CarryWhole(u64 gx_record);
    u32 WholeBefore(AmdGpu::Regs& regs, u8 cover, const BbEngine::GxWholeStageB::Carried* carried, bool is_indexed,
                    u8 withheld);
    void FlushOwedBlocks();
    void WholeVerifyWithheld(const AmdGpu::Regs& regs, const AmdGpu::Regs& live, const AmdGpu::Regs& sent,
                             const BbEngine::GxWholeStageB::Carried& carried, bool is_indexed, const u8* gx_list,
                             u32 gx_count);
    void WholeAfter(AmdGpu::Regs& regs, u32 overlaid);
    void WholeReport(BbEngine::GxWhole::Mode mode);
    BbEngine::GxWholeProof::Totals WholeProofTotals() const;
    void WholeProofReport(BbEngine::GxWhole::Mode mode, char* line, std::size_t size);
    void ApplyGxRecord(const GraphicsPipeline* pipeline, const PreparedDraw*& used_prepared, u64 gx_record,
                       bool is_indexed_draw);
    static void SwapGxRegisters(AmdGpu::Regs& regs, GxRegister* list, u32 count);
    static bool DrawPipeWanted();
    bool UseDrawPipe() const;
    bool OnStageA() const;
    /// Arguments of an indirect draw: `args` holds `max_count` commands `stride` apart.
    struct IndirectDraw {
        VAddr args;
        VAddr count; ///< the draw count, or 0 for max_count draws
        u32 stride;
        u32 max_count;
    };
    /// Everything of an indirect draw after the pipeline selection (GPU thread or stage B).
    void DrawIndirectRecord(const GraphicsPipeline* pipeline, bool is_indexed,
                            const IndirectDraw& indirect);
    /// Everything of an indirect dispatch after the pipeline selection.
    void DispatchIndirectRecord(const ComputePipeline* pipeline, VAddr args, u32 size);
    /// bbport (BB_INDIRECT_CLAMP, on by default): the group counts at `offset` in `buffer` copied
    /// by the GPU into the stream buffer, each clamped to maxComputeWorkGroupCount; returns where
    /// the dispatch reads them (the game's own counts when the stream buffer has no room).
    std::pair<vk::Buffer, u64> ClampDispatchArgs(const VideoCore::Buffer* buffer, u64 offset);
    /// Hands a draw (or, with `cs`, a dispatch) to the recording thread.
    void PostDraw(const Pipeline* pipeline, const PreparedDraw* used_prepared, bool is_indexed,
                  u32 index_offset, const AmdGpu::ComputeProgram* cs = nullptr,
                  const IndirectDraw* indirect = nullptr);
    /// Everything of a direct dispatch after the pipeline selection (GPU thread or stage B).
    void DispatchRecord(const ComputePipeline* pipeline);
    /// bbport (docs/pipeline_compiles.md): whether the direct draw being recorded, whose
    /// pipeline is still compiling, is left out: scene geometry, for a bounded time.
    bool SkipUncompiledDraw(const GraphicsPipeline* pipeline);
    /// bbport: for a pipeline still compiling, records its bind as a command of its own, which a
    /// recording thread runs once the pipeline is there (it waits for it): returns null, the
    /// draw or dispatch command binds nothing. Recording on this thread: waits here and returns
    /// the handle.
    vk::Pipeline BindWhenCompiled(const Pipeline* pipeline, vk::PipelineBindPoint bind_point);
    /// The compute registers of the dispatch being recorded.
    const AmdGpu::ComputeProgram& CsRegs() const;
    static void RunDrawPacket(void* rasterizer, const u8* packet, u32 size);
    struct RingBinding;
    void CollectRingBindings(const Shader::Info& stage, const PreparedDraw* prepared,
                             boost::container::static_vector<RingBinding, Shader::NUM_BUFFERS>& out);
    void CompareRingCopy(VAddr address, u64 size);
    void PrintPipeStats();
    struct RunCensus {
        enum Cut : u32 {
            CutTask,
            CutDispatch,
            CutPacket,
            CutPass,
            CutUpload,
            CutTexture,
            CutTarget,
            CutWrite,
            CutOther,
            CutLookup,
            CutCount,
        };
        std::atomic<u64> draws{0}, clean{0}, streamed{0}, clean_cycles{0}, dirty_cycles{0};
        std::atomic<u64> runs{0}, long_runs{0}, long_draws{0}, long_cycles{0};
        std::array<std::atomic<u64>, 4> lengths{};
        std::array<std::atomic<u64>, CutCount> cuts{};
        u32 run = 0;
        u64 run_cycles = 0;
    };
    struct CensusMark {
        u64 passes, uploads, written, streamed, textures, targets, start;
    };
    static bool CensusWanted();
    CensusMark CensusBegin();
    void CensusDraw(const CensusMark& mark);
    void CensusEndRun(u32 cut);
    RunCensus census;
    /// The registers of the draw being recorded: stage B's copy there, else Liverpool's.
    const AmdGpu::Regs& Regs() const;
    void BuildDrawState() const;
    const BbEngine::GxDrawState::State* DrawFields(BbEngine::GxDrawState::Reader reader) const;
    static inline thread_local BbEngine::GxDrawState::State draw_state{};
    AmdGpu::CbDbExtent CbExtent(u32 index) const;
    AmdGpu::CbDbExtent DbExtent() const;

    void BindBuffers(const Shader::Info& stage, const PreparedStage* prepared,
                     Shader::Backend::Bindings& binding,
                     Shader::PushData& push_data, u32& write_index);
    /// `on_helper`: run by the texture binding helper; out-of-date images are not refreshed.
    void BindTextures(const Shader::Info& stage, const PreparedStage* prepared,
                      Shader::Backend::Bindings& binding, u32& write_index, bool& barrier,
                      bool on_helper = false);
    /// BB_SECTIONS: a full texture lookup over 0.3 ms, per texture (BindTextures' timestamps).
    void ReportSlowTextureBind(const Shader::Info& stage, u64 start, std::span<const u64> pass1,
                               std::span<const u64> pass2);
    bool BindResources(const Pipeline* pipeline);
    void ForceAnisotropy(AmdGpu::Sampler& sharp, bool is_depth) const;
    float SmoothUiSampler(AmdGpu::Sampler& sharp, bool is_depth, bool ui_replaced) const;
    static void ApplyForcedAnisotropy(AmdGpu::Sampler& sharp, bool is_depth, bool compute);
    void BindSamplers(const Shader::Info& stage, const PreparedStage* prepared,
                      Shader::Backend::Bindings& binding, u32& write_index, bool ui_replaced);
    /// bbport: whether stage reads reduced scene proxies through their native images instead:
    /// it has a point-filtered sampler and its pass is at the native size (BindTextures).
    bool PointReadsNative(const Shader::Info& stage, const PreparedStage* prepared) const;
    /// bbport (SamplerMemo): TextureCache::GetSampler hashed, locked and looked the sampler up
    /// for every sampler of every draw. Direct-mapped by the S# (after ForceAnisotropy), the
    /// depth flag and the extra bias: what GetSampler returned for them, while no sampler was
    /// freed since (SamplerGeneration), touched for the collector once per GC period. Only the
    /// thread binding textures uses it (stage B, or the bind helper while stage B waits for it).
    /// BB_SAMPLER_MEMO=0: GetSampler every time.
    struct SamplerMemoEntry {
        std::array<u64, 2> sharp{};
        u64 variant = ~0ull; ///< is_depth << 32 | the extra bias's bits
        vk::Sampler handle{};
        size_t lru_id = 0;
        u64 generation = ~0ull;   ///< TextureCache::SamplerGeneration when looked up
        u64 touched_tick = ~0ull; ///< TextureCache::GcTick of the last LRU touch
        u64 serial = 0;
    };
    std::array<SamplerMemoEntry, 1024> sampler_memo{};
    u64 sampler_memo_hits = 0, sampler_memo_misses = 0;
    vk::Sampler CachedSampler(const AmdGpu::Sampler& sharp, bool is_depth, float lod_bias);
    /// bbport: a stage's resolved textures remembered by its prepared T# hashes
    /// (TextureSetMemo): a hit only redoes the per-draw effects (binding flags, transitions).
    struct TextureSetEntry {
        VideoCore::ImageId id{}; ///< after the depth redirect; null descriptor when invalid
        VideoCore::ImageId found{}; ///< what FindImage returned (before the depth redirect)
        vk::ImageView view;
        const void* backing = nullptr;
        VideoCore::SubresourceRange range;
        bool proxy = false; ///< sampled from the scene proxy (view: SampleProxy on each use)
    };
    struct TextureSet {
        u64 key = 0;
        const Shader::Info* stage = nullptr;
        u64 generation = ~0ull;
        u64 scene_generation = 0; ///< SceneTargets::Generation of the proxy views
        u32 count = 0;
        /// Every lookup was an exact match (TextureCache::IsExactMatch) and every null
        /// descriptor a null T#: the set survives other images' (un)registration while its
        /// images stay registered (RevalidateTextureSet).
        bool exact = false;
        static constexpr u32 MaxImages = 16; ///< larger sets are not memoized
        std::array<u64, MaxImages> hashes{};
        std::array<TextureSetEntry, MaxImages> entries{};
        std::array<u64, MaxImages> found_uids{}; ///< image uids of entries[].found
        std::uint16_t held_mask = 0;
    };
    std::array<TextureSet, 32768> texture_sets{};
    u64 texture_set_hits = 0, texture_set_misses = 0;
    std::array<u64, 4> texture_set_why{}; ///< misses: other key, generation, image check, new
    /// bbport: stages that did not try the set: unprepared, no images, over MaxImages, a storage
    /// image or mip override, memo off (toggle, frame capture).
    std::array<u64, 5> texture_set_skip{};
    /// Hits after a registry generation change: texture sets, and single texture lookups
    /// (ImageDescCacheEntry) outside them.
    u64 texture_set_revalidated = 0, texture_lookups_revalidated = 0;
    bool RevalidateTextureSet(TextureSet& set, u64 generation);
    BbEngine::TexsetStatic::Tally texset_static{};
    u32 texset_static_frame = 0;
    std::thread::id texset_static_writer{};
    void CountStaticSet(const TextureSet& set, u32 moved_mask);
    bool TransitSetImage(VideoCore::Image& image, vk::ImageLayout layout, const VideoCore::SubresourceRange& range);
    std::uint16_t HeldMask(const TextureSet& set);
    /// Returns true when the stage's images were bound from the memo.
    bool BindTexturesFromSet(const Shader::Info& stage, const PreparedStage* prepared,
                             u32 first_image_idx, bool& barrier, TextureSet*& slot);
    bool BindTexturesFromSetGeneral(const Shader::Info& stage, const PreparedStage* prepared,
                                    u32 first_image_idx, bool& barrier, TextureSet*& slot);
    enum class TrySet : u32 {
        Clean,
        Skip,
        Miss,
        Check,
        Proxy,
        Transit,
        Count,
    };
    using TrySetInfos =
        boost::container::static_vector<vk::DescriptorImageInfo, TextureSet::MaxImages>;
    TrySet TryTextureSet(const Shader::Info& stage, const PreparedStage* prepared,
                         TrySetInfos& infos);
    std::array<u64, static_cast<u32>(TrySet::Count)> try_set_counts{};
    u64 try_set_differ = 0;
    struct TextureObjectFacts {
        VideoCore::ImageId id{};
        vk::ImageView view{};
        vk::ImageView own_view{};
        vk::ImageLayout layout{};
        VideoCore::SubresourceRange range{};
        bool filled = false;
        bool exact = false;
        bool storage = false;
        bool target = false;
        bool force_general = false;
        bool proxy = false;
        bool ui = false;
        bool depth_redirect = false;
    };
    struct TextureObjectJudged {
        std::array<vk::DescriptorImageInfo, BbEngine::GxTextureBind::kMaxImages> infos{};
        std::array<VideoCore::ImageId, BbEngine::GxTextureBind::kMaxImages> ids{};
        std::array<u32, BbEngine::GxTextureBind::kMaxImages> versions{};
        u64 start = 0;
    };
    TextureObjectJudged texture_object_judged{};
    using TextureObjects = std::array<BbEngine::GxTextureBind::Object, BbEngine::GxTextureBind::kSlots>;
    std::unique_ptr<TextureObjects> texture_objects;
    using TextureViews = std::array<BbEngine::GxTextureViews::Entry, BbEngine::GxTextureBind::kSlots>;
    using TextureViewProofs = std::array<BbEngine::GxTextureViews::Proof, BbEngine::GxTextureBind::kSlots>;
    std::unique_ptr<TextureViews> texture_views;
    std::unique_ptr<TextureViewProofs> texture_view_proofs;
    BbEngine::GxTextureViews::Mode texture_views_mode = BbEngine::GxTextureViews::Off;
    BbEngine::GxTextureViews::Tally texture_view_counts{}, texture_view_shown{};
    u64 texture_view_moves_shown = 0;
    u32 texture_view_hash_turn = 0;
    bool texture_view_first_logged = false;
    bool texture_view_bytes_logged = false;
    std::array<std::pair<u32, u64>, BbEngine::GxTextureBind::kMaxImages> texture_view_checks{};
    u32 texture_view_check_count = 0;
    void CompareTextureViews(const Shader::Info& stage, u32 first_image_idx);
    u64 TextureViewGuestHash(const VideoCore::Image& image) const;
    BbEngine::Batch::Step* texture_bind_step = nullptr;
    std::array<TextureObjectFacts, BbEngine::GxTextureBind::kMaxImages> texture_object_facts{};
    bool texture_object_collect = false;
    BbEngine::GxTextureBind::Tally texture_object_counts{}, texture_object_shown{};
    bool texture_object_first_logged = false;
    BbEngine::GxTextureBind::Mode TextureObjectMode(const Shader::Info& stage, const PreparedStage* images,
                                                    bool on_helper) const;
    bool JudgeTextureObjects(const Shader::Info& stage, const PreparedStage& images, TextureObjectJudged& judged);
    void ApplyTextureObjects(const Shader::Info& stage, const TextureObjectJudged& judged);
    void CompareTextureObjects(const Shader::Info& stage, const PreparedStage& images, u32 first_image_idx,
                               const TextureObjectJudged& judged);
    void SettleTextureObjects(const Shader::Info& stage, const PreparedStage& images);
    u32 texture_object_frame = 0;
    /// The prepared sharps of `stage` in the current prepared draw, if they fit it.
    const PreparedStage* FindPreparedStage(const Shader::Info& stage) const;
    /// The same for any prepared draw (the lookahead thread).
    static const PreparedStage* FindPreparedStage(const PreparedDraw* prepared,
                                                  const Shader::Info& stage);
    /// Whether the helper may bind textures for this pipeline at all (fixed descriptor layout,
    /// no storage writes that invalidate cached images).
    bool HelperEligible(const Pipeline* pipeline) const;
    /// Whether every texture of `stage` takes the memoized path without refreshing, creating or
    /// redirecting anything that records commands or touches the buffer cache.
    bool TexturesBindableOnHelper(const Shader::Info& stage, const PreparedStage* prepared);
    static void RunTextureTask(void* rasterizer);
    static void JoinBindHelper(void* rasterizer);

    /// Display pass: counts the frame (BbStats::gpu_frames) and, with BB_BUFFER_STATS, the lag.
    void NoteFrameStart();
    /// BB_GPU_PROFILE: a timestamp where a render pass starts (vk_gpu_profiler.h).
    void MarkPass(const GraphicsPipeline* pipeline, const RenderState& state);
    void BindVertexBuffers(const GraphicsPipeline* pipeline,
                           const PreparedDraw* prepared = nullptr);
    void BindIndexBuffer(u32 index_offset = 0);
    /// bbport: BindVertexBuffers/BindIndexBuffer in two halves: obtaining the buffers
    /// (vertex_binds, index_bind) and recording the binds.
    void ResolveVertexBuffers(const GraphicsPipeline* pipeline, const PreparedDraw* prepared);
    void EmitVertexBuffers();
    void ResolveIndexBuffer(u32 index_offset);
    void EmitIndexBuffer();

    void ResetBindings(bool is_compute);

    bool IsComputeMetaClear(const Pipeline* pipeline);
    bool IsComputeImageCopy(const Pipeline* pipeline);
    bool IsComputeImageClear(const Pipeline* pipeline);

private:
    friend class VideoCore::BufferCache;

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    VideoCore::PageManager page_manager;
    VideoCore::BufferCache buffer_cache;
    VideoCore::TextureCache texture_cache;
    AmdGpu::Liverpool* liverpool;
    Core::MemoryManager* memory;
    boost::icl::interval_set<VAddr> mapped_ranges;
    Common::SharedFirstMutex mapped_ranges_mutex;
    PipelineCache pipeline_cache;
    std::unique_ptr<DrawPreparation> draw_prep;
    std::unique_ptr<CameraMotion> camera_motion; // bbport: motion vectors (docs/upscaler.md)
    std::unique_ptr<SceneTargets> scene_targets;
    std::unique_ptr<ScreenSpaceGI> ssgi;
    std::unique_ptr<SpatialAo> spatial_ao; // bbport: graphics_ao_quality=1 (High GTAO)
    std::unique_ptr<SsrTemporal> ssr_temporal;
    std::unique_ptr<RtReflections> rt_reflections;
    std::unique_ptr<RtShadow> rt_shadow;
    RtLive::State rt_live;
    u64 capture_unbound = 0;
    bool capture_waiting = false;
    std::unique_ptr<ContactShadow> contact_shadow;
    std::unique_ptr<PointShadow> point_shadow;
    std::unique_ptr<VolumetricLight> volumetric_light;
    bool effects_wanted = false;
    u32 ssr_frame = 0;
    u32 shadow_frame = 0;
    vk::Rect2D effect_tile{};
    bool scene_started = false;
    /// bbport: the scene depth of the frame before (SkipUncompiledDraw).
    VideoCore::ImageId previous_scene_depth{};
    std::unique_ptr<ObjectMotion> object_motion;
    bool gbuffer_draw = false;
    std::unique_ptr<HdrNative> hdr_native; // bbport: native HDR output (docs/hdr.md); before
                                           // the upscaler, which uses it
    std::unique_ptr<TemporalUpscaler> upscaler; // bbport: FSR (docs/upscaler.md)
    std::array<float,2> target_offset{};
    std::array<float, 2> target_scale{1.0f, 1.0f}; ///< pass drawn into the upscaler's output-size images
    std::array<u32, 2> ui_full_scissor{}; ///< widened UI pass: a scissor this large (guest) is the whole image
    UiPass ui_pass{}; ///< the open pass's (BeginRenderingFull, or the memo's)
    const bool host_markers_enabled;
    const bool guest_markers_enabled;

    using RenderTargetInfo = std::pair<VideoCore::ImageId, VideoCore::TextureCache::ImageDesc>;
    std::array<RenderTargetInfo, AmdGpu::NUM_COLOR_BUFFERS> cb_descs;
    std::pair<VideoCore::ImageId, VideoCore::TextureCache::ImageDesc> db_desc;
    struct BoundBuffer {
        const VideoCore::Buffer* buffer;
        u64 offset;
        u32 size;
        bool is_written;
    };
    /// bbport: uniform buffers bound by BindBuffers outside the constant ring (BB_FRAME_STATS):
    /// at an aligned offset, with an offset in the push data, or copied by the CPU or the GPU to an
    /// aligned place
    /// (Profile::uniform_exact_base). Ring bindings are counted too.
    struct UboStats {
        u64 ring = 0;
        u64 in_place = 0;
        u64 offset = 0;
        u64 staged = 0;
        u64 copied = 0;
    } ubo_stats;
    void ReportUboStats();
    void ReportSealedBinds();


    // bbport: bindings point at their description instead of copying it (a hot spot): into
    // image_desc_cache for memoized lookups (pinned for the current BindTextures call), else
    // into image_desc_storage.
    using ImageBindingInfo = std::pair<VideoCore::ImageId, const VideoCore::TextureCache::ImageDesc*>;
    // bbport: texture descriptions depend only on the T# and three resource flags; building
    // them (mip layout sizes) for every binding of every draw was a hot spot.
    struct ImageDescCacheEntry {
        std::array<u64, 4> sharp{};
        u32 flags = ~0u;
        VideoCore::TextureCache::ImageDesc desc;
        // Memoized FindImage for bindings without mip overrides (TextureBindingMemo).
        u64 found_generation = ~0ULL;
        VideoCore::ImageId found_id{};
        /// found_id was an exact match (TextureCache::IsExactMatch, found_desc unchanged by
        /// FindImage): the memo outlives other images' (un)registration while image found_uid
        /// stays registered (LookupMemoized).
        bool found_exact = false;
        u64 found_uid = 0;
        VideoCore::TextureCache::ImageDesc found_desc;
        u64 pinned = 0; ///< bind_epoch of the BindTextures call referencing found_desc
        u64 last_use = 0;
        // Memoized FindView for found_id (after the depth redirect): valid while the entry's
        // FindImage memo holds and the image keeps this backing (TextureViewMemo).
        VideoCore::TextureCache::ViewMemo view_memo;
    };
    std::array<ImageDescCacheEntry, 4096> image_desc_cache{};
    std::unique_ptr<BbEngine::DispatchCensus::Table> dispatch_census;
    u64 dispatch_census_frame = 0;
    u64 dispatch_census_tsc = 0;
    std::chrono::steady_clock::time_point dispatch_census_time{};
    void DispatchCensusReport();
    void NoteDispatchHeld(BbEngine::DispatchCensus::Row& row, VideoCore::ImageId image_id);
    u64 desc_use_counter = 0;
    /// Entries replacing pinned cache slots during one BindTextures call.
    u64 bind_epoch = 0;
    // bbport: render/depth target lookups memoized by their raw register bytes while image
    // registrations are unchanged (the descriptions depend only on those registers).
    // An exact match (TextureCache::IsExactMatch, description unchanged by FindImage) outlives
    // other images' (un)registration while image `uid` stays registered (RevalidateTarget).
    struct TargetMemo {
        std::array<u8, 256> key{};
        u32 key_size = 0;
        u64 generation = ~0ULL;
        VideoCore::ImageId image_id{};
        bool exact = false;
        u64 uid = 0;
        VideoCore::TextureCache::ImageDesc desc;
    };
    std::array<TargetMemo, 64> target_memo{};
    // bbport: consecutive draws mostly keep their targets; the slot's description (cb_descs,
    // db_desc) is then still the right one and is neither looked up nor copied.
    struct LastTarget {
        std::array<u8, 256> key{};
        u32 key_size = 0;
        u64 generation = ~0ULL; ///< ~0: invalid (FindImage may have rewritten the description)
        VideoCore::ImageId image_id{};
        bool exact = false;
        u64 uid = 0;
    };
    std::array<LastTarget, AmdGpu::NUM_COLOR_BUFFERS + 1> last_targets{}; ///< CBs, then DB
    u64 target_lookups_revalidated = 0;
    template <typename Memo>
    bool RevalidateTarget(Memo& memo, u64 generation);
    template <typename... Parts>
    VideoCore::ImageId FindTargetMemoized(VideoCore::TextureCache::ImageDesc& desc,
                                          LastTarget& last, auto&& make_desc,
                                          const Parts&... parts);
    /// The prepared draw whose pipeline the current Draw uses (its sharps are valid), or null.
    /// `hash` is ImageDescHash(sharp, res), computed by a draw-preparation worker or here.
    ImageDescCacheEntry& CachedImageDescEntry(const AmdGpu::Image& sharp,
                                              const Shader::ImageResource& res, u64 hash);
    /// Whether the entry's FindImage memo holds in registry generation `generation`: memoized
    /// in it, or an exact match still registered (then taken into it).
    bool LookupMemoized(ImageDescCacheEntry& entry, u64 generation);
    ImageDescCacheEntry& CachedImageDescEntry(const AmdGpu::Image& sharp,
                                              const Shader::ImageResource& res) {
        return CachedImageDescEntry(sharp, res, ImageDescHash(sharp, res));
    }
    const VideoCore::TextureCache::ImageDesc& CachedImageDesc(const AmdGpu::Image& sharp,
                                                              const Shader::ImageResource& res) {
        return CachedImageDescEntry(sharp, res).desc;
    }
    struct VertexBinds {
        VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
        VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
        VertexInputs<vk::Buffer> host_buffers;
        VertexInputs<vk::DeviceSize> host_offsets;
        VertexInputs<vk::DeviceSize> host_sizes;
        VertexInputs<vk::DeviceSize> host_strides;
        u32 num_buffers = 0;
    };
    struct IndexBind {
        vk::Buffer handle;
        u64 offset;
        vk::IndexType type;
    };
    /// The direct draw whose vertex/index buffers BindResources may resolve early.
    struct DrawInputs {
        const GraphicsPipeline* pipeline;
        const PreparedDraw* prepared;
        u32 index_offset;
        bool is_indexed;
        bool pending;
        bool resolved;
    };
    // bbport: textures of a draw bound on the helper thread while this thread binds buffers.
    static bool BindHelperWanted();
    BindHelper bind_helper{BindHelperWanted()};
    struct TextureTask {
        struct Stage {
            const Shader::Info* info;
            const PreparedStage* prepared;
            Shader::Backend::Bindings binding;
            u32 write_index;
        };
        std::array<Stage, Shader::MaxStageTypes> stages;
        u32 count = 0;
        u32 completed = 0; ///< stages the helper bound; the rest are bound after the join
        bool barrier = false;
    } texture_task;
    /// Draws whose textures the helper bound completely, partly or not at all (BB_FRAME_STATS).
    u64 helper_full = 0, helper_partial = 0, helper_serial = 0;
    /// The memoized cache entry of each image binding (FindImage memo taken), else null.
    bool fault_process_pending{};
    bool attachment_feedback_loop{};
    // bbport: two-stage draw pipeline (stage B state; the thread is the last member so it
    // stops first).
    static inline thread_local const AmdGpu::Regs* stage_regs = nullptr;
    static inline thread_local const AmdGpu::ComputeProgram* stage_cs = nullptr;
    AmdGpu::Regs pipe_regs{};
    bool pipe_synced = false;
    std::unique_ptr<AmdGpu::Regs> whole_sent;
    std::unique_ptr<BbEngine::GxWholeOwedBlocks::Coverage> whole_coverage;
    std::unique_ptr<BbEngine::GxWholeOwedBlocks::Coverage> whole_verify_coverage;
    std::array<u32, AmdGpu::RegDirty::NumBlocks> whole_withheld_blocks{};
    u32 whole_withheld_count = 0;
    u64 whole_judged = 0;
    BbEngine::GxWholeOwedBlocks::Counts whole_owed{};
    std::atomic<bool> whole_withhold_off{false};
    u64 whole_takeoff_limit = 0;
    u64 whole_late_withheld = 0;
    u32 whole_verify_reports = 0;
    bool whole_proof_final = false;
    /// Stage A: small read-only guest buffers copied into the constant ring for a packet.
    struct RingBinding {
        u32 index;  ///< buffer resource of the stage
        u32 size;
        u64 offset; ///< in the ring
        VAddr address;
    };
    /// Stage A: the newest draw pipe packet that reads guest memory, hashed per granule: 256 bytes
    /// for bindings up to 4 KiB, 16 KiB up to 256 KiB, 1 MiB above (a note costs a few granules,
    /// a lookup checks all three). A collision only makes a write wait longer.
    /// bbport: a note also goes into the coarser levels' rollups (rollups[0]: 16 KiB granules of
    /// level 0 notes, rollups[1]: 1 MiB granules of level 0 and 1 notes). A lookup spanning more
    /// than RollupAbove granules of a level reads the rollup instead, so a large range costs a few
    /// slots, not one per 256 bytes (1 MiB was 4096 slots, ~5% of the GPU command thread). A
    /// rollup only ever reads newer, so a write may wait longer, never too little.
    struct PendingReads {
        static constexpr u64 Shifts[3] = {8, 14, 20};
        static constexpr u64 Limits[2] = {4_KB, 256_KB};
        static constexpr u32 Bits = 16;
        static constexpr u64 RollupAbove = 32;
        std::array<std::vector<u64>, 3> tables{std::vector<u64>(1u << Bits),
                                               std::vector<u64>(1u << Bits),
                                               std::vector<u64>(1u << Bits)};
        std::array<std::vector<u64>, 2> rollups{std::vector<u64>(1u << Bits),
                                                std::vector<u64>(1u << Bits)};
        static u64 Slot(u64 granule, u32 level) {
            return ((granule * 4 + level) * 0x9E3779B97F4A7C15ull) >> (64 - Bits);
        }
        static void Raise(std::vector<u64>& table, u32 level, u32 shift, VAddr address, u64 size,
                          u64 packet) {
            for (u64 g = address >> shift; g <= (address + size - 1) >> shift; ++g) {
                u64& slot = table[Slot(g, level)];
                slot = std::max(slot, packet);
            }
        }
        static u64 Max(const std::vector<u64>& table, u32 level, u32 shift, VAddr address,
                       u64 size) {
            u64 newest = 0;
            for (u64 g = address >> shift; g <= (address + size - 1) >> shift; ++g) {
                newest = std::max(newest, table[Slot(g, level)]);
            }
            return newest;
        }
        static u64 Granules(VAddr address, u64 size, u32 shift) {
            return ((address + size - 1) >> shift) - (address >> shift) + 1;
        }
        void Note(VAddr address, u64 size, u64 packet) {
            const u32 level = size <= Limits[0] ? 0 : size <= Limits[1] ? 1 : 2;
            Raise(tables[level], level, Shifts[level], address, size, packet);
            if (level == 0) {
                Raise(rollups[0], 0, Shifts[1], address, size, packet);
            }
            if (level <= 1) {
                Raise(rollups[1], 1, Shifts[2], address, size, packet);
            }
        }
        u64 Newest(VAddr address, u64 size) const {
            u64 newest = Max(tables[2], 2, Shifts[2], address, size);
            // Level 1 notes: exact up to RollupAbove granules, else the 1 MiB rollup.
            const bool coarse1 = Granules(address, size, Shifts[1]) > RollupAbove;
            newest = std::max(newest, coarse1 ? Max(rollups[1], 1, Shifts[2], address, size)
                                              : Max(tables[1], 1, Shifts[1], address, size));
            // Level 0 notes: exact, the 16 KiB rollup, or (already read) the 1 MiB one.
            if (Granules(address, size, Shifts[0]) <= RollupAbove) {
                newest = std::max(newest, Max(tables[0], 0, Shifts[0], address, size));
            } else if (!coarse1) {
                newest = std::max(newest, Max(rollups[0], 0, Shifts[1], address, size));
            }
            return newest;
        }
    };
    static constexpr u32 WaitedGranuleShift = 16;
    static constexpr u64 WaitedScanLimit = 4096;
    static bool ReadTrackingFiltered();
    bool WaitedOnBefore(VAddr address, u64 size) const;
    bool NoteWaitedOn(VAddr address, u64 size);
    std::array<u64, 1u << 16> waited_on{};
    u64 newest_pending_write = 0;
    PendingReads pending_reads;
    struct ConstantCopy {
        VAddr address;
        u32 size;
        u32 version;
        u64 at;
        u64 offset;
        u64 hash;
    };
    std::array<ConstantCopy, 4096> constant_copies{};
    BbEngine::ConstSubmit::Mode const_submit = BbEngine::ConstSubmit::Off;
    BbEngine::Batch::Step* const_submit_step = nullptr;
    std::unique_ptr<std::array<BbEngine::ConstSubmit::Entry, BbEngine::ConstSubmit::kSlots>> const_submit_entries;
    BbEngine::ConstSubmit::Tally const_submit_tally{};
    BbEngine::ConstSubmit::Counts const_submit_shown{};
    u64 const_submission = 0;
    std::atomic<u64> const_gpu_writes{0};
    bool const_submit_first_shown = false;
    std::vector<u64> gpu_written_granules = std::vector<u64>(1u << 14);
    u64 constant_checks = 0;
    bool const_census = false;
    std::uint8_t ring_constants = 0;
    BbEngine::RingConstants::Ring gx_ring;
    bool ring_watch = false;
    bool ring_counting = false;
    BbEngine::RingConstants::Tally ring_tally;
    std::unique_ptr<BbEngine::RingConstants::QueuedWrites<BbEngine::RingConstants::kQueuedWrites>> ring_writes;
    BbEngine::ConstSkip::Mode const_skip = BbEngine::ConstSkip::Off;
    BbEngine::Batch::Step* const_skip_step = nullptr;
    std::unique_ptr<std::array<BbEngine::ConstSkip::Memo, BbEngine::ConstSkip::kMemos>> const_skip_memos;
    BbEngine::ConstSkip::Tally const_skip_tally;
    PendingReads pending_write_table; ///< the same per granule for GPU writes queued (NotePendingGpuWrite)
    u64 untracked_reads_packet = 0; ///< newest packet reading guest memory it does not list
    u64 constram_waits_skipped = 0; ///< statistics: CPU writes that did not have to wait
    u64 proxy_samples = 0; ///< texture bindings that read a scene proxy (statistics)
    bool scene_debug_frame = false; ///< BB_SCENE_DEBUG: this frame's passes are printed
    u32 preupload_frame = ~0u; ///< bbport: frame of the last background pre-upload
    bool PendingWriteOverlaps(VAddr address, u64 size);
    /// Stage B: the ring bindings of the stages of the packet being recorded.
    struct RingStage {
        const Shader::Info* info;
        const RingBinding* bindings;
        u32 count;
    };
    /// bbport: the vertex stream V#s of the packet being recorded (stage B; empty elsewhere).
    struct ObjectBind {
        u64 key;
        VAddr base;
        u64 size;
        u64 generation;
        const VideoCore::Buffer* buffer;
        u64 offset;
    };
    std::array<ObjectBind, 4096> object_binds{};
    u64 object_bind_checks = 0;
    std::pair<const VideoCore::Buffer*, u64> BindByObject(u64 key, VAddr base, u64 size);
    std::pair<const VideoCore::Buffer*, u64> BindVertexRange(u64 key, VAddr base, u64 size);
    struct VertexMemo {
        VAddr base = 0;
        u64 size = 0;
        u64 generation = 0;
        const VideoCore::Buffer* buffer = nullptr;
        u64 offset = 0;
        bool in_place = false;
    };
    std::array<VertexMemo, 4096> vertex_memo{};
    BbEngine::Batch::Mode vertex_memo_mode = BbEngine::Batch::Off;
    BbEngine::Batch::Step* vertex_memo_step = nullptr;
    BbEngine::Batch::Step* vertex_memo_races = nullptr;
    BbEngine::Batch::Mode fill_runs_mode = BbEngine::Batch::Off;
    BbEngine::Batch::Step* fill_runs_step = nullptr;
    BbEngine::TexsetLight::Mode texset_light = BbEngine::TexsetLight::Off;
    BbEngine::Batch::Step* texset_light_step = nullptr;
    struct TexsetLightCounts {
        u64 skipped = 0, transits = 0, checked = 0, differ = 0;
        bool first_reported = false;
    };
    TexsetLightCounts texset_light_counts{}, texset_light_shown{};
    BbEngine::TargetRun::Mode target_run = BbEngine::TargetRun::Off;
    BbEngine::Batch::Step* target_run_step = nullptr;
    BbEngine::TargetRun::Saved target_run_saved{};
    BbEngine::TargetRun::Tally target_run_tally{};
    BbEngine::TargetRun::Counts target_run_shown{};
    bool target_run_first_shown = false;
    BbEngine::GxDispatchBind::Mode dispatch_bind = BbEngine::GxDispatchBind::Off;
    u32 dispatch_reads = 0xffff;
    void NoteDispatchReads(const ComputePipeline* pipeline);
    BbEngine::GxCopyTokens::Partner copy_partner;
    void NoteCopyPartner(const ComputePipeline* pipeline);
    BbEngine::Batch::Step* dispatch_bind_step = nullptr;
    BbEngine::GxDispatchBind::Counts dispatch_bind_counts;
    BbEngine::GxDispatchBind::Counts dispatch_bind_shown;
    std::atomic<bool> dispatch_bind_off{false};
    u64 dispatch_bind_index = 0;
    u64 dispatch_bind_frame = 0;
    BbEngine::GxDispatchBind::Action DispatchByObject(const ImageDescCacheEntry& entry, bool memoizable, bool first);
    void DispatchBindChecked(VideoCore::ImageId served, u64 served_uid, VideoCore::ImageId found, u64 found_uid, VAddr address);
    void DispatchBindReport();
    BbEngine::RangeByObject::Mode range_by_object = BbEngine::RangeByObject::Off;
    BbEngine::Batch::Step* range_by_object_step = nullptr;
    std::unique_ptr<std::array<BbEngine::RangeByObject::Entry, BbEngine::RangeByObject::kSlots>> range_by_object_entries;
    BbEngine::RangeByObject::Tally range_by_object_tally;
    BbEngine::RangeByObject::Counts range_by_object_shown;
    BbEngine::GxIndexHandle::Mode index_handle = BbEngine::GxIndexHandle::Off;
    BbEngine::Batch::Step* index_handle_step = nullptr;
    std::unique_ptr<std::array<BbEngine::GxIndexHandle::Entry, BbEngine::GxIndexHandle::kSlots>> index_handle_entries;
    BbEngine::GxIndexHandle::Tally index_handle_tally;
    BbEngine::GxIndexHandle::Counts index_handle_shown;
    bool index_coverage_written = false;
    std::chrono::steady_clock::time_point index_coverage_start{};
    void IndexCoverageAtClose();
    bool index_handle_stopped = false;
    bool IndexByHandle(VAddr address, u32 bytes, vk::IndexType type);
    BbEngine::GxBufferHandles::Mode buffer_handles = BbEngine::GxBufferHandles::Off;
    BbEngine::Batch::Step* buffer_handles_step = nullptr;
    std::unique_ptr<BbEngine::GxBufferHandles::Table> buffer_handle_table;
    BbEngine::GxBufferHandles::Tally buffer_handle_tally;
    BbEngine::GxBufferHandles::Counts buffer_handle_shown;
    bool buffer_handles_stopped = false;
    bool BindByHandle(bool vertex, u64 handle, VAddr address, u64 bytes, const VideoCore::Buffer*& buffer, u64& offset);
    BbEngine::GxConstantHomes::Mode constant_homes = BbEngine::GxConstantHomes::Off;
    BbEngine::GxConstantHomes::Table* homes = nullptr;
    BbEngine::Batch::Step* constant_homes_step = nullptr;
    std::unique_ptr<BbEngine::GxConstantHomes::ByIndex<BbEngine::GxConstantHomes::Mirror>> home_mirrors;
    std::unique_ptr<BbEngine::GxConstantHomes::ByIndex<BbEngine::GxConstantHomes::Upload>> home_uploads;
    std::vector<std::unique_ptr<VideoCore::Buffer>> home_blocks;
    std::vector<u32> home_queue;
    BbEngine::GxConstantHomes::Tally homes_tally_a, homes_tally_b;
    BbEngine::GxConstantHomes::Window homes_shown;
    void NoteHomes(BbEngine::GxConstantHomes::Tally& tally, BbEngine::GxConstantHomes::Counter counter);
    void CheckHome(u32 handle, VAddr address, u64 size, bool plain);
    void HomesCopyIn(VAddr dst, u32 num_bytes, const void* source, bool fill, u32 value);
    void HomesWrittenOnGpu(VAddr dst, u64 num_bytes);
    const VideoCore::Buffer* HomeBlock(u32 block);
    bool UploadHome(const BbEngine::GxConstantHomes::Decision& decision);
    std::pair<vk::Buffer, u64> BindRingHome(const RingBinding& ring, u64 alignment);
    void FlushHomes();
    std::pair<const VideoCore::Buffer*, u64> BindRangeByObject(u64 key, VAddr base, u64 size);
    std::pair<const VideoCore::Buffer*, u64> BindVertexMemo(VAddr base, u64 size);
    struct SealedBind {
        VAddr base = 0;
        u64 size = 0;
        u32 id = 0, generation = 0;
        u64 layout = 0;
        const VideoCore::Buffer* buffer = nullptr;
        u64 offset = 0;
        bool in_place = false;
        bool streamed = false;
    };
    std::array<SealedBind, 4096> sealed_binds{};
    BbEngine::Batch::Mode own_buffers_mode = BbEngine::Batch::Off;
    BbEngine::Batch::Step* own_buffers_step = nullptr;
    BbEngine::Batch::Step* own_buffers_share = nullptr;
    BbEngine::Batch::Step* own_streams_share = nullptr;
    u64 sealed_not_clean = 0, sealed_split_draws = 0, sealed_streamed = 0;
    std::atomic<u64> torn_vsharps{0};
    u64 sealed_hits = 0, sealed_misses = 0, sealed_past_end = 0, sealed_draws = 0, unsealed_draws = 0;
    bool stageb_counts = false;
    bool readbacks_precise = false;
    BbEngine::StageBCounts::Report stageb_report;
    const void* GuestHashSource(VAddr address, u64 size);
    std::unique_ptr<BbEngine::StageBCounts::ShareTable> const_share_a;
    void NoteConstUpload(BbEngine::StageBCounts::ShareTable& table,
                         std::atomic<u64> (&to)[BbEngine::StageBCounts::kShareCounters], const void* source,
                         u64 size, u64 copy_cycles);
    void NoteDrawBinds(vk::Pipeline handle, bool is_indexed);
    bool SealedLookup(VAddr base, u64 size, const VideoCore::Buffer*& buffer, u64& offset);
    static constexpr u64 RangeBindKey = 0x52414e4745ull;
    u64 range_binds = 0, range_hits = 0, range_checked = 0, range_differ = 0;
    struct DrawContext {
        bool census_other = false;
        bool motion_draw = false;
        bool capture_draw = false;
        u64 motion_geometry{};
        std::array<float, 2> draw_jitter{};
        boost::container::static_vector<vk::DescriptorImageInfo, Shader::NUM_IMAGES> image_infos;
        boost::container::static_vector<vk::DescriptorBufferInfo, Shader::NUM_BUFFERS> buffer_infos;
        boost::container::static_vector<VideoCore::ImageId, Shader::NUM_IMAGES> bound_images;
        boost::container::static_vector<BoundBuffer, Shader::NUM_BUFFERS> bound_buffers;
        u32 set_write_index{};
        Pipeline::DescriptorWrites set_writes;
        Shader::PushData push_data;
        boost::container::static_vector<ImageDescCacheEntry, Shader::NUM_IMAGES> image_desc_overflow;
        boost::container::static_vector<VideoCore::TextureCache::ImageDesc, Shader::NUM_IMAGES * 2> image_desc_storage;
        const PreparedDraw* bind_prepared = nullptr;
        boost::container::static_vector<ImageBindingInfo, Shader::NUM_IMAGES> image_bindings;
        boost::container::static_vector<ImageDescCacheEntry*, Shader::NUM_IMAGES> image_binding_entries;
        bool needs_barrier{};
        std::array<AmdGpu::CbDbExtent, AmdGpu::NUM_COLOR_BUFFERS> pipe_cb_extent{};
        AmdGpu::CbDbExtent pipe_db_extent{};
        float sampler_lod_bias = 0.0f;
        bool pipeline_is_compute = false;
        BbEngine::DispatchCensus::Row* dispatch_row = nullptr;
        bool ui_movie_draw = false;
        bool ui_additive = false;
        std::array<RingStage, Shader::MaxStageTypes> ring_stages{};
        u32 num_ring_stages = 0;
        std::span<const AmdGpu::Buffer> packet_vsharps;
        std::span<const u64> packet_vkeys;
        std::span<const u64> packet_vhandles;
        u64 packet_index_handle = 0;
        std::span<const u64> packet_view_keys;
        u64 packet_index_key = 0;
        VertexBinds vertex_binds;
        IndexBind index_bind{};
        DrawInputs draw_inputs{};
        std::unique_ptr<BbEngine::StageBCounts::ShareTable> const_share;
        BbEngine::StageBCounts::BindState bind_counts;
        BbEngine::StageBCounts::BindSample bind_sample;
    };
    std::unique_ptr<DrawContext> main_context = std::make_unique<DrawContext>();
    static inline thread_local DrawContext* thread_context = nullptr;
    DrawContext& Dc() const {
        DrawContext* context = thread_context;
        return context ? *context : *main_context;
    }
    const RingBinding* FindRingBinding(const Shader::Info& stage, u32 index) const {
        for (u32 i = 0; i < Dc().num_ring_stages; ++i) {
            if (Dc().ring_stages[i].info == &stage) {
                for (u32 j = 0; j < Dc().ring_stages[i].count; ++j) {
                    if (Dc().ring_stages[i].bindings[j].index == index) {
                        return &Dc().ring_stages[i].bindings[j];
                    }
                }
                return nullptr;
            }
        }
        return nullptr;
    }
    std::unique_ptr<ConstantRing> constant_ring;
    /// Submissions (prepared draws) kept alive until stage B reaches the position.
    std::deque<std::pair<u64, std::shared_ptr<const void>>> pipe_keepalive;
    /// bbport: real occlusion query results (vk_occlusion.h); null with BB_OCCLUSION=0. Before
    /// the draw pipe: its thread (which runs the dumps) stops first.
    std::unique_ptr<Occlusion> occlusion;
    BbEngine::Presolve::Mode presolve_mode = BbEngine::Presolve::Off;
    std::atomic<bool> presolve_off{false};
    BbEngine::Presolve::PinGate presolve_gate;
    std::unique_ptr<BbEngine::Presolve::Record[]> presolve_records;
    BbEngine::Presolve::Tally presolve_tally;
    BbEngine::Presolve::Sink presolve_stage_b;
    bool presolve_noting = false;
    std::atomic<u32> presolve_scene_bias{0};
    BbEngine::Batch::Step* presolve_step = nullptr;
    std::unique_ptr<DrawPipe> draw_pipe;
    /// bbport BB_DRAWREC_WORKERS=1 (docs/parallel-stageb.md): the lookahead thread bb:DrawAhead
    /// walks the draw pipe a few packets ahead of stage B and asks the cache for the lines its
    /// next draws read first (texture set memo slots, image slots, page tracking words, the
    /// arena table). It reads the packets and their prepared draws only and changes nothing:
    /// stage B's work and order are as without it. After draw_pipe: it stops before the ring goes.
    static bool LookaheadWanted();
    static u32 LookaheadWindow();
    void LookaheadLoop(std::stop_token stop);
    /// The prefetches for one packet; false when it holds nothing to prefetch for.
    bool PrefetchPacket(const u8* data, u32 size);
    u32 PrefetchDraw(const u8* data, u32 size);
    std::jthread lookahead_thread;
    void StartPresolve();
    void PresolveLoop(std::stop_token stop);
    void PresolveDraw(const u8* data, u32 size, BbEngine::Presolve::Sink& sink);
    void PresolveTake(u64 position);
    void PresolveCompare(u64 position);
    void NotePresolveSampler(const AmdGpu::Sampler& sharp, bool is_depth, float lod_bias, u64 serial);
    void PrintPresolve() const;
    std::jthread presolve_thread;

    /// BB_HONEST_LABELS (SignalAfterGpu). Last: its thread stops before the scheduler goes.
    struct GpuSignal {
        u64 tick;
        std::function<void()> signal;
        VAddr label;
        u64 value;
    };
    void GpuSignalLoop(std::stop_token token);
    /// bbport: GpuSignalLoop has waited 10 s for `tick`: prints whether the GPU or the port is stuck.
    void GpuWatchdog(u64 tick);
    std::mutex gpu_signals_mutex;
    std::condition_variable_any gpu_signals_cv;
    std::deque<GpuSignal> gpu_signals;
    /// bbport: signals registered on the draw recording thread since it last handed them over
    /// (PublishSignals: at the end of each guest submission and at every flush), one lock per
    /// batch instead of per fence (~450 fences a frame).
    std::vector<GpuSignal> local_signals;
    std::atomic<u32> local_signal_count{0};
    void PublishSignals();
    /// Draw pipe position up to which the recording thread's signals are handed over: fences
    /// handed to it before are in gpu_signals (or written).
    std::atomic<u64> signals_published_upto{0};
    std::atomic<bool> signal_flush_requested{false};
    std::jthread gpu_signal_thread;
    bool gpu_signal_started = false;
    void SubmitForSignalsNow();
    /// steady_clock nanoseconds of the last submission (written by both pipeline stages).
    std::atomic<s64> last_flush_ns{0};
    u64 cb0_uid = 0;
    bool TargetsHold(const BbEngine::ImageHolders::Freed& freed, char* detail, std::size_t size) const;
    std::vector<BbEngine::ImageHolders::Registration> image_holders;
};

} // namespace Vulkan
