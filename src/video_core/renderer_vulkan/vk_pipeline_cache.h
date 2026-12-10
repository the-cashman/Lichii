// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <deque>
#include <filesystem>
#include <functional>
#include <unordered_map>
#include <thread>
#include <unordered_set>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <type_traits>
#include "common/container/unordered_map.h"
#include <vector>

#include "common/common_types.h"
#include "common/thread_worker.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/value.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/bounded_store.h"
#include "video_core/renderer_vulkan/async_draw_policy.h"
#include "video_core/renderer_vulkan/fixed_pipeline_state.h"
#include "video_core/renderer_vulkan/mesh_vertex_input.h"
#include "video_core/renderer_vulkan/vk_buffer_cache.h"
#include "video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache_prebuild.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/shader_cache.h"
#include "video_core/nx2_ir_cache.h" // nx2 shaderwarm
#include "video_core/shader_cache_v2/cache.h"
#include "video_core/shader_jobs.h"
#include "video_core/shader_stage_translation.h"

namespace Core {
class System;
}

namespace Shader::IR {
struct Program;
}

namespace VideoCore {
class ShaderNotify;
}

namespace VideoCommon::ShaderCacheV2 {
struct LogFile;
struct ProgramRecord;
} // namespace VideoCommon::ShaderCacheV2

namespace Vulkan {

using Maxwell = Tegra::Engines::Maxwell3D::Regs;

struct ComputePipelineCacheKey {
    u64 unique_hash;
    u32 shared_memory_size;
    std::array<u32, 3> workgroup_size;

    size_t Hash() const noexcept;

    bool operator==(const ComputePipelineCacheKey& rhs) const noexcept;

    bool operator!=(const ComputePipelineCacheKey& rhs) const noexcept {
        return !operator==(rhs);
    }
};
static_assert(std::has_unique_object_representations_v<ComputePipelineCacheKey>);
static_assert(std::is_trivially_copyable_v<ComputePipelineCacheKey>);
static_assert(std::is_trivially_constructible_v<ComputePipelineCacheKey>);

/// The layout of a compute pipeline whose translation does not depend on local memory.
inline constexpr u32 AnyLocalMemory = ~0U;

/// A compute pipeline in memory: the recorded key and the local memory its translation addresses,
/// the total and native compute's high allocation (see LocalMemoryHighSize), or AnyLocalMemory for
/// both. Records hold only the key, so their layout stays as it is.
struct ComputePipelineLookupKey {
    ComputePipelineCacheKey key;
    u32 local_memory_size;
    u32 local_memory_high_size;

    size_t Hash() const noexcept;

    /// The driver binary slot for this translated key, keeping legacy slots for shared layouts.
    [[nodiscard]] u64 DriverBinaryKey() const noexcept;

    bool operator==(const ComputePipelineLookupKey& rhs) const noexcept;
};
static_assert(std::has_unique_object_representations_v<ComputePipelineLookupKey>);
static_assert(std::is_trivially_copyable_v<ComputePipelineLookupKey>);

[[nodiscard]] constexpr ComputePipelineLookupKey AnyLayoutKey(const ComputePipelineCacheKey& key) {
    return {key, AnyLocalMemory, AnyLocalMemory};
}

[[nodiscard]] constexpr ComputePipelineLookupKey TranslatedComputeKey(
    const ComputePipelineLookupKey& lookup, bool depends_on_local_memory_layout) {
    return depends_on_local_memory_layout ? lookup : AnyLayoutKey(lookup.key);
}

/// The layout recorded with a pipeline. Older records can lack the native high allocation.
[[nodiscard]] ComputePipelineLookupKey RecordLookupKey(const ComputePipelineCacheKey& key,
                                                       const VideoCommon::FileEnvironment& env);

} // namespace Vulkan

namespace std {

template <>
struct hash<Vulkan::ComputePipelineCacheKey> {
    size_t operator()(const Vulkan::ComputePipelineCacheKey& k) const noexcept {
        return k.Hash();
    }
};

template <>
struct hash<Vulkan::ComputePipelineLookupKey> {
    size_t operator()(const Vulkan::ComputePipelineLookupKey& k) const noexcept {
        return k.Hash();
    }
};

} // namespace std

namespace Vulkan {

/// The pipeline translated for this layout, else one that serves every layout.
template <typename Map>
[[nodiscard]] auto FindComputePipeline(Map& cache, const ComputePipelineLookupKey& lookup) {
    const auto it{cache.find(lookup)};
    return it != cache.end() ? it : cache.find(AnyLayoutKey(lookup.key));
}

/// Whether a pipeline stored under `stored` serves a dispatch looking up `lookup`.
[[nodiscard]] inline bool ServesLookup(const ComputePipelineLookupKey& stored,
                                       const ComputePipelineLookupKey& lookup) {
    return stored == lookup || stored == AnyLayoutKey(lookup.key);
}

/// Replaces the entry at `it` with its rebuild and returns where the rebuild is now. A rebuild
/// that depends on a layout uses the layout it was translated for, which need not be the layout
/// of the dispatch that finds it built. `retire` takes the pipelines replaced.
template <typename Map, typename Retire>
typename Map::iterator PublishComputeRebuild(Map& cache, typename Map::iterator it,
                                             typename Map::mapped_type&& rebuilt, Retire&& retire) {
    if (it->second.pipeline) {
        retire(std::move(it->second.pipeline));
    }
    rebuilt.rebuilds = it->second.rebuilds + 1;
    rebuilt.used = it->second.used;
    if (rebuilt.depends_on_local_memory_layout && it->first == AnyLayoutKey(it->first.key)) {
        const ComputePipelineLookupKey layout{rebuilt.dispatch_key};
        cache.erase(it);
        bool inserted{};
        std::tie(it, inserted) = cache.try_emplace(layout);
        if (!inserted && it->second.pipeline) {
            retire(std::move(it->second.pipeline));
        }
    }
    it->second = std::move(rebuilt);
    return it;
}

/// Caches a boot-built compute entry only when the driver accepted its pipeline, leaving a
/// rejected layout uncached so a live dispatch can translate from live state.
template <typename Map>
bool CacheBuiltComputePipeline(Map& cache, const ComputePipelineLookupKey& lookup,
                               typename Map::mapped_type&& entry) {
    if (!entry.pipeline || !entry.pipeline->IsBound()) {
        return false;
    }
    return cache.emplace(lookup, std::move(entry)).second;
}

class ComputePipeline;
class DescriptorPool;
class Device;
class PipelineStatistics;
class RenderPassCache;
class Scheduler;

using VideoCommon::ShaderInfo;

using VideoCommon::ShaderPools;

struct ComputePipelineCacheEntry {
    std::unique_ptr<ComputePipeline> pipeline;
    std::string failure;
    /// Constant buffer slots that were null pointers at translation (see NullStoragePointerSlots)
    std::vector<std::pair<u32, u32>> null_pointer_slots;
    /// Constant buffer slots bound as storage buffer pointers (see MappedStoragePointerKeys)
    std::vector<u64> mapped_pointers;
    bool depends_on_local_memory_layout{};
    /// The layout of the dispatch it was translated for, when translated from the game
    ComputePipelineLookupKey dispatch_key{};
    u32 rebuilds{};
    /// Whether a dispatch looked it up yet (kept only with EDEN_NX2_STUTTER_TRACE)
    bool used{};
    /// Last Nx2ComputeWrites generation/address published for this entry's native shader.
    u64 write_schema_generation{};
    u64 write_schema_addr{};
    u64 write_schema_as{};
    /// A rebuild whose driver compile runs on a worker; this entry's pipeline is used until it is
    /// built (a compile waited on by the dispatch stalled every GPU channel for 2-3 s)
    std::unique_ptr<ComputePipelineCacheEntry> pending_rebuild;

    [[nodiscard]] ComputePipeline* Get(bool native, GPUVAddr address,
                                       const ComputePipelineCacheKey& key) const;
};

class PipelineCache : public VideoCommon::ShaderCache {
public:
    explicit PipelineCache(Tegra::MaxwellDeviceMemoryManager& device_memory_, const Device& device,
                           Scheduler& scheduler, DescriptorPool& descriptor_pool,
                           GuestDescriptorQueue& guest_descriptor_queue,
                           DescriptorBufferRing& descriptor_buffer_ring,
                           RenderPassCache& render_pass_cache, BufferCache& buffer_cache,
                           TextureCache& texture_cache, VideoCore::ShaderNotify& shader_notify_);
    ~PipelineCache();

    /// key_unchanged: no register the key reads changed since this cache's last lookup, which
    /// the caller made (EDEN_NX2_RENDER_UNLEND_FAST_DELTA).
    [[nodiscard]] GraphicsPipeline* CurrentGraphicsPipeline(bool key_unchanged = false);
    [[nodiscard]] u64 GraphicsLookups() const noexcept {
        return graphics_lookups;
    }
    /// Whether the last lookup kept the current pipeline without refreshing the key.
    [[nodiscard]] bool LastLookupKept() const noexcept {
        return last_lookup_kept;
    }

    [[nodiscard]] const DynamicFeatures& Features() const noexcept {
        return dynamic_features;
    }

    void TickFrame(bool allow_evict = true);

    [[nodiscard]] ComputePipeline* CurrentComputePipeline(u64& native_key);
    /// EDEN_NX2_RENDER_UNLEND_DISPATCH, on the back: CurrentComputePipeline when it is a plain
    /// hit (the shader known, its entry built, no rebuild pending or due, no game hook acting);
    /// nullptr, having created or retired nothing, otherwise. A retire stamps GPURender's tick,
    /// which posted dispatches it has not recorded yet would outlive.
    [[nodiscard]] ComputePipeline* UnlentComputePipeline(u64& native_key);

    /// Whether a Switch 2 dispatch whose compute pipeline is still building is skipped instead
    /// of waiting for the build, as native_async_draws decides for draws. Skipping leaves the
    /// dispatch's outputs as they are, which costs a frame of its work only when shaders wrote
    /// them before (a pass the game runs every frame); otherwise they would keep a clear value
    /// or whatever the guest left there, so those dispatches wait. A Bounded wait takes from the
    /// draws' budget.
    /// @param outputs_hold_gpu_data Every buffer byte the dispatch writes holds GPU writes, and
    ///                              every image level it writes holds storage writes.
    [[nodiscard]] bool SkipUnbuiltDispatch(ComputePipeline& pipeline, bool outputs_hold_gpu_data);

    void LoadDiskResources(u64 title_id, std::stop_token stop_loading,
                           const VideoCore::DiskResourceLoadCallback& callback);

private:
    [[nodiscard]] GraphicsPipeline* CurrentGraphicsPipelineSlowPath();

    [[nodiscard]] bool SkipPendingMeshDraw() const;

    /// Returns `pipeline` when it is built or its draw must wait for it, nullptr when the draw
    /// may be skipped while it builds (asynchronous shaders, CanDiscardPendingDraw).
    [[nodiscard]] GraphicsPipeline* BuiltPipeline(GraphicsPipeline* pipeline) noexcept;

    /// How native work with an unbuilt pipeline is handled: native_async_draws, or Skip with
    /// EDEN_NX2_ASYNC_DISCARD=1.
    [[nodiscard]] NativePendingMode NativeMode() const;

    /// Logs the bounded waits' time every 10 s.
    void LogBoundedWaits();

    /// With `keep_pointers`, the slots an evicted pipeline of this key bound stay storage buffer
    /// pointers whatever they hold now. `evicted`: a pipeline of this key was evicted.
    std::unique_ptr<GraphicsPipeline> CreateGraphicsPipeline(
        const VideoCommon::EvictedPointerSlots::Slots* keep_pointers, bool evicted);

    /// Builds the current key's pipeline again from what an evicted one kept, without translating
    std::unique_ptr<GraphicsPipeline> RebuildGraphicsPipeline(KeptGraphicsStages kept);

    /// Logs a kept pointer slot (an index of keep_pointers) that this translation would otherwise
    /// have classified as no pointer: null, unmapped, or out of range right now.
    void WarnKeptPointer(size_t program, u64 slot) const;

    /// Shader cache v2, run-time misses: the stages translated at once on shader_jobs' CPU workers
    /// while the GPU thread waited (VideoCommon::TranslateStages)
    struct ParallelTranslation {
        std::chrono::nanoseconds wait{};   ///< On the GPU thread
        std::chrono::nanoseconds stages{}; ///< The stages' translations together
        size_t count{};
    };

    /// Builds the pipeline as a job of shader_jobs with build_in_parallel, else leaves it for the
    /// caller's Build() (see BuildQueue). With `parallel` the stages translate at once on
    /// shader_jobs, each in IR pools of its own; their environments must be safe to read from those
    /// threads.
    std::unique_ptr<GraphicsPipeline> CreateGraphicsPipeline(
        ShaderPools& pools, const GraphicsPipelineCacheKey& key,
        std::span<Shader::Environment* const> envs, PipelineStatistics* statistics,
        bool build_in_parallel, std::shared_ptr<ShaderPools> emit_pools = nullptr,
        ParallelTranslation* parallel = nullptr);

    /// Released IR pools for a build, or new ones
    [[nodiscard]] std::shared_ptr<ShaderPools> TakeSparePools();
    /// Releases the pools' contents and keeps a few for later builds
    void ReturnPools(std::shared_ptr<ShaderPools> pools);

    [[nodiscard]] bool StaleNullPointerSlot(const ComputePipelineCacheEntry& entry) const;
    /// The lookup key of the current dispatch's pipeline.
    [[nodiscard]] ComputePipelineLookupKey DispatchLookupKey(
        const ComputePipelineCacheKey& key) const;

    /// Translates the current compute program, binding the pointers in keep_pointers whatever
    /// their slots hold now (see GenericEnvironment::KeepStoragePointers)
    ComputePipelineCacheEntry CreateComputePipeline(const ComputePipelineCacheKey& key,
                                                    const ShaderInfo* shader,
                                                    std::span<const u64> keep_pointers = {});

    /// Builds the pipeline as CreateGraphicsPipeline does. With `emit_pools`, which `pools` must
    /// be, the SPIR-V is emitted by the CPU stage of the pipeline's job, which takes the pools and
    /// the program. A shared-layout boot probe defers layout-dependent programs after flow analysis.
    ComputePipelineCacheEntry CreateComputePipeline(ShaderPools& pools,
                                                     const ComputePipelineLookupKey& lookup,
                                                     Shader::Environment& env,
                                                     PipelineStatistics* statistics,
                                                     bool build_in_parallel,
                                                     std::shared_ptr<ShaderPools> emit_pools = nullptr,
                                                     bool defer_local_memory = false);

    /// Where CreateGraphicsPipeline and CreateComputePipeline build; `cpu_bytes` estimates the
    /// IR a deferred emission holds
    [[nodiscard]] PipelineBuildQueue BuildQueue(bool build_in_parallel, u64 cpu_bytes = 0);

    /// Whether the device can build a cached graphics pipeline of this key: its dynamic state
    /// and provoking vertex must match the device's
    [[nodiscard]] bool KeyFitsDevice(const GraphicsPipelineCacheKey& key) const;

    /// The boot load of the v2 cache (LoadDiskResources): `log` read, its records built as jobs
    /// of shader_jobs. Without `build_at_boot` it builds, prebuilds and lowers again nothing.
    void LoadPipelinesV2(u64 title_id,
                         std::shared_ptr<const VideoCommon::ShaderCacheV2::LogFile> log,
                         std::stop_token stop_loading,
                         const VideoCore::DiskResourceLoadCallback& callback,
                         std::chrono::steady_clock::time_point load_begin, bool precache,
                         bool build_at_boot);

    /// Reads a v2 graphics record and translates its pipeline, left for Build(). Null when it
    /// doesn't translate, `incomplete` when the record lacks a value the translation reads.
    /// Throws std::ios_base::failure for a record it can't read.
    std::unique_ptr<GraphicsPipeline> TranslateCachedGraphics(std::span<const u8> payload,
                                                              const GraphicsPipelineCacheKey& key,
                                                              PipelineStatistics* statistics,
                                                              bool& incomplete);

    /// Cancels the v2 prebuild and waits for its running stages
    void StopBackgroundJobs();

    /// Returns true when the file was written and replaced the previous one. `whole`, if given,
    /// says whether what was written holds all of the cache: false after a build overtook the
    /// read (VK_INCOMPLETE) and the smaller cache the driver returned was written instead.
    bool SerializeVulkanPipelineCache(const std::filesystem::path& filename,
                                      const vk::PipelineCache& pipeline_cache, u32 cache_version,
                                      bool* whole = nullptr);

    /// Sets vulkan_pipeline_cache_restored when the file's contents were read back.
    vk::PipelineCache LoadVulkanPipelineCache(const std::filesystem::path& filename,
                                              u32 expected_cache_version);

    void QueueVulkanPipelineCacheFlush();

    /// Queues one write of the driver pipeline cache file on the serialization thread, with no
    /// throttle, or writes it now where reading the cache during a build crashes. For the end of
    /// a precache: its builds never reach the timed flush, which counts only pipelines built
    /// during play. `after_save` runs once the file was written, never when the write failed.
    void QueueVulkanPipelineCacheSave(std::function<void()> after_save = {});

    /// One build of the shader precache: a compute pipeline built and destroyed
    struct PrecacheJob {
        /// Translates the pipeline and returns its build, which is true when it built (the job's
        /// CPU and driver stages)
        Common::UniqueFunction<Common::UniqueFunction<bool>> translate;
        u64 cpu_bytes{};
    };

    /// Shader precache before the game starts (precache_shaders), on every CPU thread: the compute
    /// programs of the title's precache file (made from the game files, missing reads guessed) are
    /// built, then thrown away. They only fill the driver's shader cache, so a later build of the
    /// same pipeline finds the driver's work done. The cached graphics pipelines the boot skipped
    /// are the background prebuild's. Reports progress through `callback` and returns when it is
    /// done, skipped from the loading screen or the load is stopped.
    void PrecacheShaders(u64 title_id, std::stop_token stop_loading,
                         const VideoCore::DiskResourceLoadCallback& callback);

    // ---- nx2 shaderwarm (docs/shader-precompile.md; defined in vk_shaderwarm.cpp) ---------------
    /// The stage's translation from the per-stage cache, when it has one whose environment
    /// inputs match env (and adopts its answers into env). False: translate it.
    bool TryCachedTranslation(ShaderPools& pools, u64 unique_hash, Shader::Environment& env,
                              Shader::IR::Program& out);
    /// EDEN_NX2_IR_LEARN=1: whether live translations are stored as per-stage cache records, and
    /// arming env's query log before such a translation (no-op when off or env can't be stored).
    [[nodiscard]] bool Nx2LearnArm(Shader::Environment& env) const;
    /// The per-stage cache key of a graphics pipeline's stage (task/mesh: the program's own hash).
    [[nodiscard]] u64 Nx2StageRecordHash(const GraphicsPipelineCacheKey& key, size_t index,
                                         Shader::Environment& env) const;
    /// Stores a live translation (made with the query log armed, right after TranslateProgram) as
    /// a record under record_hash, so the next session uses it instead of translating again.
    void Nx2LearnTranslation(u64 record_hash, Shader::Environment& env,
                             const Shader::IR::Program& program);
    /// EDEN_NX2_PRECOMPILE=<pack>: translates every stage program of the pack into the per-stage
    /// cache on background threads.
    void RunPrecompile(std::filesystem::path pack_path, std::stop_token stop);
    /// Opens <title>/vulkan_ir.bin when it exists (or EDEN_NX2_PRECOMPILE makes it) and starts the
    /// precompile.
    void Nx2OpenStageCache(const std::filesystem::path& base_dir);
    void Nx2StopPrecompile();
    /// Whether a graphics pipeline's stage takes part in the per-stage translation cache, and its
    /// cached translation when a record's inputs match env.
    [[nodiscard]] bool Nx2CacheableStage(size_t index, Shader::Environment& env,
                                         bool uses_vertex_a) const;
    bool Nx2TryCachedStage(ShaderPools& pools, const GraphicsPipelineCacheKey& key, size_t index,
                           Shader::Environment& env, Shader::IR::Program& out);
    /// EDEN_NX2_PIPELINE_STATS: a native VS+PS pipeline left monolithic in library mode.
    void Nx2CountMonolithic(const GraphicsPipelineCacheKey& key, const char* reason) const;
    /// EDEN_NX2_GPL: the optimized-link workers.
    void Nx2InitGpl();
    /// EDEN_NX2_GPL_CHECK=1: logs the stage's SPIR-V inputs that differ from the precompile's;
    /// EDEN_NX2_GPL_DUMP=<dir>: writes the stage's library SPIR-V and state.
    void Nx2GplCheck(const GraphicsPipelineCacheKey& key, const Shader::IR::Program& program,
                     size_t index, std::span<const u32> spirv) const;
    /// EDEN_NX2_PIPELINE_STATS / EDEN_NX2_PIPELINE_LOG for a runtime graphics pipeline.
    void Nx2ReportGraphicsBuild(std::chrono::steady_clock::time_point begin,
                                std::chrono::steady_clock::duration env_time);
    void Nx2LogRuntimePipeline(const GraphicsEnvironments& environments,
                               const GraphicsPipeline* pipeline) const;
    /// The library path's state for a stage library made without a pipeline (precompile): the
    /// most common draw state, so the driver's cache key matches the first real use.
    [[nodiscard]] GraphicsPipelineCacheKey GplDefaultKey(Shader::Stage stage) const;
    /// The runtime info a library stage is emitted with (no previous stage; vertex attributes
    /// class-independent when the device allows it).
    [[nodiscard]] Shader::RuntimeInfo MakeGplRuntimeInfo(const Shader::IR::Program& program,
                                                         const GraphicsPipelineCacheKey& key) const;
    /// The stage's library SPIR-V (vertex set 0 / fragment set 1, own bindings, unpruned inputs).
    [[nodiscard]] std::vector<u32> EmitGplStage(Shader::IR::Program& program,
                                                const GraphicsPipelineCacheKey& key) const;

    VideoCommon::Nx2IrCache::StageCache ir_cache;
    /// Learned records stored this session (hash of the record's checks), so one translation is
    /// stored once even when several pipelines translate the stage before the record is found.
    std::mutex learned_mutex;
    std::unordered_set<u64> learned_records;
    std::jthread precompile_thread;
    /// Graphics pipeline libraries (EDEN_NX2_GPL=1, vk_gpl.h); outlives the pipelines.
    GplLibraryCache gpl_libraries;
    /// Whether the last runtime compute pipeline came from the translation cache (GPU thread).
    bool last_compute_from_ir{};
    // ---- end nx2 shaderwarm ---------------------------------------------------------------------

    const Device& device;
    Scheduler& scheduler;
    DescriptorPool& descriptor_pool;
    GuestDescriptorQueue& guest_descriptor_queue;
    DescriptorBufferRing& descriptor_buffer_ring;
    RenderPassCache& render_pass_cache;
    BufferCache& buffer_cache;
    TextureCache& texture_cache;
    VideoCore::ShaderNotify& shader_notify;
    bool use_asynchronous_shaders{};
    bool use_vulkan_pipeline_cache{};
    /// Whether this boot's Vulkan pipeline cache started from the saved file, not empty
    bool vulkan_pipeline_cache_restored{};
    std::unique_ptr<Common::ThreadWorker> fragment_library_workers;
    /// The pipelines' builds, the prebuild and the precache. Declared before the pipelines, whose
    /// builds it runs.
    std::optional<VideoCommon::ShaderJobScheduler> shader_jobs;
    /// IR of the pipelines whose job emits their SPIR-V
    QueuedIrBudget queued_ir{VideoCommon::DefaultShaderJobBudget()};
    std::optional<ScheduledPrebuild<GraphicsPipelineCacheKey, GraphicsPipeline>> scheduled_prebuild;
    /// When the boot load that started the background prebuild began, until the prebuild is done
    std::optional<std::chrono::steady_clock::time_point> prebuild_load_begin;

    GraphicsPipelineCacheKey graphics_key{};
    GraphicsPipeline* current_pipeline{};
    /// Native mesh draws' vertex input, lent by the first key of each pipeline
    MeshVertexInputs<GraphicsPipelineCacheKey> mesh_vertex_inputs;
    /// mesh_vertex_inputs holds the mesh pipelines the boot load built
    bool mesh_vertex_inputs_seeded{};
    /// graphics_key holds vertex input another key lent it instead of the registers'
    bool vertex_input_lent{};
    u64 graphics_lookups{};
    bool last_lookup_kept{};

    /// Destroys graphics pipelines unused for a while, once the GPU is done with them.
    void EvictUnusedPipelines();
    u64 frame_count{};
    /// Wait budget of native draws for unbuilt pipelines left in this frame, in microseconds
    /// (native_async_draws = Bounded). Only touched on the GPU thread; reset in TickFrame.
    s64 native_wait_budget_us{8000};
    s64 native_wait_used_us{}; ///< Budget spent since the last 10 s log line.
    std::deque<std::pair<u64, std::unique_ptr<GraphicsPipeline>>> evicted_pipelines; ///< (tick, pipeline)
    std::unordered_set<u64> used_and_evicted; ///< Key hashes of pipelines used this session, evicted since
    std::unordered_set<u64> evicted_hashes;   ///< Key hashes of evicted pipelines not created again
    VideoCommon::EvictedPointerSlots evicted_pointer_slots;
    /// The SPIR-V and stage infos of evicted pipelines, which build them again when used again
    VideoCommon::BoundedStore<GraphicsPipelineCacheKey, KeptGraphicsStages> kept_stages{0};
    u64 rebuilt_from_kept{};  ///< Since the last eviction
    u64 translated_again{};   ///< Evicted pipelines translated again since the last eviction

    ::Common::unordered_map<ComputePipelineLookupKey, ComputePipelineCacheEntry> compute_cache;
    /// Replaced compute pipelines, destroyed once the GPU and their queued build are done with
    /// them (tick, pipeline)
    std::deque<std::pair<u64, std::unique_ptr<ComputePipeline>>> retired_compute_pipelines;
    ::Common::unordered_map<GraphicsPipelineCacheKey, std::unique_ptr<GraphicsPipeline>> graphics_cache;

    ShaderPools main_pools;
    std::mutex spare_pools_mutex;
    std::vector<std::shared_ptr<ShaderPools>> spare_pools;

    Shader::Profile profile;
    Shader::HostTranslateInfo host_info;

    std::filesystem::path pipeline_cache_filename;

    /// Key hashes of the graphics pipelines in the disk cache. Only those a recent session used
    /// (used_pipelines) are built at boot; the rest are built when first needed, and not stored
    /// again. Each built pipeline holds driver memory (title 1: 6.5k cached, a quarter used).
    std::unordered_set<u64> disk_pipelines;
    /// Key hashes of disk records the background prebuild found lacking a value the translator
    /// reads: the pipeline built when first needed is recorded again and supersedes the record.
    std::unordered_set<u64> incomplete_prebuilds;
    std::mutex incomplete_prebuilds_mutex;
    std::unordered_map<u64, u8> used_pipelines; ///< Key hash -> sessions since it was last used
    std::unordered_set<const GraphicsPipeline*> used_this_session;
    std::chrono::steady_clock::time_point used_pipelines_saved{};
    void SaveUsedPipelines();

    /// The cache pipeline_cache_filename names, and this session's Used record
    std::unique_ptr<VideoCommon::ShaderCacheV2::Cache> cache_v2;
    /// Its driver layer, where the device has VK_KHR_pipeline_binary
    std::unique_ptr<PipelineBinaries> pipeline_binaries;
    u64 used_session_key{};
    u64 used_session_time{};

    std::filesystem::path vulkan_pipeline_cache_filename;
    vk::PipelineCache vulkan_pipeline_cache;
    size_t pipelines_since_flush{};
    std::chrono::steady_clock::time_point last_flush{};
    std::atomic<size_t> last_cache_size{};
    std::atomic_bool flush_in_flight{};

    /// Requested first when the cache is destroyed, to stop a rewrite of the disk cache: Android
    /// and lichii_cmd load with a stop token that never stops
    std::stop_source serialization_stop;
    Common::ThreadWorker serialization_thread;
    DynamicFeatures dynamic_features;
    /// nx2 shaderwarm: optimized links of library pipelines (background); after graphics_cache:
    /// stops first.
    std::unique_ptr<Common::ThreadWorker> gpl_lto_workers;
};

} // namespace Vulkan
