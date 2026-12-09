// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <stop_token>
#include <thread>
#include <unordered_map>
#include <utility>
#include <mutex>
#include <shared_mutex>
#include <variant>
#include <boost/container/static_vector.hpp>
#include <tsl/robin_map.h>
#include "engine/batch.h"
#include "engine/pipeline_memo.h"
#include "engine/pipeline_ids.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/specialization.h"
#include "video_core/renderer_vulkan/driver_cache_save.h"
#include "video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_resource_pool.h"

template <>
struct std::hash<vk::ShaderModule> {
    std::size_t operator()(const vk::ShaderModule& module) const noexcept {
        return std::hash<size_t>{}(reinterpret_cast<size_t>((VkShaderModule)module));
    }
};

namespace AmdGpu {
class Liverpool;
}

namespace Serialization {
struct Archive;
}

namespace Shader {
struct Info;
}

namespace Vulkan {

class Instance;
class Scheduler;
class ShaderCache;

struct Program {
    struct Module {
        vk::ShaderModule module;
        Shader::StageSpecialization spec;
        /// bbport: its shader state is in the cache folder (Shader::Native::StoreState), so draws
        /// skip the store's lookup. Set through std::atomic_ref (draw-preparation workers).
        mutable bool state_stored = false;
    };
    static constexpr size_t MaxPermutations = 8;
    using ModuleList = boost::container::small_vector<Module, MaxPermutations>;

    Shader::Info info;
    ModuleList modules{};
    size_t last_used = 0; ///< bbport: permutation of the previous lookup, compared first
    /// bbport: `info` as translated, for draw-preparation workers (they must not read `info`,
    /// whose user data the GPU thread rewrites every draw). Guarded by programs_mutex.
    std::unique_ptr<Shader::Info> info_template;

    Program() = default;
    Program(Shader::HwStage stage, Shader::SwStage l_stage, Shader::ShaderParams params)
        : info{stage, l_stage, params} {}

    void AddPermut(vk::ShaderModule module, Shader::StageSpecialization&& spec) {
        modules.emplace_back(module, std::move(spec));
    }

    void InsertPermut(vk::ShaderModule module, Shader::StageSpecialization&& spec,
                      size_t perm_idx) {
        modules.resize(std::max(modules.size(), perm_idx + 1)); // <-- beware of realloc
        modules[perm_idx] = {module, std::move(spec)};
    }
};

struct DrawIndirectParams {
    u16 vertex_sgpr_offset;
    u32 instance_sgpr_offset;
};

} // namespace Vulkan

namespace AmdGpu {
union Regs;
}

namespace Vulkan {

inline constexpr u32 kKeyStagesEnd = u32(offsetof(GraphicsPipelineKey, vertex_buffer_formats));
inline constexpr u32 kKeyVertexEnd = u32(offsetof(GraphicsPipelineKey, patch_control_points));
inline constexpr u32 kKeyBlendBegin = u32(offsetof(GraphicsPipelineKey, num_color_attachments));
inline constexpr u32 kKeyBlendEnd = u32(offsetof(GraphicsPipelineKey, motion_vectors) + sizeof(u32));
inline constexpr std::array<BbEngine::PipelineIds::Part, 5> kPipelineIdParts{{
    {BbEngine::PipelineIds::Stages, 0, kKeyStagesEnd},
    {BbEngine::PipelineIds::VertexInput, kKeyStagesEnd, kKeyVertexEnd - kKeyStagesEnd},
    {BbEngine::PipelineIds::Raster, kKeyVertexEnd, kKeyBlendBegin - kKeyVertexEnd},
    {BbEngine::PipelineIds::Blend, kKeyBlendBegin, kKeyBlendEnd - kKeyBlendBegin},
    {BbEngine::PipelineIds::Raster, kKeyBlendEnd, u32(sizeof(GraphicsPipelineKey)) - kKeyBlendEnd},
}};
static_assert(BbEngine::PipelineIds::Tiles(kPipelineIdParts, sizeof(GraphicsPipelineKey)));
static_assert(BbEngine::PipelineIds::KindsFit(kPipelineIdParts));

/// bbport: state of one graphics/compute pipeline selection. The GPU thread owns one
/// (PipelineCache::sel); draw-preparation workers use their own with their register copies.
struct PipelineSelection {
    const AmdGpu::Regs* regs{};
    std::array<Shader::RuntimeInfo, MaxShaderStages> runtime_infos{};
    std::array<const Shader::Info*, MaxShaderStages> infos{};
    std::array<vk::ShaderModule, MaxShaderStages> modules{};
    std::optional<Shader::Gcn::FetchShaderData> fetch_shader{};
    GraphicsPipelineKey graphics_key{};
    bool motion = false;
    bool capture = false;
    bool hold_capture = false;
    DrawIndirectParams draw_indirect_params{};
    struct PrepWorker* worker{}; ///< set: read-only selection for a draw-preparation worker
};

/// bbport: a draw-preparation worker's own program state (see vk_draw_prep.h).
struct PrepWorker {
    struct Stage {
        const Program* program;
        u64 hash;
        Shader::HwStage hw_stage;
        VAddr pgm_base;
        const std::vector<u32>* flat;
    };
    // Node-based: stages keep pointers to these Infos while later stages are inserted.
    std::unordered_map<const Program*, Shader::Info> infos;
    boost::container::static_vector<Stage, MaxShaderStages> stages;
    bool failed = false;
};

struct PreparedDraw;

struct PrecacheProgress {
    u32 total{};
    u32 loaded{};
    u32 rejected{};
    bool complete{};

    float Fraction() const {
        return total ? float(loaded + rejected) / total : (complete ? 1.0f : 0.0f);
    }
};

class PipelineCache {
public:
    explicit PipelineCache(const Instance& instance, Scheduler& scheduler,
                           AmdGpu::Liverpool* liverpool, u32 sparse_page_shift);
    ~PipelineCache();

    void WarmUp();
    void Sync();

    // Available even while the renderer constructor is running WarmUp().
    static PrecacheProgress GetPrecacheProgress();
    // The port's window-close path uses _Exit, so it cannot rely on destructors.
    static void SaveAllForShutdown();
    // Set once before Liverpool can submit draws or preparation work.
    void SetObjectMotionEnabled(bool enabled) { object_motion_enabled = enabled; }
    void SetPositionCapture(bool enabled);
    [[nodiscard]] bool CaptureReleased() const noexcept {
        return !position_capture.load(std::memory_order_relaxed) && !capture_seen.load(std::memory_order_acquire);
    }
    [[nodiscard]] u64 TakeCaptureWaits() noexcept {
        return capture_waits.exchange(0, std::memory_order_relaxed);
    }

    bool LoadComputePipeline(Serialization::Archive& ar);
    bool LoadGraphicsPipeline(Serialization::Archive& ar, bool legacy);
    bool LoadPipelineStage(Serialization::Archive& ar, size_t stage, u64 expected_hash);

    const GraphicsPipeline* GetGraphicsPipeline(const DrawIndirectParams params = {},
                                                const PreparedDraw* prepared = nullptr,
                                                u64 gx_record = 0);

    /// bbport: worker side of draw preparation: selects the pipeline key for `sel.regs` without
    /// creating anything. False when a program or permutation does not exist yet.
    bool PrepareGraphicsPipeline(PipelineSelection& sel);

    /// bbport: GPU-thread side: the pipeline for a prepared draw after checking that registers
    /// and flattened user data match; null to take the regular path.
    const GraphicsPipeline* TryPreparedPipeline(const PreparedDraw& prepared,
                                                BbEngine::PipelineMemo::Prepared& reason);

    [[nodiscard]] u32 GxUnfilled() const noexcept {
        return gx_unfilled;
    }
    /// bbport: the prepared draw the last GetGraphicsPipeline used, or null (regular path).
    [[nodiscard]] const PreparedDraw* UsedPrepared() const noexcept {
        return used_prepared;
    }
    [[nodiscard]] BbEngine::PipelineMemo::Prepared PreparedReason() const noexcept {
        return prepared_reason;
    }
    [[nodiscard]] bool FreshFlatsOn() const noexcept {
        return fresh_flats_on;
    }

    const ComputePipeline* GetComputePipeline();

    using Result = std::tuple<const Shader::Info*, vk::ShaderModule,
                              std::optional<Shader::Gcn::FetchShaderData>, u64>;
    Result GetProgram(PipelineSelection& sel, Shader::HwStage stage, Shader::SwStage l_stage,
                      const Shader::ShaderParams& params, Shader::Backend::Bindings& binding);

    std::optional<vk::ShaderModule> ReplaceShader(vk::ShaderModule module,
                                                  std::span<const u32> spv_code);

    static std::string GetShaderName(Shader::HwStage stage, u64 hash,
                                     std::optional<size_t> perm = {});

    auto& GetProfile() const {
        return profile;
    }

private:
    void CreateNativeCache();
    void SaveNativeCache();
    enum class DriverCacheRead : u8 { Read, Off, Failed };
    struct DriverCacheSnapshot {
        DriverCacheRead status = DriverCacheRead::Off;
        vk::Result result = vk::Result::eSuccess;
        std::vector<u8> payload;
    };
    [[nodiscard]] DriverCacheSnapshot SnapshotDriverCache();
    static std::mutex& DriverCacheSaveMutex();
    void NoteDriverCachePipeline() noexcept;
    void StartDriverCacheSaver();
    void StopDriverCacheSaver();
    void RunDriverCacheSaver(std::stop_token stop);
    DriverCacheSave::Step TrySaveDriverCache();
    void ReportDriverCacheSaves() const;
    // Only pipeline creation and shutdown snapshots take this lock, never cache hits.
    std::mutex native_cache_mutex;
    static std::mutex progress_mutex;
    static PrecacheProgress precache_progress;

    bool RefreshGraphicsKey(PipelineSelection& sel);
    bool RefreshGraphicsStages(PipelineSelection& sel);
    bool RefreshComputeKey();

    void DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage, size_t perm_idx,
                    std::string_view ext);
    std::optional<std::vector<u32>> GetShaderPatch(u64 hash, Shader::HwStage stage, size_t perm_idx,
                                                   std::string_view ext);
    vk::ShaderModule CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                   const std::span<const u32>& code, size_t perm_idx,
                                   Shader::Backend::Bindings& binding,
                                   const Shader::Info* layout = nullptr);
    vk::ShaderModule FinishModule(Shader::Info& info, const Shader::Backend::Bindings& binding_before,
                                  std::vector<u32> spv, std::span<const u32> code, size_t perm_idx);
    bool AdoptCreated(const Shader::ShaderParams& params);
    const Shader::RuntimeInfo& BuildRuntimeInfo(PipelineSelection& sel, Shader::HwStage stage,
                                                Shader::SwStage l_stage);

    [[nodiscard]] bool IsPipelineCacheDirty() const {
        return num_new_pipelines > 0;
    }

private:
    const Instance& instance;
    Scheduler& scheduler;
    AmdGpu::Liverpool* liverpool;
    DescriptorHeap desc_heap;
    vk::UniquePipelineCache pipeline_cache;
    vk::UniquePipelineLayout pipeline_layout;
    Shader::Profile profile{};
    Shader::Pools pools;
    tsl::robin_map<size_t, std::unique_ptr<Program>> program_cache;
    /// bbport: exclusive for program/permutation insertions, shared for worker lookups.
    std::shared_mutex programs_mutex;
    u64 prepared_hits = 0, prepared_misses = 0;
    const PreparedDraw* used_prepared = nullptr;
    BbEngine::PipelineMemo::Prepared prepared_reason = BbEngine::PipelineMemo::Rejected;
    BbEngine::PipelineMemo::FreshFlats fresh_flats;
    bool fresh_flats_on = true;
    bool creation_lift_on = false;
    BbEngine::Batch::Mode memo_mode = BbEngine::Batch::Off;
    BbEngine::Batch::Step* memo_step = nullptr;
    BbEngine::PipelineMemo::Memo memo;
    BbEngine::PipelineMemo::KeyBuilder memo_key;
    u64 memo_draws = 0;
    bool MemoKey(const DrawIndirectParams& params, u64& key);
    const GraphicsPipeline* SelectGraphicsPipeline(const DrawIndirectParams params,
                                                   const PreparedDraw* prepared, u64 gx_record);
    void NoteMemo();
    struct GxPipeline {
        const GraphicsPipeline* pipeline = nullptr;
        Shader::Info* vertex = nullptr;
        Shader::Info* fragment = nullptr;
    };
    bool RestoreGxPipeline(const GxPipeline& memo, bool from_record);
    u32 gx_unfilled = 0;
    void NoteGxRecords();
    std::unordered_map<u64, GxPipeline> gx_pipelines;
    u64 gx_hits = 0, gx_misses = 0, gx_differ = 0, gx_none = 0;
    tsl::robin_map<ComputePipelineKey, std::unique_ptr<ComputePipeline>> compute_pipelines;
    tsl::robin_map<GraphicsPipelineKey, std::unique_ptr<GraphicsPipeline>> graphics_pipelines;
    PipelineSelection sel{}; ///< GPU thread selection state
    BbEngine::PipelineIds::Mode ids_mode = BbEngine::PipelineIds::Off;
    BbEngine::Batch::Step* ids_step = nullptr;
    bool ids_off = false;
    BbEngine::PipelineIds::Ids<5> pipeline_ids{kPipelineIdParts};
    BbEngine::PipelineIds::Table<GraphicsPipeline> pipeline_id_table;
    BbEngine::PipelineIds::Counts ids_counts;
    const GraphicsPipeline* PipelineByIds(bool& is_new);
    void ForgetPipelineIds(const GraphicsPipelineKey& key);
    void NotePipelineIds();
    friend class GxWholeKeyAccess;
    /// bbport: the warm-up's loaded stages: where each one's bindings start (its specialization)
    /// and how many it has; `warmup_mip_bindings`: one has an image bound per mip level, whose
    /// count needs the draw's descriptor.
    std::array<Shader::Backend::Bindings, MaxShaderStages> warmup_start{}, warmup_count{};
    bool warmup_mip_bindings = false;
    u8 warmup_stale_key = 0;
    ComputePipelineKey compute_key{};
    u32 num_new_pipelines{}; // new pipelines added to the cache since the game start
    bool object_motion_enabled{};
    std::atomic<bool> position_capture{};
    std::atomic<bool> capture_seen{false};
    std::unordered_map<const GraphicsPipeline*, const GraphicsPipeline*> plain_variants;
    std::atomic<u64> capture_waits{0};
    void FollowPositionCapture();
    [[nodiscard]] bool CompilingCapture(const GraphicsPipeline* pipeline) const noexcept;
    [[nodiscard]] const GraphicsPipeline* PlainWhileCompiling(const GraphicsPipeline* capture);

    // Only if Config::collectShadersForDebug()
    tsl::robin_map<vk::ShaderModule,
                   std::vector<std::variant<GraphicsPipelineKey, ComputePipelineKey>>>
        module_related_pipelines;

    struct DriverCacheSaves {
        u64 last_save_ns = 0;
        u64 saved_through = 0;
        u64 saved = 0;
        u64 failed = 0;
        u64 too_few = 0;
        u64 too_soon = 0;
        u64 compiling = 0;
        u64 dropped = 0;
        bool closed = false;
    };
    DriverCacheSaves driver_cache_saves;
    std::atomic<u64> driver_cache_created{0};
    std::atomic<u64> driver_cache_last_new_ns{0};
    bool driver_cache_loaded = false;
    bool driver_cache_save_in_play = false;
    std::atomic<bool> driver_cache_shutdown{false};
    std::mutex driver_cache_wake_mutex;
    std::condition_variable_any driver_cache_wake;
    std::jthread driver_cache_saver;
};

} // namespace Vulkan
