// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <ranges>
#include <string>
#include <unordered_set>

#include "engine/fetch_guard.h"
#include "engine/gx_records.h"
#include "engine/proof_box.h"
#include "lantern_switches.h"
#include "bbport_sections.h"
#include "common/hash.h"
#include "common/elf_info.h"
#include "common/io_file.h"
#include "common/path_util.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "lifter/bridge.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/native/capture.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/cache_storage.h"
#include "video_core/cache_file.h"
#include "video_core/renderer_vulkan/driver_cache_save.h"
#include "video_core/renderer_vulkan/pipeline_cache_blob.h"
#include "video_core/renderer_vulkan/pipeline_compile_queue.h"
#include "engine/gx_shader_store.h"
#include "video_core/renderer_vulkan/rt_live_rules.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_effect_shaders.h"
#include "video_core/renderer_vulkan/motion_history.h"
#include "video_core/renderer_vulkan/vk_draw_prep.h"
#include "video_core/renderer_vulkan/vk_breadcrumbs.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_creation.h"
#include "video_core/renderer_vulkan/pipeline_library.h"
#include "video_core/renderer_vulkan/pipeline_manifest.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

#include "sys/process_alive.h"

namespace Vulkan {

namespace {
size_t SavedPermutationIndex(const Program::ModuleList& modules, u64 hash,
                             const Shader::StageSpecialization& spec) {
    auto& database = Storage::DataBase::Instance();
    if (!database.IsOpened()) {
        return modules.size();
    }
    for (size_t index = 0; index < 4096; ++index) {
        if (index < modules.size() && modules[index].module) {
            continue;
        }
        std::vector<u8> blob;
        database.Load(Storage::BlobType::ShaderMeta, fmt::format("{:#018x}", HashCombine(hash, index)),
                      blob);
        if (blob.empty()) {
            return index;
        }
        Shader::StageSpecialization saved{};
        size_t saved_index{};
        if (!ReadShaderMetaSpec(std::move(blob), saved, saved_index) || saved_index != index) {
            return index;
        }
        saved.info = spec.info;
        if (saved == spec) {
            return index;
        }
    }
    return modules.size();
}

struct CacheRegistry {
    std::mutex mutex;
    std::vector<PipelineCache*> caches;
    std::mutex driver_cache_save_mutex;
};

CacheRegistry& Registry() {
    // Process lifetime: presenters may be destroyed from another TU's static destructor.
    static auto* registry = new CacheRegistry;
    return *registry;
}

DriverCache::Identity DriverIdentity(const Instance& instance) {
    DriverCache::Identity id{instance.GetVendorID(), instance.GetDeviceID(),
                             instance.GetDriverVersion(), u32(instance.GetDriverID()), {}};
    const auto uuid = instance.GetPipelineCacheUUID();
    std::copy(uuid.begin(), uuid.end(), id.uuid.begin());
    return id;
}

std::filesystem::path DriverCachePath() {
    return Common::FS::GetUserPath(Common::FS::PathType::CacheDir) /
           (std::string{Common::ElfInfo::Instance().GameSerial()} + ".vkcache");
}

u64 SteadyNowNs() {
    return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
                   .count());
}

u64 OwnProcessId() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return u64(getpid());
#endif
}

bool ProcessAlive(u64 pid) {
    return lantern_process_alive(pid) != 0;
}

std::string NameBytes(const std::filesystem::path& path) {
    const auto name = path.filename().u8string();
    return std::string(name.begin(), name.end());
}

void RemoveStaleDriverCacheTemporaries() {
    const auto target = DriverCachePath();
    const auto target_name = NameBytes(target);
    const u64 own = OwnProcessId();
    u32 removed = 0, kept = 0, failed = 0;
    std::error_code error;
    std::filesystem::directory_iterator it{target.parent_path(), error};
    for (; !error && it != std::filesystem::directory_iterator{}; it.increment(error)) {
        const auto owner = DriverCacheSave::TemporaryOwner(NameBytes(it->path()), target_name);
        if (!owner) {
            continue;
        }
        if (!DriverCacheSave::RemoveTemporary(*owner, own, *owner != own && ProcessAlive(*owner))) {
            ++kept;
            continue;
        }
        std::error_code remove_error;
        if (std::filesystem::remove(it->path(), remove_error)) {
            ++removed;
        } else {
            ++failed;
        }
    }
    if (removed || failed) {
        std::printf("GPU cache: removed %u unfinished driver cache files of ended runs (%u could not be "
                    "removed, %u of running ones kept)\n",
                    removed, failed, kept);
        std::fflush(stdout);
    }
}
} // namespace

std::mutex PipelineCache::progress_mutex;
PrecacheProgress PipelineCache::precache_progress;

PrecacheProgress PipelineCache::GetPrecacheProgress() {
    std::scoped_lock lock{progress_mutex};
    return precache_progress;
}

void PipelineCache::SaveAllForShutdown() {
    std::scoped_lock lock{Registry().mutex};
    for (auto* cache : Registry().caches) {
        cache->Sync();
    }
}

void PipelineCache::CreateNativeCache() {
    std::vector<u8> file_data;
    std::span<const u8> initial_data;
    if (EmulatorSettings.IsPipelineCacheEnabled()) {
        RemoveStaleDriverCacheTemporaries();
        const Common::FS::IOFile file{DriverCachePath(), Common::FS::FileAccessMode::Read};
        const auto size = file.IsOpen() ? file.GetSize() : 0;
        if (size >= DriverCache::HeaderBytes && size <= DriverCache::MaxBytes + DriverCache::HeaderBytes) {
            file_data.resize(size);
            if (file.Read(file_data) == file_data.size()) {
                initial_data = DriverCache::Decode(file_data, DriverIdentity(instance));
            }
        }
        if (size && initial_data.empty()) {
            LOG_INFO(Render_Vulkan, "Ignoring incompatible or incomplete Vulkan driver cache");
        }
    }
    const vk::PipelineCacheCreateInfo info{
        .initialDataSize = initial_data.size(),
        .pInitialData = initial_data.empty() ? nullptr : initial_data.data(),
    };
    auto [result, cache] = instance.GetDevice().createPipelineCacheUnique(info);
    bool loaded = !initial_data.empty();
    if (result != vk::Result::eSuccess && !initial_data.empty()) {
        LOG_WARNING(Render_Vulkan, "Driver rejected its pipeline cache: {}", vk::to_string(result));
        auto [retry_result, retry_cache] = instance.GetDevice().createPipelineCacheUnique({});
        result = retry_result;
        cache = std::move(retry_cache);
        loaded = false;
    }
    ASSERT_MSG(result == vk::Result::eSuccess, "Failed to create pipeline cache: {}",
               vk::to_string(result));
    pipeline_cache = std::move(cache);
    driver_cache_loaded = loaded;
}

std::mutex& PipelineCache::DriverCacheSaveMutex() {
    return Registry().driver_cache_save_mutex;
}

PipelineCache::DriverCacheSnapshot PipelineCache::SnapshotDriverCache() {
    DriverCacheSnapshot snapshot;
    if (!pipeline_cache || !EmulatorSettings.IsPipelineCacheEnabled()) {
        return snapshot;
    }
    snapshot.status = DriverCacheRead::Failed;
    size_t size{};
    const auto device = instance.GetDevice();
    snapshot.result = device.getPipelineCacheData(*pipeline_cache, &size, nullptr);
    if (snapshot.result != vk::Result::eSuccess) {
        return snapshot;
    }
    size = std::min(size, DriverCache::MaxBytes);
    snapshot.payload.resize(size);
    snapshot.result = device.getPipelineCacheData(*pipeline_cache, &size, snapshot.payload.data());
    // Vulkan explicitly guarantees that even VK_INCOMPLETE data is a usable cache blob.
    // Bounding the snapshot avoids unbounded disk/allocation growth on long sessions.
    if (snapshot.result != vk::Result::eSuccess && snapshot.result != vk::Result::eIncomplete) {
        snapshot.payload.clear();
        return snapshot;
    }
    snapshot.payload.resize(size);
    snapshot.status = DriverCacheRead::Read;
    return snapshot;
}

void PipelineCache::SaveNativeCache() {
    if (!driver_cache_saves.closed) {
        driver_cache_saves.closed = true;
        ReportDriverCacheSaves();
    }
    if (!DriverCacheSave::ExitSaveNeeded(driver_cache_save_in_play && driver_cache_saves.failed == 0 &&
                                             driver_cache_saves.saved != 0,
                                         driver_cache_created.load(std::memory_order_acquire) -
                                             driver_cache_saves.saved_through,
                                         PipelineJobsUnfinished())) {
        std::printf("GPU cache: nothing new since the last driver cache save during play; the save at "
                    "the window's close is skipped\n");
        std::fflush(stdout);
        return;
    }
    const auto snapshot = SnapshotDriverCache();
    if (snapshot.status == DriverCacheRead::Off) {
        return;
    }
    if (snapshot.status == DriverCacheRead::Failed) {
        LOG_WARNING(Render_Vulkan, "Cannot read Vulkan driver cache: {}", vk::to_string(snapshot.result));
        return;
    }
    const auto file_data = DriverCache::Encode(snapshot.payload, DriverIdentity(instance));
    if (!file_data.empty() && !Storage::ReplaceCacheFile(DriverCachePath(), file_data)) {
        LOG_WARNING(Render_Vulkan, "Cannot save Vulkan driver cache; keeping the previous file");
    }
}

void PipelineCache::NoteDriverCachePipeline() noexcept {
    driver_cache_created.fetch_add(1, std::memory_order_release);
    driver_cache_last_new_ns.store(SteadyNowNs(), std::memory_order_relaxed);
}

void PipelineCache::StartDriverCacheSaver() {
    const char* env = std::getenv("LANTERN_DRIVER_CACHE_SAVE");
    if (!(env && env[0] == '1') || !pipeline_cache || !EmulatorSettings.IsPipelineCacheEnabled()) {
        return;
    }
    const u64 now = SteadyNowNs();
    {
        std::scoped_lock lock{DriverCacheSaveMutex()};
        driver_cache_saves.last_save_ns = now;
    }
    if (!driver_cache_loaded) {
        driver_cache_created.fetch_add(GetPrecacheProgress().loaded, std::memory_order_relaxed);
        driver_cache_last_new_ns.store(now, std::memory_order_relaxed);
    }
    driver_cache_save_in_play = true;
    driver_cache_saver = std::jthread{[this](std::stop_token stop) { RunDriverCacheSaver(stop); }};
    std::printf("GPU cache: the driver cache is also saved during play (LANTERN_DRIVER_CACHE_SAVE=1): "
                "at most every %llu s, after %llu new pipelines and %llu s without one\n",
                static_cast<unsigned long long>(DriverCacheSave::MinIntervalNs / DriverCacheSave::NsPerSecond),
                static_cast<unsigned long long>(DriverCacheSave::MinNewPipelines),
                static_cast<unsigned long long>(DriverCacheSave::CompileQuietNs / DriverCacheSave::NsPerSecond));
    std::fflush(stdout);
}

void PipelineCache::StopDriverCacheSaver() {
    if (driver_cache_saver.joinable()) {
        driver_cache_saver.request_stop();
        driver_cache_saver.join();
    }
}

void PipelineCache::RunDriverCacheSaver(std::stop_token stop) {
    Common::SetCurrentThreadName("bb:DriverCache");
    const auto poll = std::chrono::nanoseconds(DriverCacheSave::PollIntervalNs);
    while (!stop.stop_requested()) {
        {
            std::unique_lock lock{driver_cache_wake_mutex};
            driver_cache_wake.wait_for(lock, stop, poll, [] { return false; });
        }
        if (stop.stop_requested()) {
            return;
        }
        if (TrySaveDriverCache() == DriverCacheSave::Step::Stop) {
            std::printf("GPU cache: the GPU device was lost; no more driver cache saves during play\n");
            std::fflush(stdout);
            return;
        }
    }
}

DriverCacheSave::Step PipelineCache::TrySaveDriverCache() {
    struct Host {
        PipelineCache& cache;
        u64 through = 0;
        struct Data {
            DriverCacheSnapshot snapshot;
            std::vector<u8> file_data;
        };
        std::mutex& SaveMutex() { return DriverCacheSaveMutex(); }
        bool DeviceLost() { return Breadcrumbs::DeviceLost(); }
        bool Closed() { return cache.driver_cache_saves.closed; }
        bool ShuttingDown() { return cache.driver_cache_shutdown.load(std::memory_order_acquire); }
        DriverCacheSave::Inputs Read() {
            const auto& saves = cache.driver_cache_saves;
            through = cache.driver_cache_created.load(std::memory_order_acquire);
            return {
                .now_ns = SteadyNowNs(),
                .last_save_ns = saves.last_save_ns,
                .last_new_pipeline_ns = cache.driver_cache_last_new_ns.load(std::memory_order_relaxed),
                .new_pipelines = through - saves.saved_through,
                .compiles_unfinished = PipelineJobsUnfinished(),
                .closed = saves.closed || saves.failed != 0 || ShuttingDown(),
            };
        }
        void Skipped(DriverCacheSave::Verdict verdict) {
            auto& saves = cache.driver_cache_saves;
            switch (verdict) {
            case DriverCacheSave::Verdict::TooFew:
                ++saves.too_few;
                break;
            case DriverCacheSave::Verdict::TooSoon:
                ++saves.too_soon;
                break;
            case DriverCacheSave::Verdict::Compiling:
                ++saves.compiling;
                break;
            default:
                break;
            }
        }
        Data Snapshot() {
            Data data{.snapshot = cache.SnapshotDriverCache()};
            if (data.snapshot.status == DriverCacheRead::Read) {
                data.file_data = DriverCache::Encode(data.snapshot.payload, DriverIdentity(cache.instance));
            }
            return data;
        }
        void Dropped() { ++cache.driver_cache_saves.dropped; }
        bool Write(const Data& data) {
            return !data.file_data.empty() && Storage::ReplaceCacheFile(DriverCachePath(), data.file_data);
        }
        void Record(DriverCacheSave::Step step, const DriverCacheSave::Inputs& inputs) {
            auto& saves = cache.driver_cache_saves;
            if (step == DriverCacheSave::Step::Failed) {
                ++saves.failed;
                return;
            }
            saves.saved_through = through;
            saves.last_save_ns = inputs.now_ns;
            ++saves.saved;
        }
        void Report(DriverCacheSave::Step step, const DriverCacheSave::Inputs& inputs, const Data& data) {
            if (step == DriverCacheSave::Step::Failed) {
                const std::string reason = data.snapshot.status != DriverCacheRead::Read
                                               ? vk::to_string(data.snapshot.result)
                                               : data.file_data.empty() ? "the driver's data has another header"
                                                                        : "the file could not be replaced";
                std::printf("GPU cache: the driver cache could not be saved during play (%s); no more saves "
                            "during play, the save at the window's close still runs\n",
                            reason.c_str());
            } else {
                std::printf("GPU cache: driver cache saved during play (%llu new pipelines, %.1f MB, %.0f ms)\n",
                            static_cast<unsigned long long>(inputs.new_pipelines),
                            double(data.file_data.size()) / 1e6, double(SteadyNowNs() - inputs.now_ns) / 1e6);
            }
            std::fflush(stdout);
        }
    } host{*this};
    return DriverCacheSave::PlaySave(host);
}

void PipelineCache::ReportDriverCacheSaves() const {
    if (!driver_cache_save_in_play) {
        return;
    }
    const auto& saves = driver_cache_saves;
    std::printf("GPU cache: driver cache saves during play: %llu saved, %llu failed, %llu dropped at the "
                "exit; skipped %llu times with too few new pipelines, %llu within the interval, %llu "
                "while pipelines compiled\n",
                static_cast<unsigned long long>(saves.saved),
                static_cast<unsigned long long>(saves.failed),
                static_cast<unsigned long long>(saves.dropped),
                static_cast<unsigned long long>(saves.too_few),
                static_cast<unsigned long long>(saves.too_soon),
                static_cast<unsigned long long>(saves.compiling));
    std::fflush(stdout);
}

PipelineCache::~PipelineCache() {
    StopDriverCacheSaver();
    std::scoped_lock lock{Registry().mutex};
    std::erase(Registry().caches, this);
    Sync();
}

using Shader::HwStage;
using Shader::Output;
using Shader::SwStage;

constexpr static auto SpirvVersion1_6 = 0x00010600U;

constexpr static std::array DescriptorHeapSizes = {
    vk::DescriptorPoolSize{vk::DescriptorType::eUniformBuffer, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageBuffer, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampledImage, 8192},
    vk::DescriptorPoolSize{vk::DescriptorType::eStorageImage, 1024},
    vk::DescriptorPoolSize{vk::DescriptorType::eSampler, 1024},
};

static u32 MapOutputs(std::span<Shader::OutputMap, 3> outputs, const AmdGpu::VsOutputControl& ctl) {
    u32 num_outputs = 0;

    if (ctl.vs_out_misc_enable) {
        auto& misc_vec = outputs[num_outputs++];
        misc_vec[0] = ctl.use_vtx_point_size ? Output::PointSize : Output::None;
        misc_vec[1] = ctl.use_vtx_edge_flag
                          ? Output::EdgeFlag
                          : (ctl.use_vtx_gs_cut_flag ? Output::GsCutFlag : Output::None);
        misc_vec[2] =
            ctl.use_vtx_kill_flag
                ? Output::KillFlag
                : (ctl.use_vtx_render_target_idx ? Output::RenderTargetIndex : Output::None);
        misc_vec[3] = ctl.use_vtx_viewport_idx ? Output::ViewportIndex : Output::None;
    }

    if (ctl.vs_out_ccdist0_enable) {
        auto& ccdist0 = outputs[num_outputs++];
        ccdist0[0] = ctl.IsClipDistEnabled(0)
                         ? Output::ClipDist0
                         : (ctl.IsCullDistEnabled(0) ? Output::CullDist0 : Output::None);
        ccdist0[1] = ctl.IsClipDistEnabled(1)
                         ? Output::ClipDist1
                         : (ctl.IsCullDistEnabled(1) ? Output::CullDist1 : Output::None);
        ccdist0[2] = ctl.IsClipDistEnabled(2)
                         ? Output::ClipDist2
                         : (ctl.IsCullDistEnabled(2) ? Output::CullDist2 : Output::None);
        ccdist0[3] = ctl.IsClipDistEnabled(3)
                         ? Output::ClipDist3
                         : (ctl.IsCullDistEnabled(3) ? Output::CullDist3 : Output::None);
    }

    if (ctl.vs_out_ccdist1_enable) {
        auto& ccdist1 = outputs[num_outputs++];
        ccdist1[0] = ctl.IsClipDistEnabled(4)
                         ? Output::ClipDist4
                         : (ctl.IsCullDistEnabled(4) ? Output::CullDist4 : Output::None);
        ccdist1[1] = ctl.IsClipDistEnabled(5)
                         ? Output::ClipDist5
                         : (ctl.IsCullDistEnabled(5) ? Output::CullDist5 : Output::None);
        ccdist1[2] = ctl.IsClipDistEnabled(6)
                         ? Output::ClipDist6
                         : (ctl.IsCullDistEnabled(6) ? Output::CullDist6 : Output::None);
        ccdist1[3] = ctl.IsClipDistEnabled(7)
                         ? Output::ClipDist7
                         : (ctl.IsCullDistEnabled(7) ? Output::CullDist7 : Output::None);
    }

    return num_outputs;
}

const Shader::RuntimeInfo& PipelineCache::BuildRuntimeInfo(PipelineSelection& sel, HwStage stage,
                                                             SwStage l_stage) {
    auto& info = sel.runtime_infos[u32(l_stage)];
    const auto& regs = (*sel.regs);
    const auto BuildCommon = [&](const auto& program) {
        info.props.num_user_data = program.settings.num_user_regs;
        info.props.num_input_vgprs = program.settings.vgpr_comp_cnt;
        info.props.num_allocated_vgprs = program.NumVgprs();
        info.props.fp_denorm_mode32 = program.settings.fp_denorm_mode32;
        info.props.fp_denorm_mode16_64 = program.settings.fp_denorm_mode64;
        info.props.fp_round_mode32 = program.settings.fp_round_mode32;
        info.props.fp_round_mode16_64 = program.settings.fp_round_mode64;
    };
    info.Initialize(stage, l_stage);
    switch (stage) {
    case HwStage::Local: {
        BuildCommon(regs.ls_program);
        Shader::TessellationDataConstantBuffer tess_constants{};
        const auto* hull_info = sel.infos[u32(SwStage::TessellationControl)];
        hull_info->ReadTessConstantBuffer(tess_constants);
        info.hw.ls.ls_stride = tess_constants.ls_stride;
        break;
    }
    case HwStage::Hull:
        BuildCommon(regs.hs_program);
        break;
    case HwStage::Export:
        BuildCommon(regs.es_program);
        info.hw.es.vertex_data_size = regs.vgt_esgs_ring_itemsize;
        break;
    case HwStage::Geometry: {
        BuildCommon(regs.gs_program);
        info.hw.gs.num_outputs = MapOutputs(info.hw.gs.outputs, regs.vs_output_control);
        info.hw.gs.output_vertices = regs.vgt_gs_max_vert_out;
        info.hw.gs.num_invocations =
            regs.vgt_gs_instance_cnt.IsEnabled() ? regs.vgt_gs_instance_cnt.count : 1;
        if (regs.stage_enable.raw == AmdGpu::ShaderStageEnable::LsHsEsGs) {
            info.hw.gs.in_primitive = [&]() {
                switch (regs.tess_config.topology) {
                case AmdGpu::TessellationTopology::Point:
                    return AmdGpu::PrimitiveType::PointList;
                case AmdGpu::TessellationTopology::Line:
                    return AmdGpu::PrimitiveType::LineList;
                case AmdGpu::TessellationTopology::TriangleCw:
                case AmdGpu::TessellationTopology::TriangleCcw:
                    return AmdGpu::PrimitiveType::TriangleList;
                default:
                    UNREACHABLE();
                }
            }();
        } else {
            info.hw.gs.in_primitive = regs.primitive_type;
        }
        for (u32 stream_id = 0; stream_id < Shader::GsMaxOutputStreams; ++stream_id) {
            info.hw.gs.out_primitive[stream_id] =
                regs.vgt_gs_out_prim_type.GetPrimitiveType(stream_id);
        }
        info.hw.gs.in_vertex_data_size = regs.vgt_esgs_ring_itemsize;
        info.hw.gs.out_vertex_data_size = regs.vgt_gs_vert_itemsize[0];
        info.hw.gs.mode = regs.vgt_gs_mode.mode;
        const auto params_vc = AmdGpu::GetParams(regs.vs_program);
        info.hw.gs.vs_copy = params_vc.code;
        info.hw.gs.vs_copy_hash = params_vc.hash;
        DumpShader(info.hw.gs.vs_copy, info.hw.gs.vs_copy_hash, Shader::HwStage::Vertex, 0,
                   "copy.bin");
        break;
    }
    case HwStage::Vertex: {
        BuildCommon(regs.vs_program);
        info.hw.vs.user_clip_plane_mask = regs.clipper_control.user_clip_plane_enable;
        info.hw.vs.num_outputs = MapOutputs(info.hw.vs.outputs, regs.vs_output_control);
        info.hw.vs.emulate_depth_negative_one_to_one =
            !instance.IsDepthClipControlSupported() &&
            regs.clipper_control.clip_space == AmdGpu::ClipSpace::MinusWToW;
        info.hw.vs.clip_disable = regs.IsClipDisabled();
        info.hw.vs.motion_vectors =
            u8((sel.capture ? Shader::MotionVectors::VertexCapture : 0) | (sel.motion ? 1 : 0));
        break;
    }
    case HwStage::Fragment: {
        BuildCommon(regs.ps_program);
        info.hw.fs.en_flags = regs.ps_input_ena;
        info.hw.fs.addr_flags = regs.ps_input_addr;
        info.hw.fs.num_inputs = regs.num_interp;
        info.hw.fs.front_face_all_bits = regs.barycentric_control.front_face_all_bits;
        info.hw.fs.num_samples =
            regs.ps_input_addr.sample_coverage_ena && regs.ps_input_ena.sample_coverage_ena
                ? regs.aa_config.NumSamples()
                : 1;
        info.hw.fs.z_export_format = regs.z_export_format;
        info.hw.fs.motion_vectors = sel.motion;
        info.hw.fs.depth_first =
            profile.early_fragment_tests && regs.depth_shader_control.depth_before_shader;
        u8 stencil_ref_export_enable = regs.depth_shader_control.stencil_op_val_export_enable |
                                       regs.depth_shader_control.stencil_test_val_export_enable;
        info.hw.fs.mrtz_mask = regs.depth_shader_control.z_export_enable |
                               (stencil_ref_export_enable << 1) |
                               (regs.depth_shader_control.mask_export_enable << 2) |
                               (regs.depth_shader_control.coverage_to_mask_enable << 3);
        const auto& cb0_blend = regs.blend_control[0];
        if (cb0_blend.enable) {
            info.hw.fs.dual_source_blending =
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_dst_factor) ||
                LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.color_src_factor);
            if (cb0_blend.separate_alpha_blend) {
                info.hw.fs.dual_source_blending |=
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_dst_factor) ||
                    LiverpoolToVK::IsDualSourceBlendFactor(cb0_blend.alpha_src_factor);
            }
        } else {
            info.hw.fs.dual_source_blending = false;
        }
        const auto& ps_inputs = regs.ps_inputs;
        for (u32 i = 0; i < regs.num_interp; i++) {
            info.hw.fs.inputs[i] = {
                .param_index = u8(ps_inputs[i].input_offset),
                .is_default = bool(ps_inputs[i].use_default),
                .is_flat = bool(ps_inputs[i].flat_shade),
                .default_value = u8(ps_inputs[i].default_value),
            };
        }
        for (u32 i = 0; i < Shader::MaxColorBuffers; i++) {
            info.hw.fs.color_buffers[i] = sel.graphics_key.color_buffers[i];
        }
        // Lowered user clip planes ride the same emulation path as guest-exported distances, so
        // the fragment side arms whenever the hardware vertex stage lowers them, keeping its input
        // locations in sync with the shifted vertex outputs.
        const bool lowers_user_clip_planes =
            regs.clipper_control.user_clip_plane_enable &&
            !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Geometry));
        info.hw.fs.clip_distance_emulation =
            ((regs.vs_output_control.clip_distance_enable &&
              !regs.stage_enable.IsStageEnabled(static_cast<u32>(HwStage::Local))) ||
             lowers_user_clip_planes) &&
            profile.needs_clip_distance_emulation;
        break;
    }
    case HwStage::Compute: {
        CreationLift::FillCompute(info, liverpool->GetCsRegs());
        break;
    }
    default:
        break;
    }
    switch (l_stage) {
    case SwStage::Vertex:
        info.sw.vs.step_rate_0 = regs.vgt_instance_step_rate_0;
        info.sw.vs.step_rate_1 = regs.vgt_instance_step_rate_1;
        info.sw.vs.vertex_sgpr_offset = sel.draw_indirect_params.vertex_sgpr_offset;
        info.sw.vs.instance_sgpr_offset = sel.draw_indirect_params.instance_sgpr_offset;
        info.sw.vs.tess_emulated_primitive =
            regs.primitive_type == AmdGpu::PrimitiveType::RectList ||
            regs.primitive_type == AmdGpu::PrimitiveType::QuadList;
        break;
    case SwStage::TessellationControl: {
        info.sw.tcs.num_input_control_points = regs.ls_hs_config.hs_input_control_points;
        info.sw.tcs.num_threads = regs.ls_hs_config.hs_output_control_points;
        info.sw.tcs.tess_type = regs.tess_config.type;
        info.sw.tcs.offchip_lds_enable = regs.hs_program.settings.oc_lds_en;
        break;
    }
    case SwStage::TessellationEval: {
        info.sw.tes.tess_type = regs.tess_config.type;
        info.sw.tes.tess_topology = regs.tess_config.topology;
        info.sw.tes.tess_partitioning = regs.tess_config.partitioning;
        break;
    }
    default:
        break;
    }
    return info;
}

PipelineCache::PipelineCache(const Instance& instance_, Scheduler& scheduler_,
                             AmdGpu::Liverpool* liverpool_, u32 sparse_page_shift)
    : instance{instance_}, scheduler{scheduler_}, liverpool{liverpool_},
      desc_heap{instance, scheduler.GetWorkSemaphore(), DescriptorHeapSizes} {
    sel.regs = &liverpool->regs;
    const auto& vk12_props = instance.GetVk12Properties();
    profile = Shader::Profile{
        .max_viewport_width = instance.GetMaxViewportWidth(),
        .max_viewport_height = instance.GetMaxViewportHeight(),
        .max_shared_memory_size = instance.MaxComputeSharedMemorySize(),
        .supported_spirv = SpirvVersion1_6,
        .subgroup_size = instance.SubgroupSize(),
        .sparse_page_shift = sparse_page_shift,
        .support_int8 = instance.IsShaderInt8Supported(),
        .support_int16 = instance.IsShaderInt16Supported(),
        .support_int64 = instance.IsShaderInt64Supported(),
        .support_float16 = instance.IsShaderFloat16Supported(),
        .support_float64 = instance.IsShaderFloat64Supported(),
        .supports_denorm_behavior_independence =
            vk12_props.denormBehaviorIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .supports_rounding_mode_independence =
            vk12_props.roundingModeIndependence != vk::ShaderFloatControlsIndependence::eNone,
        .support_fp16_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat16),
        .support_fp16_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat16),
        .support_fp16_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat16),
        .support_fp32_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat32),
        .support_fp32_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat32),
        .support_fp32_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat32),
        .support_fp64_denorm_preserve = bool(vk12_props.shaderDenormPreserveFloat64),
        .support_fp64_denorm_flush = bool(vk12_props.shaderDenormFlushToZeroFloat64),
        .support_fp64_round_to_zero = bool(vk12_props.shaderRoundingModeRTZFloat64),
        .support_fp16_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat16),
        .support_fp32_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat32),
        .support_fp64_signed_zero_inf_nan_preserve =
            bool(vk12_props.shaderSignedZeroInfNanPreserveFloat64),
        .supports_image_load_store_lod = instance_.IsImageLoadStoreLodSupported(),
        .supports_native_cube_calc = instance_.IsAmdGcnShaderSupported(),
        .supports_trinary_minmax = instance_.IsAmdShaderTrinaryMinMaxSupported(),
        .supports_buffer_fp32_atomic_min_max =
            instance_.IsShaderAtomicFloatBuffer32MinMaxSupported(),
        .supports_image_fp32_atomic_min_max = instance_.IsShaderAtomicFloatImage32MinMaxSupported(),
        .supports_buffer_int64_atomics = instance_.IsBufferInt64AtomicsSupported(),
        .supports_shared_int64_atomics = instance_.IsSharedInt64AtomicsSupported(),
        .supports_workgroup_explicit_memory_layout =
            instance_.IsWorkgroupMemoryExplicitLayoutSupported(),
        .supports_amd_shader_explicit_vertex_parameter =
            instance_.IsAmdShaderExplicitVertexParameterSupported(),
        .supports_fragment_shader_barycentric = instance_.IsFragmentShaderBarycentricSupported(),
        .supports_shader_subgroup_clock = instance_.IsShaderSubgroupClockSupported(),
        .needs_manual_interpolation = instance.IsFragmentShaderBarycentricSupported() &&
                                      instance.GetDriverID() == vk::DriverId::eNvidiaProprietary,
        // bbport: older NVIDIA (Pascal) has no barycentrics; BB_INTERP_INT_FIX=0/1 overrides.
        .needs_integer_interpolation_fix = [&] {
            if (const char* env = std::getenv("BB_INTERP_INT_FIX")) {
                return env[0] == '1';
            }
            return !instance.IsFragmentShaderBarycentricSupported() &&
                   instance.GetDriverID() == vk::DriverId::eNvidiaProprietary;
        }(),
        .needs_lds_barriers = instance.GetDriverID() == vk::DriverId::eNvidiaProprietary ||
                              instance.GetDriverID() == vk::DriverId::eMesaKosmickrisp,
        .needs_buffer_offsets = instance.StorageMinAlignment() > 4,
        .needs_unorm_fixup = instance.GetDriverID() == vk::DriverId::eMesaKosmickrisp,
        .needs_clip_distance_emulation = instance.GetDriverID() == vk::DriverId::eNvidiaProprietary,
        .supports_shader_stencil_export = instance_.IsShaderStencilExportSupported(),
        // bbport: native shaders, on unless BB_NATIVE_SHADERS=0 (the launcher's "Legacy shader
        // compiler"). Uniform buffers need the per-buffer offset in the push data (a 64-byte
        // uniform alignment can leave a remainder) and the 64 KiB range the shaders declare.
        .uniform_constant_buffers =
            [] {
                const char* env = std::getenv("BB_NATIVE_SHADERS");
                return !(env && env[0] == '0');
            }() &&
            instance.StorageMinAlignment() > 4 && instance.UniformMinAlignment() <= 256 &&
            instance.GetPhysicalDevice().getProperties().limits.maxUniformBufferRange >= 65536,
    };
    // bbport: the native constant-buffer layout and binding, and the console's early depth
    // order. They are part of the profile, so the caches start again when one changes.
    const auto switch_on = [](const char* name) {
        const char* env = std::getenv(name);
        return !(env && env[0] == '0');
    };
    profile.uniform_dword_layout = profile.uniform_constant_buffers &&
                                   instance.IsUniformBufferStandardLayoutSupported() &&
                                   switch_on("BB_UBO_DWORDS");
    // Opt-in: the constant buffers the GPU wrote (500-650 a frame at the test spot) then need a
    // GPU copy each, which ends the render pass: more passes and stalls than the offsets cost.
    profile.uniform_exact_base = profile.uniform_constant_buffers && [] {
        const char* env = std::getenv("BB_UBO_EXACT");
        return env && env[0] == '1';
    }();
    // Opt-in: measured slower at the test spot (Profile::early_fragment_tests).
    profile.early_fragment_tests = [] {
        const char* env = std::getenv("BB_EARLY_Z");
        return env && env[0] == '1';
    }();
    // bbport: which stages take uniform buffers, to find where they cost GPU time. BB_UBO_STAGES
    // lists them (fs, vs, gs, tcs, tes, cs; "none" for none); unset, all of them.
    const char* ubo_stages = std::getenv("BB_UBO_STAGES");
    if (ubo_stages && profile.uniform_constant_buffers) {
        static constexpr std::pair<const char*, Shader::SwStage> names[] = {
            {"fs", Shader::SwStage::Fragment},
            {"vs", Shader::SwStage::Vertex},
            {"gs", Shader::SwStage::Geometry},
            {"tcs", Shader::SwStage::TessellationControl},
            {"tes", Shader::SwStage::TessellationEval},
            {"cs", Shader::SwStage::Compute},
        };
        const std::string list = std::string(",") + ubo_stages + ",";
        u8 skip = 0;
        for (const auto& [name, stage] : names) {
            if (list.find(std::string(",") + name + ",") == std::string::npos) {
                skip |= u8(1u << static_cast<u32>(stage));
            }
        }
        profile.uniform_stage_skip = skip;
    }
    profile.flatbuf_storage = profile.uniform_constant_buffers && !switch_on("BB_UBO_FLATBUF");
    // bbport: pixel shader arithmetic the driver may fuse; BB_FS_CONTRACT=0 keeps it unfused.
    profile.fragment_exact_fp = !switch_on("BB_FS_CONTRACT");
    // bbport: manual interpolation only where it matters; BB_INTERP_HW=0 for every input.
    profile.manual_interpolation_all = profile.needs_manual_interpolation && !switch_on("BB_INTERP_HW");
    profile.container_lean_flat = Lantern::Switches::Get().container_lean_flat && Lifter::ContainerEnabled() &&
                                  Lifter::GetMode() != Lifter::Mode::Off;
    if (profile.container_lean_flat) {
        std::printf("Container lift: the flat table is bound only to shaders that read it (LANTERN_CONTAINER_LEAN_FLAT=1)\n");
    }
    if (profile.uniform_constant_buffers) {
        std::printf("Native shaders: constant buffers as uniform buffers (BB_NATIVE_SHADERS=0: "
                    "legacy), %s, %s, stages: %s (BB_UBO_STAGES), user data in %s "
                    "(BB_UBO_FLATBUF)\n",
                    profile.uniform_dword_layout ? "dwords (BB_UBO_DWORDS=0: uvec4s)" : "uvec4s",
                    profile.uniform_exact_base ? "bound at the V# (BB_UBO_EXACT=1)"
                                               : "offset in push data (BB_UBO_EXACT=1: bound at the V#)",
                    ubo_stages ? ubo_stages : "all",
                    profile.flatbuf_storage ? "a storage buffer" : "a uniform buffer");
    }
    std::printf("Early depth: DEPTH_BEFORE_SHADER %s (BB_EARLY_Z); pixel shader float math %s "
                "(BB_FS_CONTRACT)%s\n",
                profile.early_fragment_tests ? "honoured" : "ignored",
                profile.fragment_exact_fp ? "unfused, as GCN" : "fused by the driver",
                !profile.needs_manual_interpolation ? ""
                : profile.manual_interpolation_all
                    ? "; inputs interpolated by GCN's formula (BB_INTERP_HW=0)"
                    : "; inputs interpolated by the GPU unless a shader needs GCN's exact formula "
                      "(BB_INTERP_HW)");
    fresh_flats_on = [] {
        const char* env = std::getenv("LANTERN_FRESH_FLATS");
        return !(env && env[0] == '0');
    }();
    memo_mode = BbEngine::Batch::Switch("LANTERN_PIPELINE_MEMO");
    if (memo_mode == BbEngine::Batch::Compare) {
        memo_step = BbEngine::Batch::Register("pipeline memo (stage A)", memo_mode);
    }
    if (memo_mode != BbEngine::Batch::Off) {
        std::printf("Pipeline memo: %s (LANTERN_PIPELINE_MEMO), the registers' pipeline is still used\n",
                    memo_mode == BbEngine::Batch::Compare ? "probed and compared" : "probed");
    }
    ids_mode = BbEngine::PipelineIds::Mode(BbEngine::Batch::Switch("LANTERN_PIPELINE_IDS"));
    if (ids_mode == BbEngine::PipelineIds::Compare) {
        ids_step = BbEngine::Batch::Register("pipeline ids (id tuple's pipeline vs the key's)", BbEngine::Batch::Compare);
        BbEngine::Batch::Box(ids_step);
    }
    if (ids_mode != BbEngine::PipelineIds::Off) {
        std::printf("Pipeline ids: LANTERN_PIPELINE_IDS=%d, %s\n", int(ids_mode),
                    ids_mode == BbEngine::PipelineIds::On
                        ? "a draw's pipeline is found by its interned stage, vertex input, blend and raster ids"
                        : "every draw is looked up by its key and the id tuple's pipeline is compared");
    }
    CreateNativeCache();
    WarmUp();
    creation_lift_on = Lantern::Switches::Get().gx_compute_lift && Lifter::ContainerEnabled() &&
                       Lifter::GetMode() != Lifter::Mode::Off;
    if (creation_lift_on) {
        CreationLift::Start(profile);
        BbEngine::GxShaderStore::SetComputeSink(&CreationLift::Queue);
        std::printf("Compute lift at creation: on (LANTERN_GX_COMPUTE_LIFT=1), GX's compute shaders are lifted through the container path when made\n");
    }
    StartDriverCacheSaver();
    std::scoped_lock lock{Registry().mutex};
    Registry().caches.push_back(this);
}


// bbport: shader/pipeline compile time on the GPU thread, reported by BB_FRAME_STATS (reset every
// stats window). The _total pair only grows: the stall lines and the overlay's "Building shaders"
// note take differences of it.
std::atomic<u64> g_bb_compile_ns, g_bb_compile_ns_total;
std::atomic<u32> g_bb_compiles, g_bb_compiles_total;
namespace {
struct CompileTimer {
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~CompileTimer() {
        const u64 ns = u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now() - start)
                               .count());
        g_bb_compile_ns += ns;
        g_bb_compile_ns_total += ns;
        ++g_bb_compiles;
        ++g_bb_compiles_total;
    }
};
} // namespace

bool PipelineCache::PrepareGraphicsPipeline(PipelineSelection& worker_sel) {
    // Tessellation stages read constant buffers from memory at selection time: not prepared.
    if (worker_sel.regs->stage_enable.hs_en) {
        return false;
    }
    return RefreshGraphicsKey(worker_sel) && !worker_sel.worker->failed;
}

const GraphicsPipeline* PipelineCache::TryPreparedPipeline(const PreparedDraw& prepared,
                                                           BbEngine::PipelineMemo::Prepared& reason) {
    namespace Memo = BbEngine::PipelineMemo;
    const u32 state = prepared.state.load(std::memory_order_acquire);
    if (state != PreparedDraw::Ready) {
        reason = state == PreparedDraw::Pending ? Memo::Pending : Memo::Unavailable;
        return nullptr;
    }
    if (prepared.reg_checksum != liverpool->gfx_reg_checksum) {
        reason = Memo::Checksum;
        return nullptr;
    }
    // Same registers; the stage programs and their flattened user data (which also covers
    // everything read from guest memory for the specialization) must match as well. This is
    // the per-stage work GetProgram does on the regular path.
    const auto& regs = liverpool->regs;
    for (u32 i = 0; i < prepared.num_stages; ++i) {
        const auto& stage = prepared.stages[i];
        const auto* pgm = regs.ProgramForStage(static_cast<u32>(stage.hw_stage));
        if (!pgm || !pgm->Address<u32*>()) {
            reason = Memo::Program;
            return nullptr;
        }
        const auto params = AmdGpu::GetParams(*pgm);
        if (params.hash != stage.hash) {
            reason = Memo::Program;
            return nullptr;
        }
        auto& info = const_cast<Program*>(stage.program)->info;
        info.pgm_base = params.Base();
        info.user_data = params.user_data;
        fresh_flats.Forget(&info);
        {
            BbSections::ScopeA tables_scope{BbSections::ATables};
            info.RefreshFlatBuf();
        }
        fresh_flats.Note(&info, info.pgm_base, info.user_data.data(), info.user_data.size());
        if (info.pgm_base != stage.pgm_base || info.flattened_ud_buf.size() != stage.flat_size ||
            std::memcmp(info.flattened_ud_buf.data(), stage.flat,
                        stage.flat_size * sizeof(u32)) != 0) {
            reason = Memo::Flat;
            return nullptr;
        }
    }
    if ((prepared.key.motion_vectors & Shader::MotionVectors::VertexCapture) &&
        !position_capture.load(std::memory_order_relaxed)) {
        reason = Memo::NoPipeline;
        return nullptr;
    }
    const auto it = graphics_pipelines.find(prepared.key, prepared.key_hash);
    if (it == graphics_pipelines.end()) {
        reason = Memo::NoPipeline;
        return nullptr;
    }
    if (PipelineManifest::First(*it->second)) PipelineManifest::Taken('g', std::hash<GraphicsPipelineKey>{}(prepared.key), false);
    reason = Memo::Used;
    return it->second.get();
}

bool PipelineCache::RestoreGxPipeline(const GxPipeline& memo, bool from_record) {
    fresh_flats.Reset();
    const auto& regs = liverpool->regs;
    if (regs.stage_enable.raw != AmdGpu::ShaderStageEnable::VgtStages::Vs) {
        return false;
    }
    const auto restore = [&](Shader::Info* info, HwStage stage, u32 bit) {
        if (!info) {
            return true;
        }
        const auto* pgm = regs.ProgramForStage(static_cast<u32>(stage));
        if (!pgm || !pgm->Address<u32*>()) {
            return false;
        }
        info->pgm_base = reinterpret_cast<VAddr>(pgm->Address<u32*>());
        info->user_data = pgm->user_data;
        if (from_record && info->table_plan.valid && !info->tables_pending &&
            info->table_plan.flat_dwords == info->srt_info.flattened_bufsize_dw) {
            info->flattened_ud_buf.resize(info->srt_info.flattened_bufsize_dw);
            std::memcpy(info->flattened_ud_buf.data(), info->user_data.data(), info->user_data.size_bytes());
            gx_unfilled |= bit;
        } else {
            info->RefreshFlatBuf();
        }
        return true;
    };
    return restore(memo.vertex, HwStage::Vertex, 1) && restore(memo.fragment, HwStage::Fragment, 2);
}

void PipelineCache::NoteGxRecords() {
    if (((gx_hits + gx_misses + gx_none) & 0xfffff) != 0xfffff) {
        return;
    }
    std::printf("GX records: pipelines %llu from the record, %llu from the registers and remembered, %llu with no record, "
                "%zu remembered%s%llu differ\n",
                static_cast<unsigned long long>(gx_hits), static_cast<unsigned long long>(gx_misses),
                static_cast<unsigned long long>(gx_none), gx_pipelines.size(),
                BbEngine::GxRecords::Checked() ? ", checked: " : ", unchecked: ",
                static_cast<unsigned long long>(gx_differ));
    std::fflush(stdout);
}

bool PipelineCache::MemoKey(const DrawIndirectParams& params, u64& key) {
    const auto& regs = liverpool->regs;
    auto& k = memo_key;
    k.Clear();
    u32 stages = 0;
    if (regs.stage_enable.raw == AmdGpu::ShaderStageEnable::VgtStages::Vs) {
        stages = 2;
    } else if (regs.stage_enable.raw == AmdGpu::ShaderStageEnable::VgtStages::EsGs) {
        stages = 4;
    } else {
        return false;
    }
    k.Add(regs.stage_enable);
    k.Add(regs.primitive_type);
    k.Add(u64(params.vertex_sgpr_offset) << 32 | params.instance_sgpr_offset);
    const auto& db = regs.depth_buffer;
    k.Add(u32(db.DepthValid()) | u32(db.StencilValid()) << 1);
    k.Add(db.z_info);
    k.Add(db.stencil_info);
    k.Add(regs.depth_render_override);
    k.Add(regs.depth_shader_control);
    k.Add(regs.clipper_control);
    k.Add(regs.polygon_control);
    k.Add(regs.ls_hs_config);
    k.Add(regs.tess_config);
    k.Add(regs.color_control);
    k.Add(regs.color_shader_mask);
    k.Add(regs.color_target_mask);
    k.Add(regs.color_export_format);
    for (u32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        k.Add(u32(bool(col_buf)));
        k.Add(col_buf.info);
        k.Add(col_buf.attrib);
        k.Add(regs.blend_control[cb]);
    }
    k.Add(regs.vs_output_control);
    k.Add(regs.vgt_gs_mode);
    k.Add(regs.vgt_strmout_config);
    k.Add(regs.vgt_gs_instance_cnt);
    k.Add(regs.vgt_gs_out_prim_type);
    k.Add(regs.vgt_esgs_ring_itemsize);
    k.Add(regs.vgt_gs_vert_itemsize[0]);
    k.Add(u32(regs.vgt_gs_max_vert_out));
    k.Add(regs.ps_input_ena);
    k.Add(regs.ps_input_addr);
    k.Add(u32(regs.num_interp));
    k.Add(regs.barycentric_control);
    k.Add(regs.aa_config);
    k.Add(regs.z_export_format);
    k.Add(regs.vgt_instance_step_rate_0);
    k.Add(regs.vgt_instance_step_rate_1);
    for (u32 i = 0; i < regs.num_interp && i < regs.ps_inputs.size(); ++i) {
        k.Add(regs.ps_inputs[i]);
    }
    for (u32 stage = 0; stage < stages; ++stage) {
        const auto* pgm = regs.ProgramForStage(stage);
        if (!pgm || !pgm->Address<u32*>()) {
            k.Add(u64(stage) << 56);
            continue;
        }
        k.Add(pgm->settings);
        k.Add(AmdGpu::GetParams(*pgm).hash);
    }
    if (k.Overflow()) {
        return false;
    }
    key = k.Hash();
    return true;
}

void PipelineCache::NoteMemo() {
    const bool stats = Lantern::Switches::Get().frame_stats;
    if (!stats || (memo_draws & 1023) != 0) {
        return;
    }
    static auto window = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - window < std::chrono::seconds(5)) {
        return;
    }
    window = now;
    char line[512];
    BbEngine::PipelineMemo::FormatStats(memo.TakeStats(), memo_mode == BbEngine::Batch::Compare,
                                        memo.Size(), line, sizeof(line));
    std::printf("%s\n", line);
}

const GraphicsPipeline* PipelineCache::GetGraphicsPipeline(const DrawIndirectParams params,
                                                           const PreparedDraw* prepared,
                                                           u64 gx_record) {
    FollowPositionCapture();
    fresh_flats.Reset();
    if (memo_mode == BbEngine::Batch::Off) {
        return SelectGraphicsPipeline(params, prepared, gx_record);
    }
    using Clock = std::chrono::steady_clock;
    const bool timed = (++memo_draws & 63) == 0;
    const auto start = timed ? Clock::now() : Clock::time_point{};
    u64 key = 0;
    const bool keyable = MemoKey(params, key);
    const void* remembered = memo.Probe(keyable, key);
    const auto keyed = timed ? Clock::now() : Clock::time_point{};
    const GraphicsPipeline* pipeline = SelectGraphicsPipeline(params, prepared, gx_record);
    if (timed) {
        const auto end = Clock::now();
        memo.Time(u64(std::chrono::duration_cast<std::chrono::nanoseconds>(keyed - start).count()),
                  u64(std::chrono::duration_cast<std::chrono::nanoseconds>(end - keyed).count()));
    }
    if (pipeline && remembered && memo_mode == BbEngine::Batch::Compare) {
        const bool same = memo.Compare(remembered, pipeline);
        if (memo_step) {
            BbEngine::Batch::Note(memo_step, same);
        }
    }
    if (pipeline && keyable) {
        memo.Remember(key, pipeline);
    }
    NoteMemo();
    return pipeline;
}

const GraphicsPipeline* PipelineCache::SelectGraphicsPipeline(const DrawIndirectParams params,
                                                              const PreparedDraw* prepared,
                                                              u64 gx_record) {
    namespace Memo = BbEngine::PipelineMemo;
    used_prepared = nullptr;
    gx_unfilled = 0;
    prepared_reason = Memo::Rejected;
    const bool gx_use = BbEngine::GxRecords::Used() && gx_record && gx_pipelines.contains(gx_record);
    if (prepared && gx_use) {
        prepared_reason = Memo::Records;
    } else if (prepared) {
        BbSections::ScopeA prepared_scope{BbSections::APrepared};
        if (const auto* pipeline = TryPreparedPipeline(*prepared, prepared_reason);
            pipeline && !CompilingCapture(pipeline)) {
            used_prepared = prepared;
            return pipeline;
        }
    }
    const GraphicsPipeline* gx_expected = nullptr;
    if (BbEngine::GxRecords::On()) {
        if (!gx_record) {
            ++gx_none;
        } else if (const auto memo = gx_pipelines.find(gx_record); memo != gx_pipelines.end()) {
            ++gx_hits;
            NoteGxRecords();
            if (BbEngine::GxRecords::Checked()) {
                gx_expected = memo->second.pipeline;
            } else if (RestoreGxPipeline(memo->second, gx_use) && !CompilingCapture(memo->second.pipeline)) {
                return memo->second.pipeline;
            }
        } else {
            ++gx_misses;
            NoteGxRecords();
        }
    }
    gx_unfilled = 0;
    BbSections::ScopeA key_scope{BbSections::AKey};
    sel.draw_indirect_params = params;
    if (!RefreshGraphicsKey(sel)) {
        return nullptr;
    }
    const auto remember = [&](const GraphicsPipeline* pipeline) {
        if (gx_expected && gx_expected != pipeline) {
            ++gx_differ;
            std::printf("GX records: a record chose another pipeline than the registers (%llu so far)\n",
                        static_cast<unsigned long long>(gx_differ));
        }
        if (gx_record && !gx_expected &&
            liverpool->regs.stage_enable.raw == AmdGpu::ShaderStageEnable::VgtStages::Vs) {
            if (gx_pipelines.size() >= (1u << 18)) {
                gx_pipelines.clear();
            }
            gx_pipelines[gx_record] = {pipeline,
                                       const_cast<Shader::Info*>(sel.infos[static_cast<u32>(SwStage::Vertex)]),
                                       const_cast<Shader::Info*>(sel.infos[static_cast<u32>(SwStage::Fragment)])};
        }
        return pipeline;
    };
    bool is_new = false;
    const GraphicsPipeline* const pipeline = PipelineByIds(is_new);
    if (PipelineManifest::First(*pipeline)) PipelineManifest::Taken('g', std::hash<GraphicsPipelineKey>{}(sel.graphics_key), is_new);
    const GraphicsPipeline* chosen = PlainWhileCompiling(pipeline);
    return chosen == pipeline ? remember(chosen) : chosen;
}

const GraphicsPipeline* PipelineCache::PipelineByIds(bool& is_new) {
    namespace Ids = BbEngine::PipelineIds;
    const Ids::Use use = Ids::Judge(BbEngine::ProofBox::Live(ids_mode), ids_off);
    Ids::Tuple tuple;
    bool known = false;
    const GraphicsPipeline* by_tuple = nullptr;
    if (use != Ids::Use::Key) {
        ++ids_counts.n[Ids::Lookups];
        const auto* bytes = reinterpret_cast<const u8*>(&sel.graphics_key);
        known = pipeline_ids.Of(std::span<const u8>(bytes, sizeof(GraphicsPipelineKey)), tuple, ids_counts);
        if (!known) ++ids_counts.n[Ids::Refused];
        by_tuple = pipeline_id_table.Find(tuple, known);
        ++ids_counts.n[by_tuple ? Ids::TupleHits : Ids::TupleMisses];
        if (by_tuple && use == Ids::Use::Tuple) {
            NotePipelineIds();
            return by_tuple;
        }
    }
    const auto [it, fresh] = graphics_pipelines.try_emplace(sel.graphics_key);
    is_new = fresh;
    if (fresh) {
        const auto pipeline_hash = std::hash<GraphicsPipelineKey>{}(sel.graphics_key);
        LOG_INFO(Render_Vulkan, "Compiling graphics pipeline {:#x}", pipeline_hash);
        if (pipeline_ready_counts) [[unlikely]] pipeline_compile_stats.new_pipeline_stages.fetch_add(u64(std::ranges::count_if(sel.infos, [](const auto* info) { return info != nullptr; })), std::memory_order_relaxed);
        CompileTimer timer;

        GraphicsPipeline::SerializationSupport sdata{};
        std::scoped_lock cache_lock{native_cache_mutex};
        it.value() = std::make_unique<GraphicsPipeline>(
            instance, scheduler, desc_heap, profile, sel.graphics_key, *pipeline_cache, sel.infos,
            sel.runtime_infos, sel.fetch_shader, sel.modules, sdata, false);

        RegisterPipelineData(sel.graphics_key, pipeline_hash, sdata);
        ++num_new_pipelines;
        NoteDriverCachePipeline();

        if (EmulatorSettings.IsShaderCollect()) {
            for (auto stage = 0; stage < MaxShaderStages; ++stage) {
                if (sel.infos[stage]) {
                    auto& m = sel.modules[stage];
                    module_related_pipelines[m].emplace_back(sel.graphics_key);
                }
            }
        }
        sel.fetch_shader.reset();
    }
    const GraphicsPipeline* const by_key = it->second.get();
    if (use == Ids::Use::Key) {
        return by_key;
    }
    if (use == Ids::Use::TupleAndCheck && by_tuple) {
        ++ids_counts.n[Ids::Checked];
        const bool same = Ids::Same(by_tuple, by_key);
        if (ids_step) {
            BbEngine::Batch::Note(ids_step, same);
        }
        if (!same) {
            ++ids_counts.n[Ids::Differ];
            ids_off = true;
            char line[512];
            Ids::FormatDifference(line, sizeof line, tuple, std::hash<GraphicsPipelineKey>{}(sel.graphics_key),
                                  std::hash<GraphicsPipelineKey>{}(by_tuple->GetGraphicsKey()));
            std::printf("%s\n", line);
            std::fflush(stdout);
            pipeline_id_table.ForgetAll();
            return by_key;
        }
    }
    pipeline_id_table.Remember(tuple, known, by_key);
    NotePipelineIds();
    return by_key;
}

void PipelineCache::ForgetPipelineIds(const GraphicsPipelineKey& key) {
    if (const auto it = graphics_pipelines.find(key); it != graphics_pipelines.end()) {
        ids_counts.n[BbEngine::PipelineIds::Forgotten] += pipeline_id_table.Forget(it->second.get());
    }
}

void PipelineCache::NotePipelineIds() {
    namespace Ids = BbEngine::PipelineIds;
    if (!Lantern::Switches::Get().frame_stats || (ids_counts.n[Ids::Lookups] % Ids::kPublishEvery) != 0) {
        return;
    }
    std::array<std::size_t, Ids::kKinds> distinct{};
    for (u32 k = 0; k < Ids::kKinds; ++k) {
        distinct[k] = pipeline_ids.Distinct(Ids::Kind(k));
    }
    char line[768];
    Ids::FormatCounts(line, sizeof line, ids_mode, ids_counts, pipeline_id_table.Size(), distinct);
    std::printf("%s\n", line);
    std::fflush(stdout);
}

void PipelineCache::SetPositionCapture(bool enabled) {
    position_capture.store(enabled, std::memory_order_relaxed);
}

void PipelineCache::FollowPositionCapture() {
    const bool capture = position_capture.load(std::memory_order_relaxed);
    if (capture == capture_seen.load(std::memory_order_relaxed)) {
        return;
    }
    gx_pipelines.clear();
    plain_variants.clear();
    capture_seen.store(capture, std::memory_order_release);
}

bool PipelineCache::CompilingCapture(const GraphicsPipeline* pipeline) const noexcept {
    return (pipeline->GetGraphicsKey().motion_vectors & Shader::MotionVectors::VertexCapture) != 0 &&
           !pipeline->HandleIfReady();
}

const GraphicsPipeline* PipelineCache::PlainWhileCompiling(const GraphicsPipeline* capture) {
    if (!CompilingCapture(capture)) {
        return capture;
    }
    const auto [found, fresh] = plain_variants.try_emplace(capture, nullptr);
    if (fresh) {
        sel.hold_capture = true;
        const bool plain_key = RefreshGraphicsKey(sel);
        sel.hold_capture = false;
        if (const auto plain = plain_key ? graphics_pipelines.find(sel.graphics_key) : graphics_pipelines.end();
            plain != graphics_pipelines.end()) {
            found->second = plain->second.get();
        }
    }
    const GraphicsPipeline* plain = found->second;
    if (!RtLive::PlainWhileCompiling(false, plain && plain->HandleIfReady())) {
        return !fresh || RefreshGraphicsKey(sel) ? capture : nullptr;
    }
    capture_waits.fetch_add(1, std::memory_order_relaxed);
    return plain;
}

const ComputePipeline* PipelineCache::GetComputePipeline() {
    fresh_flats.Reset();
    if (!RefreshComputeKey()) {
        return nullptr;
    }
    const auto [it, is_new] = compute_pipelines.try_emplace(compute_key);
    if (is_new) {
        const auto pipeline_hash = std::hash<ComputePipelineKey>{}(compute_key);
        LOG_INFO(Render_Vulkan, "Compiling compute pipeline {:#x}", pipeline_hash);
        CompileTimer timer;

        ComputePipeline::SerializationSupport sdata{};
        std::scoped_lock cache_lock{native_cache_mutex};
        it.value() = std::make_unique<ComputePipeline>(instance, scheduler, desc_heap, profile,
                                                       *pipeline_cache, compute_key, *sel.infos[0],
                                                       sel.modules[0], sdata, false);
        RegisterPipelineData(compute_key, sdata);
        ++num_new_pipelines;
        NoteDriverCachePipeline();

        if (EmulatorSettings.IsShaderCollect()) {
            auto& m = sel.modules[0];
            module_related_pipelines[m].emplace_back(compute_key);
        }
    }
    if (PipelineManifest::First(*it->second)) PipelineManifest::Taken('c', compute_key.value, is_new);
    return it->second.get();
}

bool PipelineCache::RefreshGraphicsKey(PipelineSelection& sel) {
    std::memset(&sel.graphics_key, 0, sizeof(GraphicsPipelineKey));
    const auto& regs = (*sel.regs);
    auto& key = sel.graphics_key;

    const bool db_enabled = regs.depth_buffer.DepthValid() || regs.depth_buffer.StencilValid();

    key.z_format = regs.depth_buffer.DepthValid() ? regs.depth_buffer.z_info.format
                                                  : AmdGpu::DepthBuffer::ZFormat::Invalid;
    key.stencil_format = regs.depth_buffer.StencilValid()
                             ? regs.depth_buffer.stencil_info.format
                             : AmdGpu::DepthBuffer::StencilFormat::Invalid;
    key.depth_clamp_enable = !regs.depth_render_override.disable_viewport_clamp;
    key.depth_clip_enable = regs.clipper_control.ZclipEnable();
    key.clip_space = regs.clipper_control.clip_space;
    key.provoking_vtx_last = regs.polygon_control.provoking_vtx_last;
    key.prim_type = regs.primitive_type;
    key.polygon_mode = regs.polygon_control.PolyMode();
    key.patch_control_points =
        regs.stage_enable.hs_en ? regs.ls_hs_config.hs_input_control_points : 0;
    key.logic_op = regs.color_control.rop3;
    key.depth_samples = db_enabled ? regs.depth_buffer.NumSamples() : 1;
    key.num_samples = key.depth_samples;
    key.cb_shader_mask = regs.color_shader_mask;

    const bool skip_cb_binding =
        regs.color_control.mode == AmdGpu::ColorControl::OperationMode::Disable;

    // Only potentially animated G-buffer draws may use the extra motion attachment. The
    // ordinary stage variant is needed first to inspect the vertex shader's resources.
    bool motion_possible = false;
    {
        u32 bound = 0;
        for (s32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS && !skip_cb_binding; ++cb) {
            bound += (regs.color_buffers[cb] && regs.color_target_mask.GetMask(cb)) ? 1 : 0;
        }
        motion_possible = object_motion_enabled && bound >= 5 &&
                          !regs.color_buffers[Shader::MotionVectors::Output] &&
                          regs.depth_buffer.DepthValid() &&
                          regs.depth_buffer.NumSamples() == 1 && !regs.IsClipDisabled() &&
                          regs.stage_enable.raw == AmdGpu::ShaderStageEnable::VgtStages::Vs;
    }
    sel.motion = false;
    sel.capture = false;
    if (position_capture.load(std::memory_order_relaxed) && !sel.hold_capture) {
        u32 bound = 0;
        for (s32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS && !skip_cb_binding; ++cb) {
            bound += (regs.color_buffers[cb] && regs.color_target_mask.GetMask(cb)) ? 1 : 0;
        }
        sel.capture = (bound == 0 || bound >= 5) && regs.depth_buffer.DepthValid() &&
                      regs.depth_buffer.NumSamples() == 1 && !regs.IsClipDisabled() &&
                      regs.stage_enable.raw == AmdGpu::ShaderStageEnable::VgtStages::Vs;
    }

    // First pass to fill render target information needed by shader recompiler
    for (s32 cb = 0; cb < AmdGpu::NUM_COLOR_BUFFERS && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        if (!col_buf || !regs.color_target_mask.GetMask(cb)) {
            // No attachment bound or writing to it is disabled.
            continue;
        }

        // Fill color target information
        auto& color_buffer = key.color_buffers[cb];
        color_buffer.data_format = col_buf.GetDataFmt();
        color_buffer.num_format = col_buf.GetNumberFmt();
        color_buffer.num_conversion = col_buf.GetNumberConversion();
        color_buffer.export_format = regs.color_export_format.GetFormat(cb);
        color_buffer.swizzle = col_buf.Swizzle();

        const auto& bc = regs.blend_control[cb];
        color_buffer.blend_self_scale =
            bc.enable && !col_buf.info.blend_bypass &&
            (bc.color_func == AmdGpu::BlendControl::BlendFunc::Min ||
             bc.color_func == AmdGpu::BlendControl::BlendFunc::Max) &&
            bc.color_src_factor == AmdGpu::BlendControl::BlendFactor::SrcColor &&
            bc.color_dst_factor == AmdGpu::BlendControl::BlendFactor::DstColor;
    }

    // Compile and bind shader stages
    if (!RefreshGraphicsStages(sel)) {
        return false;
    }
    if (motion_possible) {
        const auto* vs = sel.infos[static_cast<u32>(Shader::SwStage::Vertex)];
        if (vs) {
            // Shaders with a bone palette (motion_history.h). Small skeletons (weapons,
            // props) also include static world pieces: the rasterizer gives those
            // history only while their constants change.
            for (const auto& resource : vs->buffers) {
                if (resource.IsSpecial()) continue;
                const auto buffer = resource.GetSharp(*vs);
                if (buffer.Valid() && buffer.GetStride() == 16 &&
                    Motion::ClassifyBuffer(buffer.GetSize()) != Motion::BufferRole::Other) {
                    sel.motion = true;
                    break;
                }
            }
        }
        // BB_MOTION_SELECT_LOG=1: each G-buffer vertex shader once, with its buffer sizes
        // and the selection, to find animated models that the size rule leaves out.
        static const bool select_log = [] {
            const char* value = std::getenv("BB_MOTION_SELECT_LOG");
            return value && value[0] == '1';
        }();
        if (select_log && vs) {
            std::string sizes;
            for (const auto& resource : vs->buffers) {
                if (resource.IsSpecial()) continue;
                const auto buffer = resource.GetSharp(*vs);
                sizes += fmt::format(" {}/{}", buffer.GetSize(), buffer.GetStride());
            }
            static std::mutex log_mutex;
            static std::unordered_set<u64> logged;
            std::scoped_lock lock{log_mutex};
            if (logged.insert(vs->pgm_hash ^ std::hash<std::string>{}(sizes)).second) {
                std::printf("Motion select: vs %016llx %s, buffers (size/stride):%s\n",
                            static_cast<unsigned long long>(vs->pgm_hash),
                            sel.motion ? "ON " : "off", sizes.c_str());
            }
        }
        // Keep the old broad path available for visual A/B tests.
        static const bool all_motion = [] {
            const char* value = std::getenv("BB_OBJECT_MOTION_ALL");
            return value && value[0] == '1';
        }();
        if (all_motion) {
            sel.motion = true;
        }
        if (sel.motion && !RefreshGraphicsStages(sel)) {
            return false;
        }
    }

    // Second pass to mask out render targets not written by shader and fill remaining info
    u8 color_samples = 0;
    bool all_color_samples_same = true;
    for (s32 cb = 0; cb < key.num_color_attachments && !skip_cb_binding; ++cb) {
        const auto& col_buf = regs.color_buffers[cb];
        const u32 target_mask = regs.color_target_mask.GetMask(cb);
        if (!col_buf || !target_mask) {
            continue;
        }
        if ((key.mrt_mask & (1u << cb)) == 0) {
            std::memset(&key.color_buffers[cb], 0, sizeof(Shader::PsColorBuffer));
            continue;
        }

        // Fill color blending information
        if (regs.blend_control[cb].enable && !col_buf.info.blend_bypass) {
            key.blend_controls[cb] = regs.blend_control[cb];
        }

        // Apply swizzle to target mask
        key.write_masks[cb] =
            vk::ColorComponentFlags{key.color_buffers[cb].swizzle.ApplyMask(target_mask)};

        // Fill color samples
        const u8 prev_color_samples = std::exchange(color_samples, col_buf.NumSamples());
        all_color_samples_same &= color_samples == prev_color_samples || prev_color_samples == 0;
        key.color_samples[cb] = color_samples;
        key.num_samples = std::max(key.num_samples, color_samples);
    }

    if (sel.capture) {
        key.motion_vectors = Shader::MotionVectors::VertexCapture;
    }
    if (sel.motion) {
        constexpr u32 mv = Shader::MotionVectors::Output;
        key.motion_vectors |= 1;
        key.mrt_mask |= 1u << mv;
        key.num_color_attachments = mv + 1;
        auto& color_buffer = key.color_buffers[mv];
        color_buffer.data_format = AmdGpu::DataFormat::Format32_32_32_32;
        color_buffer.num_format = AmdGpu::NumberFormat::Float;
        color_buffer.swizzle = AmdGpu::IdentityMapping;
        key.write_masks[mv] = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                              vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
        key.color_samples[mv] = 1;
    }

    // Force all color samples to match depth samples to avoid unsupported MSAA configuration
    if (color_samples != 0) {
        const bool depth_mismatch = db_enabled && color_samples != key.depth_samples;
        if (!all_color_samples_same && !instance.IsMixedAnySamplesSupported() ||
            all_color_samples_same && depth_mismatch && !instance.IsMixedDepthSamplesSupported()) {
            key.color_samples.fill(key.depth_samples);
            key.num_samples = key.depth_samples;
        }
    }

    return true;
}

bool PipelineCache::RefreshGraphicsStages(PipelineSelection& sel) {
    const auto& regs = (*sel.regs);
    auto& key = sel.graphics_key;
    sel.fetch_shader = std::nullopt;

    Shader::Backend::Bindings binding{};
    BbEngine::FetchGuard::Refusal fetch_refused{};
    const auto bind_stage = [&](HwStage stage_in, SwStage stage_out) -> bool {
        const auto stage_in_idx = static_cast<u32>(stage_in);
        const auto stage_out_idx = static_cast<u32>(stage_out);
        if (!regs.stage_enable.IsStageEnabled(stage_in_idx)) {
            key.stage_hashes[stage_out_idx] = 0;
            sel.infos[stage_out_idx] = nullptr;
            return false;
        }

        const auto* pgm = regs.ProgramForStage(stage_in_idx);
        if (!pgm || !pgm->Address<u32*>()) {
            key.stage_hashes[stage_out_idx] = 0;
            sel.infos[stage_out_idx] = nullptr;
            return false;
        }

        const auto params = AmdGpu::GetParams(*pgm);
        std::optional<Shader::Gcn::FetchShaderData> fetch_shader_;
        std::tie(sel.infos[stage_out_idx], sel.modules[stage_out_idx], fetch_shader_,
                 key.stage_hashes[stage_out_idx]) =
            GetProgram(sel, stage_in, stage_out, params, binding);
        if (BbEngine::FetchGuard::Refused(sel.infos[stage_out_idx], sel.worker != nullptr, fetch_refused, params.hash, stage_in, regs)) return false;
        if (fetch_shader_) {
            sel.fetch_shader = fetch_shader_;
        }
        return true;
    };

    sel.infos.fill(nullptr);
    sel.modules.fill(nullptr);

    bind_stage(HwStage::Fragment, SwStage::Fragment);

    const auto* fs_info = sel.infos[static_cast<u32>(SwStage::Fragment)];
    key.mrt_mask = fs_info ? fs_info->mrt_mask : 0u;
    key.num_color_attachments = std::bit_width(key.mrt_mask);

    switch (regs.stage_enable.raw) {
    case AmdGpu::ShaderStageEnable::VgtStages::EsGs:
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (regs.vgt_gs_mode.onchip || regs.vgt_strmout_config.raw) {
            LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported, skipping");
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (!bind_stage(HwStage::Vertex, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::LsHsEsGs:
        if (!instance.IsTessellationSupported()) {
            return false;
        }
        if (!instance.IsGeometryStageSupported()) {
            LOG_WARNING(Render_Vulkan, "Geometry shader stage unsupported, skipping");
            return false;
        }
        if (regs.vgt_gs_mode.onchip || regs.vgt_strmout_config.raw) {
            LOG_WARNING(Render_Vulkan, "Geometry shader features unsupported, skipping");
            return false;
        }
        if (!bind_stage(HwStage::Hull, SwStage::TessellationControl)) {
            return false;
        }
        if (!bind_stage(HwStage::Export, SwStage::TessellationEval)) {
            return false;
        }
        if (!bind_stage(HwStage::Local, SwStage::Vertex)) {
            return false;
        }
        if (!bind_stage(HwStage::Geometry, SwStage::Geometry)) {
            return false;
        }
        break;
    case AmdGpu::ShaderStageEnable::VgtStages::Vs:
        bind_stage(HwStage::Vertex, SwStage::Vertex);
        break;
    default:
        LOG_WARNING(Render_Vulkan, "unimplemented shader stage {}", (u32)regs.stage_enable.raw);
        return false;
    }
    if (BbEngine::FetchGuard::Any(fetch_refused)) return false;

    const auto* vs_info = sel.infos[static_cast<u32>(SwStage::Vertex)];
    if (vs_info && sel.fetch_shader && !instance.IsVertexInputDynamicState()) {
        // Without vertex input dynamic state, the pipeline needs to specialize on format.
        // Stride will still be handled outside the pipeline using dynamic state.
        u32 vertex_binding = 0;
        for (const auto& attrib : sel.fetch_shader->attributes) {
            const auto& buffer = attrib.GetSharp(*vs_info);
            ASSERT_MSG(vertex_binding < MaxVertexBufferCount,
                       "Vertex attribute binding count exceeded limit: {} >= {}", vertex_binding,
                       MaxVertexBufferCount);
            key.vertex_buffer_formats[vertex_binding++] =
                Vulkan::LiverpoolToVK::SurfaceFormat(buffer.GetDataFmt(), buffer.GetNumberFmt());
        }
    }

    return true;
}

bool PipelineCache::RefreshComputeKey() {
    Shader::Backend::Bindings binding{};
    const auto& cs_pgm = liverpool->GetCsRegs();
    const auto cs_params = AmdGpu::GetParams(cs_pgm);
    std::tie(sel.infos[0], sel.modules[0], sel.fetch_shader, compute_key.value) =
        GetProgram(sel, HwStage::Compute, SwStage::Compute, cs_params, binding);
    return true;
}

vk::ShaderModule PipelineCache::CompileModule(Shader::Info& info, Shader::RuntimeInfo& runtime_info,
                                              const std::span<const u32>& code, size_t perm_idx,
                                              Shader::Backend::Bindings& binding,
                                              const Shader::Info* layout) {
    LOG_INFO(Render_Vulkan, "Compiling {} shader {:#x} {}", info.hw_stage, info.pgm_hash,
             perm_idx != 0 ? "(permutation)" : "");
    if (pipeline_ready_counts) [[unlikely]] pipeline_compile_stats.stages_translated.fetch_add(1, std::memory_order_relaxed);
    DumpShader(code, info.pgm_hash, info.hw_stage, perm_idx, "bin");
    CompileTimer timer;

    const auto runtime_before = runtime_info;
    const auto binding_before = binding;
    std::vector<u32> spv;
    bool from_container = false;
    const bool effect = EffectShaders::KeepRecompiledHash(info.pgm_hash, true, true) ||
                        info.pgm_hash == EffectShaders::SsaoHash || info.pgm_hash == EffectShaders::SsrHash ||
                        info.pgm_hash == EffectShaders::MotionBlurHash;
    if (layout ? layout->from_container
               : Lifter::ContainerEnabled() && Lifter::GetMode() != Lifter::Mode::Off && !effect) {
        Shader::Info candidate = info;
        auto why = Lifter::ContainerInfo(candidate, runtime_before, profile, code, Lifter::GuestFacts(code));
        if (why.empty()) {
            candidate.RefreshFlatBuf();
            auto lifted = Lifter::LiftContainerInto(candidate, runtime_before, profile, binding_before, code, layout);
            if (lifted.ok()) {
                candidate.uses_tone_curve = lifted.uses_tone_curve;
                info = std::move(candidate);
                spv = std::move(lifted.spirv);
                from_container = true;
            } else {
                why = "lift: " + lifted.decline;
            }
        }
        if (!from_container) {
            if (layout) {
                LOG_ERROR(Render_Vulkan, "Container path declined permutation {} of {:#x}: {}", perm_idx,
                          info.pgm_hash, why);
            } else {
                LOG_INFO(Render_Vulkan, "Container path declined {:#x}: {}", info.pgm_hash, why);
            }
        }
    }
    if (from_container) {
        info.AddBindings(binding);
    } else {
        const auto ir_program = Shader::TranslateProgram(code, pools, info, runtime_info, profile);
        Shader::Native::Capture(info, runtime_before, code, profile);
        Shader::Native::StoreState(info, runtime_before, code, perm_idx);
        spv = Shader::Backend::SPIRV::EmitSPIRV(profile, runtime_info, ir_program, binding);
        if (Lifter::GetMode() != Lifter::Mode::Off && !EffectShaders::KeepRecompiled(info)) {
            auto lifted = Lifter::Lift(Lifter::MakeInput(info, runtime_before, profile, binding_before, code));
            if (lifted.ok() && lifted.uses_tone_curve == info.uses_tone_curve) {
                spv = std::move(lifted.spirv);
            } else {
                LOG_INFO(Render_Vulkan, "Lifter declined {:#x}: {}", info.pgm_hash, lifted.decline);
            }
        }
    }
    return FinishModule(info, binding_before, std::move(spv), code, perm_idx);
}

vk::ShaderModule PipelineCache::FinishModule(Shader::Info& info, const Shader::Backend::Bindings& binding_before,
                                             std::vector<u32> spv, std::span<const u32> code, size_t perm_idx) {
    DumpShader(spv, info.pgm_hash, info.hw_stage, perm_idx, "spv");

    vk::ShaderModule module;

    auto patch = GetShaderPatch(info.pgm_hash, info.hw_stage, perm_idx, "spv");
    const bool is_patched = patch && EmulatorSettings.IsPatchShaders();
    const auto effect_shader = EffectShaders::Replacement(info, profile, binding_before);
    const auto effect_patch = effect_shader.empty() ? EffectShaders::Patched(info, spv) : std::nullopt;
    if (is_patched) {
        LOG_INFO(Loader, "Loaded patch for {} shader {:#x}", info.hw_stage, info.pgm_hash);
        module = CompileSPV(*patch, instance.GetDevice());
    } else if (!effect_shader.empty()) {
        module = CompileSPV(effect_shader, instance.GetDevice());
    } else if (effect_patch) {
        module = CompileSPV(*effect_patch, instance.GetDevice());
    } else {
        module = CompileSPV(spv, instance.GetDevice());
    }

    const auto name = GetShaderName(info.hw_stage, info.pgm_hash, perm_idx);
    Vulkan::SetObjectName(instance.GetDevice(), module, name);
    if (EmulatorSettings.IsShaderCollect()) {
        DebugState.CollectShader(name, info.sw_stage, module, spv, code,
                                 patch ? *patch : std::span<const u32>{}, is_patched);
    }

    RegisterShaderBinary(std::move(spv), info.pgm_hash, perm_idx);
    return module;
}

PipelineCache::Result PipelineCache::GetProgram(PipelineSelection& sel, HwStage hw_stage,
                                                SwStage sw_stage,
                                                const Shader::ShaderParams& params,
                                                Shader::Backend::Bindings& binding) {
    auto runtime_info = BuildRuntimeInfo(sel, hw_stage, sw_stage);
    if (sel.worker) {
        // bbport: draw-preparation worker: look up only, with the worker's own Info copy.
        auto& worker = *sel.worker;
        std::shared_lock lk{programs_mutex};
        const auto found_program = program_cache.find(params.hash);
        if (found_program == program_cache.end() || !found_program->second->info_template) {
            worker.failed = true;
            return {};
        }
        const Program* program = found_program->second.get();
        auto [it_info, new_info] = worker.infos.try_emplace(program, *program->info_template);
        auto& info = it_info->second;
        info.pgm_base = params.Base();
        info.user_data = params.user_data;
        // The walk of resource tables and the fetch shader parse read guest memory through
        // pointers in the registers; ahead of the GPU thread that memory may already be
        // reused. A fault returns here (runtime_fault_recover) and the draw is left to the GPU
        // thread. A jump out of the specialization leaks its partial allocations (rare).
        // bbport: the worker's own recovery point for the whole draw (DrawPreparation::WorkerLoop)
        // comes back after this one: jumping there would leave programs_mutex locked.
        BbRecoverBuf* const outer_recover = runtime_fault_recover;
        BbRecoverBuf recover;
        if (BB_RECOVER_SET(recover)) {
            runtime_fault_recover = outer_recover;
            worker.failed = true;
            return {};
        }
        runtime_fault_recover = &recover;
        info.RefreshFlatBuf();
        if (!info.from_container && Shader::Native::CaptureEnabled()) Shader::Native::Capture(info, runtime_info, params.code, profile);
        auto spec = Shader::StageSpecialization(info, runtime_info, profile, binding);
        runtime_fault_recover = outer_recover;
        if (info.has_fetch_shader && !spec.fetch_shader_data) {
            worker.failed = true;
            return {};
        }
        const auto it = std::ranges::find(program->modules, spec, &Program::Module::spec);
        if (it == program->modules.end()) {
            worker.failed = true;
            return {};
        }
        info.AddBindings(binding);
        const size_t perm_idx = std::distance(program->modules.begin(), it);
        if (!info.from_container && !std::atomic_ref<bool>(it->state_stored).load(std::memory_order_relaxed) && Shader::Native::StatesEnabled()) { runtime_fault_recover = &recover; Shader::Native::StoreState(info, runtime_info, params.code, perm_idx); runtime_fault_recover = outer_recover; std::atomic_ref<bool>(it->state_stored).store(true, std::memory_order_relaxed); }
        worker.stages.push_back(
            {program, params.hash, hw_stage, info.pgm_base, &info.flattened_ud_buf});
        return std::make_tuple(&info, it->module, it->spec.fetch_shader_data,
                               HashCombine(params.hash, perm_idx));
    }

    auto it_pgm = program_cache.find(params.hash); // this thread is the only writer
    bool adopted = false;
    if (it_pgm == program_cache.end() && creation_lift_on && hw_stage == HwStage::Compute && AdoptCreated(params)) {
        it_pgm = program_cache.find(params.hash);
        adopted = it_pgm != program_cache.end();
    }
    if (it_pgm == program_cache.end()) {
        auto new_program = std::make_unique<Program>(hw_stage, sw_stage, params);
        BbEngine::FetchGuard::Parsed fetch;
        if (BbEngine::FetchGuard::SkipNew(new_program->info, hw_stage, params.code, fetch)) return {};
        BbEngine::GxShaderStore::NoteTranslated(static_cast<u32>(hw_stage), params.hash, params.Base());
        auto start = binding;
        const auto* const outer_fetch_override = Shader::Gcn::fetch_override;
        if (fetch) Shader::Gcn::fetch_override = &*fetch;
        const auto module =
            CompileModule(new_program->info, runtime_info, params.code, 0, binding);
        auto spec = Shader::StageSpecialization(new_program->info, runtime_info, profile, start);
        Shader::Gcn::fetch_override = outer_fetch_override;
        const auto perm_hash = HashCombine(params.hash, 0);

        RegisterShaderMeta(new_program->info, spec.fetch_shader_data, spec, perm_hash, 0);
        new_program->AddPermut(module, std::move(spec));
        new_program->info_template = std::make_unique<Shader::Info>(new_program->info);
        Program* program = new_program.get();
        {
            std::unique_lock lk{programs_mutex};
            program_cache.emplace(params.hash, std::move(new_program));
        }
        return std::make_tuple(&program->info, module, program->modules[0].spec.fetch_shader_data,
                               perm_hash);
    }

    auto& program = it_pgm.value();
    if (!program->info_template) {
        // Programs loaded by the pipeline cache warm-up get their template on first use.
        std::unique_lock lk{programs_mutex};
        program->info_template = std::make_unique<Shader::Info>(program->info);
    }
    auto& info = program->info;
    info.pgm_base = params.Base(); // Needs to be actualized for inline cbuffer address fixup
    info.user_data = params.user_data;
    if (!fresh_flats_on ||
        !fresh_flats.Fresh(&info, info.pgm_base, info.user_data.data(), info.user_data.size())) {
        fresh_flats.Forget(&info);
        info.RefreshFlatBuf();
        fresh_flats.Note(&info, info.pgm_base, info.user_data.data(), info.user_data.size());
    }
    if (!info.from_container && Shader::Native::CaptureEnabled()) Shader::Native::Capture(info, runtime_info, params.code, profile);
    auto spec = Shader::StageSpecialization(info, runtime_info, profile, binding);
    if (BbEngine::FetchGuard::SkipKnown(info, spec.fetch_shader_data)) return {};

    size_t perm_idx = program->modules.size();
    u64 perm_hash = HashCombine(params.hash, perm_idx);

    vk::ShaderModule module{};

    // bbport: consecutive draws of a program almost always use the same permutation.
    auto it = program->last_used < program->modules.size() &&
                      program->modules[program->last_used].spec == spec
                  ? program->modules.begin() + program->last_used
                  : std::ranges::find(program->modules, spec, &Program::Module::spec);
    if (adopted) CreationLift::NoteFirstDispatch(it != program->modules.end());
    if (it != program->modules.end()) {
        program->last_used = std::distance(program->modules.begin(), it);
        if (!info.from_container && !std::atomic_ref<bool>(it->state_stored).load(std::memory_order_relaxed) && Shader::Native::StatesEnabled()) { Shader::Native::StoreState(info, runtime_info, params.code, program->last_used); std::atomic_ref<bool>(it->state_stored).store(true, std::memory_order_relaxed); }
    }
    if (it == program->modules.end()) {
        perm_idx = SavedPermutationIndex(program->modules, params.hash, spec);
        perm_hash = HashCombine(params.hash, perm_idx);
        auto new_info = Shader::Info(hw_stage, sw_stage, params);
        const auto* const outer_fetch_override = Shader::Gcn::fetch_override;
        if (spec.fetch_shader_data) Shader::Gcn::fetch_override = &*spec.fetch_shader_data;
        module = CompileModule(new_info, runtime_info, params.code, perm_idx, binding, &info);
        Shader::Gcn::fetch_override = outer_fetch_override;

        RegisterShaderMeta(info, spec.fetch_shader_data, spec, perm_hash, perm_idx);
        std::unique_lock lk{programs_mutex};
        program->InsertPermut(module, std::move(spec), perm_idx);
    } else {
        info.AddBindings(binding);
        module = it->module;
        perm_idx = std::distance(program->modules.begin(), it);
        perm_hash = HashCombine(params.hash, perm_idx);
    }
    return std::make_tuple(&program->info, module,
                           program->modules[perm_idx].spec.fetch_shader_data, perm_hash);
}

bool PipelineCache::AdoptCreated(const Shader::ShaderParams& params) {
    std::unique_ptr<CreationLift::Lifted> lifted;
    if (CreationLift::Take(params.hash, &lifted) != CreationLift::Took::Ready || !lifted) {
        return false;
    }
    if (EffectShaders::KeepRecompiledHash(params.hash, true, true) || params.hash == EffectShaders::SsaoHash ||
        params.hash == EffectShaders::SsrHash || params.hash == EffectShaders::MotionBlurHash) {
        CreationLift::NoteAdopted(false);
        return false;
    }
    auto program = std::make_unique<Program>(HwStage::Compute, SwStage::Compute, params);
    program->info = std::move(lifted->info);
    program->info.pgm_base = params.Base();
    program->info.user_data = params.user_data;
    auto spec = Shader::StageSpecialization(program->info, lifted->runtime, profile, Shader::Backend::Bindings{});
    const vk::ShaderModule module =
        FinishModule(program->info, Shader::Backend::Bindings{}, std::move(lifted->spv), params.code, 0);
    const auto perm_hash = HashCombine(params.hash, 0);
    RegisterShaderMeta(program->info, spec.fetch_shader_data, spec, perm_hash, 0);
    program->AddPermut(module, std::move(spec));
    program->info_template = std::make_unique<Shader::Info>(program->info);
    {
        std::unique_lock lk{programs_mutex};
        program_cache.emplace(params.hash, std::move(program));
    }
    CreationLift::NoteAdopted(true);
    return true;
}

std::optional<vk::ShaderModule> PipelineCache::ReplaceShader(vk::ShaderModule module,
                                                             std::span<const u32> spv_code) {
    std::optional<vk::ShaderModule> new_module{};
    PipelineLibrary::Forget();
    for (const auto& [_, program] : program_cache) {
        for (auto& m : program->modules) {
            if (m.module == module) {
                const auto& d = instance.GetDevice();
                d.destroyShaderModule(m.module);
                m.module = CompileSPV(spv_code, d);
                new_module = m.module;
            }
        }
    }
    if (module_related_pipelines.contains(module)) {
        auto& pipeline_keys = module_related_pipelines[module];
        for (auto& key : pipeline_keys) {
            if (std::holds_alternative<GraphicsPipelineKey>(key)) {
                auto& graphics_key = std::get<GraphicsPipelineKey>(key);
                ForgetPipelineIds(graphics_key);
                graphics_pipelines.erase(graphics_key);
            } else if (std::holds_alternative<ComputePipelineKey>(key)) {
                auto& compute_key = std::get<ComputePipelineKey>(key);
                compute_pipelines.erase(compute_key);
            }
        }
    }
    return new_module;
}

std::string PipelineCache::GetShaderName(Shader::HwStage stage, u64 hash,
                                         std::optional<size_t> perm) {
    if (perm) {
        return fmt::format("{}_{:#018x}_{}", stage, hash, *perm);
    }
    return fmt::format("{}_{:#018x}", stage, hash);
}

void PipelineCache::DumpShader(std::span<const u32> code, u64 hash, Shader::HwStage stage,
                               size_t perm_idx, std::string_view ext) {
    if (!EmulatorSettings.IsDumpShaders()) {
        return;
    }

    using namespace Common::FS;
    const auto dump_dir = GetUserPath(PathType::ShaderDir) / "dumps";
    if (!std::filesystem::exists(dump_dir)) {
        std::filesystem::create_directories(dump_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto file = IOFile{dump_dir / filename, FileAccessMode::Create};
    file.WriteSpan(code);
}

std::optional<std::vector<u32>> PipelineCache::GetShaderPatch(u64 hash, Shader::HwStage stage,
                                                              size_t perm_idx,
                                                              std::string_view ext) {

    using namespace Common::FS;
    const auto patch_dir = GetUserPath(PathType::ShaderDir) / "patch";
    if (!std::filesystem::exists(patch_dir)) {
        std::filesystem::create_directories(patch_dir);
    }
    const auto filename = fmt::format("{}.{}", GetShaderName(stage, hash, perm_idx), ext);
    const auto filepath = patch_dir / filename;
    if (!std::filesystem::exists(filepath)) {
        return {};
    }
    const auto file = IOFile{patch_dir / filename, FileAccessMode::Read};
    std::vector<u32> code(file.GetSize() / sizeof(u32));
    file.Read(code);
    return code;
}
} // namespace Vulkan
