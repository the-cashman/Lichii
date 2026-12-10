// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include <boost/container/small_vector.hpp>

#include "common/thread_worker.h"
#include "shader_recompiler/shader_info.h"
#include "video_core/buffer_cache/command_arena.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/evicted_pointer_slots.h"
#include "video_core/renderer_vulkan/fixed_pipeline_state.h"
#include "video_core/renderer_vulkan/pipeline_build.h"
#include "video_core/renderer_vulkan/pipeline_helper.h"
#include "video_core/renderer_vulkan/vk_buffer_cache.h"
#include "video_core/renderer_vulkan/vk_descriptor_buffer.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_gpl.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace VideoCore {
class ShaderNotify;
}

namespace VideoCommon::Nx2FastDraw {
struct Delta;
}

namespace Vulkan {

struct GraphicsPipelineCacheKey {
    std::array<u64, 6> unique_hashes;
    FixedPipelineState state;

    size_t Hash() const noexcept;

    bool operator==(const GraphicsPipelineCacheKey& rhs) const noexcept;

    bool operator!=(const GraphicsPipelineCacheKey& rhs) const noexcept {
        return !operator==(rhs);
    }

    size_t Size() const noexcept {
        return sizeof(unique_hashes) + state.Size();
    }
};
static_assert(std::has_unique_object_representations_v<GraphicsPipelineCacheKey>);
static_assert(std::is_trivially_copyable_v<GraphicsPipelineCacheKey>);
static_assert(std::is_trivially_constructible_v<GraphicsPipelineCacheKey>);

} // namespace Vulkan

namespace std {
template <>
struct hash<Vulkan::GraphicsPipelineCacheKey> {
    size_t operator()(const Vulkan::GraphicsPipelineCacheKey& k) const noexcept {
        return k.Hash();
    }
};
} // namespace std

namespace Vulkan {

class Device;
class PipelineBinaries;
class PipelineStatistics;
class RenderPassCache;
class RescalingPushConstant;
class RenderAreaPushConstant;
class Scheduler;
struct SeparateArraySet;

/// EDEN_NX2_DRAW_REUSE_PROBE=1: how many draws repeat the previous frame's slowly changing state,
/// and what preparing them costs (RasterizerVulkan::NoteDrawReuse).
inline bool DrawReuseProbeEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_DRAW_REUSE_PROBE");
        return value != nullptr && value[0] == '1';
    }();
    return enabled;
}

/// A native VS+PS pipeline linked from graphics pipeline libraries (vk_gpl.h): the stages'
/// library SPIR-V (vertex set 0, fragment set 1) and where the libraries come from.
struct GplParams {
    GplLibraryCache* libraries{};
    Common::ThreadWorker* lto_worker{}; ///< optimized link in the background; null: none
    std::span<const u32> vertex_spirv;
    std::span<const u32> fragment_spirv;
};

/// Mesh emulation on a device without VK_EXT_mesh_shader: the mesh program (stage 0) is built as
/// a compute shader that writes its output to a storage buffer, and this vertex shader draws it
/// (see Shader::Backend::SPIRV::EmitMeshEmulationVertex).
struct MeshEmulationSetup {
    std::vector<u32> vertex_spirv;
    u32 output_binding{};
    u32 block_words{};          ///< output words per mesh workgroup
    u32 max_primitives{};       ///< primitives per mesh workgroup
    u32 primitive_vertices{3};  ///< vertices per primitive: 1 points, 2 lines, 3 triangles
    /// Generic location carrying the mesh program's PrimitiveId to the pixel program, ~0 if none
    u32 primitive_id_location{~0U};
    bool primitive_id_base{};
    // With a task program (stage 0, the mesh program at mesh_stage): its payload buffer and the
    // distribution pass's offsets and arguments (Shader::RuntimeInfo), and that pass's shader.
    bool has_task{};
    u32 mesh_stage{};
    u32 payload_stride{};
    u32 payload_binding{};
    u32 offsets_binding{};
    u32 args_binding{};
    std::vector<u32> distribution_spirv;
    // Output layout, for the readback diagnostics.
    u32 max_vertices{};
    u32 vertex_lines{};
    std::array<u32, 4> position_lines{~0U, ~0U, ~0U, ~0U}; ///< line of PositionX..W
};

/// What an evicted graphics pipeline needs to be built again without translating its shaders
struct KeptGraphicsStages {
    static constexpr size_t NUM_STAGES = Tegra::Engines::Maxwell3D::Regs::MaxShaderStage;

    std::array<std::vector<u8>, NUM_STAGES> spirv; ///< zstd, empty for absent stages
    std::array<std::unique_ptr<Shader::Info>, NUM_STAGES> infos;
    std::optional<MeshEmulationSetup> mesh_emulation;
    VideoCommon::EvictedPointerSlots::Slots mapped_pointers;

    /// Memory it holds, roughly
    [[nodiscard]] u64 Bytes() const noexcept;
};

class GraphicsPipeline {
    static constexpr size_t NUM_STAGES = Tegra::Engines::Maxwell3D::Regs::MaxShaderStage;

public:
    explicit GraphicsPipeline(
        Scheduler& scheduler, BufferCache& buffer_cache, TextureCache& texture_cache,
        vk::PipelineCache& pipeline_cache, PipelineBinaries* binaries,
        VideoCore::ShaderNotify* shader_notify,
        const Device& device, DescriptorPool& descriptor_pool,
        GuestDescriptorQueue& guest_descriptor_queue,
        DescriptorBufferRing& descriptor_buffer_ring, const PipelineBuildQueue& build_queue,
        Common::ThreadWorker* fragment_workers,
        PipelineStatistics* pipeline_statistics, RenderPassCache& render_pass_cache,
        const GraphicsPipelineCacheKey& key, std::array<std::vector<u32>, NUM_STAGES> stages,
        const std::array<const Shader::Info*, NUM_STAGES>& infos,
        std::function<std::array<std::vector<u32>, NUM_STAGES>()> emit_stages = {},
        const GplParams* gpl = nullptr,
        std::optional<MeshEmulationSetup> mesh_emulation = std::nullopt);
    ~GraphicsPipeline();

    static std::chrono::nanoseconds TakeHoldTime() noexcept;
    /// Draws resolved from the texture memo and in full since the last call.
    static std::pair<u64, u64> TakeTextureMemoCounts() noexcept;

    [[nodiscard]] bool IsLibraryPipeline() const noexcept {
        return is_gpl;
    }

    bool HasDynamicVertexInput() const noexcept { return key.state.dynamic_vertex_input; }
    /// EDEN_NX2_VERTEX_BIND_CHECK: has the arena check the vertex buffers this draw reads.
    void CheckVertexReads() const;
    u64 DynamicAttributeTypes() const noexcept { return key.state.attribute_types; }
    const std::array<u64, 6>& ShaderHashes() const noexcept {
        return key.unique_hashes;
    }
    const GraphicsPipelineCacheKey& Key() const noexcept {
        return key;
    }
    /// Each stage's SPIR-V (zstd), kept once the pipeline is built; empty for absent stages.
    const std::array<std::vector<u8>, NUM_STAGES>& KeptSpirv() const noexcept {
        return kept_spirv;
    }

    struct SampledImage {
        u32 stage;
        u32 tic;
        VideoCommon::ImageViewId id;
        VideoCommon::SamplerId sampler;
    };

    /// The sampled textures of the last configured draw, kept while a sampled frame dump or the
    /// draw reuse probe runs.
    std::span<const SampledImage> SampledImages() const noexcept {
        return sampled_images;
    }

    bool SupportsAlphaToCoverage() const noexcept {
        return fragment_has_color0_output;
    }

    bool SupportsAlphaToOne() const noexcept {
        return fragment_has_color0_output;
    }

    /// The vertex shader is the last pre-rasterization stage and puts every vertex on the far
    /// plane, and depth bias enable is a dynamic state. Without a dynamic depth clamp enable the
    /// pipeline clamps depth.
    bool OnFarPlane() const noexcept {
        return on_far_plane;
    }

    /// Color components of a render target the fragment shader writes, as VkColorComponentFlags
    VkColorComponentFlags ColorOutputMask(size_t render_target) const noexcept {
        return (color_output_mask >> (render_target * 4)) & 0xF;
    }

    /// Color components the fragment shader writes, 4 bits per render target
    u32 ColorOutputMask() const noexcept {
        return color_output_mask;
    }

    bool UsesExtendedDynamicState() const noexcept {
        return key.state.extended_dynamic_state != 0;
    }

    /// Switch 2 task/mesh pipeline: drawn with vkCmdDrawMeshTasksEXT.
    [[nodiscard]] bool IsMeshPipeline() const noexcept {
        return stage_infos[0].is_task || stage_infos[0].is_mesh;
    }

    /// Mesh pipeline drawn through the compute emulation (MeshEmulationSetup).
    [[nodiscard]] bool IsEmulatedMesh() const noexcept {
        return mesh_emulation.has_value();
    }

    /// Output bytes the emulation needs for one mesh workgroup.
    [[nodiscard]] u64 MeshEmulationBlockBytes() const noexcept {
        return mesh_emulation ? u64{mesh_emulation->block_words} * 4 : 0;
    }

    /// Vertices of the emulation's point, line or triangle list for one mesh workgroup.
    [[nodiscard]] u32 MeshEmulationVerticesPerGroup() const noexcept {
        return mesh_emulation ? mesh_emulation->max_primitives * mesh_emulation->primitive_vertices
                              : 0;
    }

    /// The emulation's setup (output layout), or null.
    [[nodiscard]] const MeshEmulationSetup* MeshEmulation() const noexcept {
        return mesh_emulation ? &*mesh_emulation : nullptr;
    }

    struct MeshEmulationChunk {
        VkDescriptorBufferInfo output{};
        std::array<VkDescriptorBufferInfo, 4> task_buffers{};
        u32 first_group{};
        u32 groups{};
    };

    using MeshEmulationChunks = boost::container::small_vector<MeshEmulationChunk, 1>;

    void SetMeshEmulationChunks(MeshEmulationChunks chunks) {
        mesh_chunks = std::move(chunks);
    }

    void RecordMeshEmulationDraw();

    [[nodiscard]] bool MeshEmulationHasTask() const noexcept {
        return mesh_emulation && mesh_emulation->has_task;
    }

    [[nodiscard]] u32 MeshEmulationPayloadStride() const noexcept {
        return mesh_emulation ? mesh_emulation->payload_stride : 0;
    }
    GraphicsPipeline& operator=(GraphicsPipeline&&) noexcept = delete;
    GraphicsPipeline(GraphicsPipeline&&) noexcept = delete;

    GraphicsPipeline& operator=(const GraphicsPipeline&) = delete;
    GraphicsPipeline(const GraphicsPipeline&) = delete;

    void AddTransition(GraphicsPipeline* transition);

    struct PreparedBinding {
        std::array<u32, Shader::Backend::SPIRV::NUM_TEXTURE_AND_IMAGE_SCALING_WORDS> rescaling{};
        RenderAreaPushConstant render_area{};
        std::shared_ptr<const std::vector<DescriptorUpdateEntry>> descriptors{};
        VkDeviceSize descriptor_buffer_offset{};
        u32 descriptor_buffer_chunk{};
        std::optional<f32> down_factor{};
        bool is_rescaling{};
        std::optional<bool> bind_pipeline{};
        std::shared_ptr<SeparateArraySet> separate_set; ///< Set 1: the large texture arrays
    };

    void RecordPreparedBinding(const PreparedBinding& binding);

private:
    /// Sets current_separate_set to set 1 holding `refs` (none without set 1). False when no set
    /// could be made: the draw is skipped.
    bool BindSeparateSet(const SeparateArrayRefs& refs);

public:

    /// EDEN_NX2_RENDER_UNLEND: the back's half of an unlent draw, by value.
    struct BackHalf {
        /// Not value-initialized: the small vectors' inline storage stays untouched.
        BackHalf() {}

        // Hot scalar header fields grouped up front so they share the initial cache lines.
        u64 stamp{};
        size_t channel_id{};
        /// When non-zero, enabled vertex buffer slots to rebind on a new command buffer epoch.
        u32 ensure_vertex_mask{};
        bool handles_deferred{};
        std::array<u16, NUM_STAGES> stage_entries{};
        /// Texture and image handles as read from memory, in descriptor order.
        boost::container::small_vector<u32, 4> handles;
        /// Buffer descriptor entries, stage by stage.
        boost::container::small_vector<DescriptorUpdateEntry, 24> entries;
        /// Clean small uniform binds deferred from GPUBack to GPURender (zero payload copy).
        boost::container::small_vector<VideoCommon::DeferredStreamUniform, 16> stream_uniforms;
        /// Snapshotted slices of hot stream-written handle cbufs & small UBOs in the SPSC ring.
        struct InlineCbufSlice {
            GPUVAddr gpu_begin;
            u32 size;
            u32 ring_offset;
        };
        std::array<InlineCbufSlice, 6> inline_cbuf_slices;
        u64 inline_ring_end{};
        u8 inline_cbuf_count{};
        /// The buffer commands, played on GPURender as the draw's stamp.
        VideoCommon::CommandArena commands;
    };
    /// Per stage, the constant buffers the back reads handles and storage buffer descriptors
    /// Constant buffer slots per stage that ConfigureBack reads storage descriptors or handles
    /// from, and the exact byte span [first, second) read in each slot (~0U = whole buffer).
    [[nodiscard]] const std::array<u32, NUM_STAGES>& HandleConstBuffers() const noexcept {
        return handle_cbufs;
    }
    [[nodiscard]] std::pair<u32, u32> HandleConstBufferRange(size_t stage,
                                                             u32 slot) const noexcept {
        return handle_cbuf_ranges[stage][slot];
    }
    /// Whether the pipeline's draws can go unlent: built, no texture or image buffers. Task and
    /// mesh pipelines need EDEN_NX2_RENDER_UNLEND_MESH and native mesh shaders (the rasterizer).
    [[nodiscard]] bool CanUnlend() const noexcept {
        if (can_unlend_fast.load(std::memory_order_relaxed)) [[likely]] {
            return true;
        }
        if (!unlend_texel_buffers && IsBuilt() && !Failed()) {
            can_unlend_fast.store(true, std::memory_order_relaxed);
            return true;
        }
        return false;
    }
    [[nodiscard]] bool HasUnlendImages() const noexcept {
        return unlend_images;
    }
    /// The back: the buffer bindings and the handle values, from the engine set by SetEngine.
    void ConfigureBack(bool is_indexed, BackHalf& half, GuestDescriptorQueue& capture,
                       const VideoCommon::Nx2FastDraw::Delta* delta = nullptr);
    /// GPURender: the images, the descriptors and the binding, from `view`.
    bool ConfigureRender(BackHalf& half, Tegra::Engines::Maxwell3D& view);

    bool Configure(bool is_indexed, std::optional<PreparedBinding>* deferred = nullptr) {
        return configure_func(this, is_indexed, deferred);
    }

    [[nodiscard]] static u64 QuickKeyHash(const GraphicsPipelineCacheKey& k) noexcept {
        u64 s0{};
        u64 cf{};
        std::memcpy(&s0, &k.state, sizeof(s0));
        std::memcpy(&cf, k.state.color_formats.data(), sizeof(cf));
        u64 h = k.unique_hashes[1] ^ (k.unique_hashes[5] * 0x9e3779b97f4a7c15ULL);
        h ^= (k.unique_hashes[0] ^ k.unique_hashes[2] ^ k.unique_hashes[3] ^ k.unique_hashes[4]) *
             0xbf58476d1ce4e5b9ULL;
        h ^= (s0 ^ (cf * 0x517cc1b727220a95ULL) ^ k.state.raw2) * 0x94d049bb133111ebULL;
        return h;
    }

    [[nodiscard]] GraphicsPipeline* Next(const GraphicsPipelineCacheKey& current_key) noexcept {
        if (key == current_key) {
            return this;
        }
        const u64 h = QuickKeyHash(current_key);
        const size_t n = transition_hashes.size();
        for (size_t i = 0; i < n; ++i) {
            if (transition_hashes[i] == h && transition_keys[i] == current_key) {
                GraphicsPipeline* const found = transitions[i];
                if (i != 0) {
                    std::swap(transition_hashes[0], transition_hashes[i]);
                    std::swap(transition_keys[0], transition_keys[i]);
                    std::swap(transitions[0], transitions[i]);
                }
                return found;
            }
        }
        return nullptr;
    }

    /// The frame the pipeline cache last handed this pipeline out (evicts long unused ones).
    void MarkUsed(u64 frame) noexcept {
        last_use_frame = frame;
        used = true;
    }

    [[nodiscard]] u64 LastUse() const noexcept {
        return last_use_frame;
    }

    /// Whether the cache has handed this pipeline out at all (frame 0 included), as opposed to a
    /// pipeline prebuilt from the disk cache that no draw has used yet.
    [[nodiscard]] bool WasUsed() const noexcept {
        return used;
    }

    /// The constant buffer slots each program binds as storage buffer pointers
    [[nodiscard]] const VideoCommon::EvictedPointerSlots::Slots& MappedPointers() const noexcept {
        return mapped_pointers;
    }

    void SetMappedPointers(VideoCommon::EvictedPointerSlots::Slots slots) noexcept {
        mapped_pointers = std::move(slots);
    }

    /// Moves out the SPIR-V kept after the build, with the stage infos: for a built pipeline being
    /// evicted
    [[nodiscard]] KeptGraphicsStages TakeKeptStages();

    /// Forgets the transitions, which may point to pipelines the cache evicted.
    void ClearTransitions() noexcept {
        transition_hashes.clear();
        transition_keys.clear();
        transitions.clear();
    }

    [[nodiscard]] bool WritesStorage() const noexcept {
        return writes_storage;
    }

    /// Writes storage images or image buffers (their images are marked modified when resolved).
    [[nodiscard]] bool WritesImages() const noexcept {
        return writes_images;
    }

    [[nodiscard]] bool IsBuilt() const noexcept {
        if (built_cached) {
            return true;
        }
        if (build->IsBuilt()) {
            built_cached = true;
            return true;
        }
        return false;
    }

    /// Builds it on this thread, for a pipeline made with PipelineBuildQueue::owner_builds
    void Build() {
        build->Build();
    }

    /// Waits up to `timeout` for the build; true when built.
    [[nodiscard]] bool WaitBuilt(std::chrono::microseconds timeout) const {
        return build->WaitFor(timeout);
    }

    [[nodiscard]] bool Failed() const noexcept {
        return build->Failed();
    }

    /// Fast draw (nx2_fast_draw.h): whether draws can keep the image views and samplers the last
    /// captured Configure resolved. Handles computed at draw time are evaluated again for each
    /// delta draw (ComputedHandlesChanged).
    [[nodiscard]] bool TakesDeltaDraws() const noexcept {
        return delta_blocker == DeltaBlocker::None && delta_views_valid;
    }

    /// Whether a handle the last captured Configure computed at draw time (a handle program, which
    /// reads constant and storage buffers) evaluates to another value now: a delta draw would keep
    /// views and samplers resolved from the old one.
    [[nodiscard]] bool ComputedHandlesChanged() const;

    /// Why TakesDeltaDraws is false (diagnostics).
    enum class DeltaBlocker : u8 {
        None,
        WritesImages,
        Mesh,
        NotConfigured,
        Count,
    };
    [[nodiscard]] DeltaBlocker DeltaDrawBlocker() const noexcept {
        return delta_blocker != DeltaBlocker::None ? delta_blocker
               : delta_views_valid                 ? DeltaBlocker::None
                                                   : DeltaBlocker::NotConfigured;
    }

    /// Constant buffer slots per stage the pipeline reads texture and image handles from.
    [[nodiscard]] const std::array<u32, NUM_STAGES>& HandleConstantBuffers() const noexcept {
        return handle_constant_buffers;
    }

    /// The bytes [first, second) of a HandleConstantBuffers slot that handles are read from.
    [[nodiscard]] std::pair<u32, u32> HandleRange(size_t stage, u32 slot) const noexcept {
        return handle_ranges[stage][slot];
    }

    /// The same bytes word by word: sorted, disjoint ranges within HandleRange.
    [[nodiscard]] std::span<const std::pair<u32, u32>> HandleWords(size_t stage,
                                                                   u32 slot) const noexcept {
        const auto [first, count] = handle_word_index[stage][slot];
        return std::span{handle_words}.subspan(first, count);
    }

    /// Resolves and binds every buffer as Configure does (storage buffer addresses are read from
    /// the constant buffers again) and records the draw's descriptors with the image views,
    /// samplers and texture buffers the last captured Configure resolved. False when the draw
    /// can't be recorded, as for Configure.
    bool ConfigureDelta(bool is_indexed, std::optional<PreparedBinding>* deferred = nullptr);

    /// The next Configure keeps the views and samplers it resolves for delta draws. With
    /// `verify`, it first compares them with the ones kept before; DeltaMismatch reports it.
    void CaptureNextDelta(bool verify) noexcept {
        capture_delta = true;
        verify_delta = verify;
    }
    [[nodiscard]] bool DeltaMismatch() const noexcept {
        return delta_mismatch;
    }

    /// Whether an image the kept views sample has an upload pending or a newer alias to copy in:
    /// ConfigureDelta prepares none, Configure does.
    [[nodiscard]] bool DeltaImagesChange() const noexcept;

    template <typename Spec>
    static auto MakeConfigureSpecFunc() {
        return [](GraphicsPipeline* pl, bool is_indexed, std::optional<PreparedBinding>* deferred) {
            return pl->ConfigureImpl<Spec>(is_indexed, deferred);
        };
    }

    void SetEngine(Tegra::Engines::Maxwell3D* maxwell3d_, Tegra::MemoryManager* gpu_memory_) {
        maxwell3d = maxwell3d_;
        gpu_memory = gpu_memory_;
    }

private:
    template <typename Spec>
    bool ConfigureImpl(bool is_indexed, std::optional<PreparedBinding>* deferred);

    void KeepImageDescriptors(size_t stage, size_t first_entry);

    bool CheckColorFeedbackLoop(std::span<const VideoCommon::ImageViewInOut> views,
                                const std::array<bool, NUM_STAGES>& stages, size_t fragment_entry,
                                bool views_retired,
                                std::span<const std::vector<VideoCommon::ImageViewInOut>* const>
                                    fragment_arrays = {});

    /// `mesh_reads_target`: the draw samples one of its own render targets, so its emulated mesh
    /// dispatch must stay in its place (only asked where HoistsMeshDispatches).
    bool ConfigureDraw(const RescalingPushConstant& rescaling,
                       const RenderAreaPushConstant& render_area,
                       std::optional<PreparedBinding>* deferred, bool mesh_reads_target);

    /// Whether this pipeline's emulated mesh dispatches may run before the render pass they feed
    /// (Scheduler::OpenHoistSlot). On MoltenVK, whose GPUs are tile based and pay for every
    /// reopened pass (Apple M6: 35.2 to 36.0 fps in Ocarina of Time); a desktop GPU reopens a pass
    /// for free and gains nothing (RADV), so the dispatches stay in place there.
    [[nodiscard]] bool HoistsMeshDispatches() const noexcept {
        return mesh_emulation.has_value() && device.IsMoltenVK();
    }

    void RecordBinding(const PreparedBinding& binding, const DescriptorUpdateEntry* descriptor_data);

    void MakePipeline(VkRenderPass render_pass, Common::ThreadWorker* fragment_workers);

    // ---- nx2 shaderwarm (vk_gpl_pipeline.cpp) ----
    void Nx2InitLibraryPipeline(const GplParams& gpl, DescriptorPool& descriptor_pool);
    void Nx2BindLibraryDescriptors(vk::CommandBuffer cmdbuf, const void* descriptor_data);
    /// Library pipeline: gets the four libraries and fast-links them; queues the optimized link.
    void MakeGplPipeline();

    void SetupGplDescriptors(DescriptorPool& descriptor_pool);

    void Validate();

    const GraphicsPipelineCacheKey key;
    Tegra::Engines::Maxwell3D* maxwell3d;
    Tegra::MemoryManager* gpu_memory;
    const Device& device;
    TextureCache& texture_cache;
    BufferCache& buffer_cache;
    vk::PipelineCache& pipeline_cache;
    PipelineBinaries* const binaries; ///< Shader cache v2's driver layer, else null
    Scheduler& scheduler;
    GuestDescriptorQueue& guest_descriptor_queue;
    DescriptorBufferRing& descriptor_buffer_ring;

    bool (*configure_func)(GraphicsPipeline*, bool, std::optional<PreparedBinding>*){};
    std::array<bool, NUM_STAGES> stages_present{};
    mutable std::atomic<bool> can_unlend_fast{false};
    bool unlend_texel_buffers{};
    bool unlend_images{};

    std::vector<u64> transition_hashes;
    std::vector<GraphicsPipelineCacheKey> transition_keys;
    std::vector<GraphicsPipeline*> transitions;
    VideoCommon::EvictedPointerSlots::Slots mapped_pointers;
    u64 last_use_frame{};
    bool used{};

    std::array<std::vector<u32>, NUM_STAGES> spirv; ///< Until the build makes its modules
    std::array<vk::ShaderModule, NUM_STAGES> spv_modules;
    std::array<std::vector<u8>, NUM_STAGES> kept_spirv; ///< zstd, after the build

    std::array<Shader::Info, NUM_STAGES> stage_infos;
    std::array<u32, NUM_STAGES> handle_cbufs{};
    std::array<std::array<std::pair<u32, u32>, Tegra::Engines::Maxwell3D::Regs::MaxConstBuffers>,
               NUM_STAGES>
        handle_cbuf_ranges{};
    /// Subset of handle_cbufs / SSBOs read specifically by texture & image descriptor handle eval.
    std::array<u32, NUM_STAGES> handle_only_cbufs{};
    std::array<std::array<std::pair<u32, u32>, Tegra::Engines::Maxwell3D::Regs::MaxConstBuffers>,
               NUM_STAGES>
        handle_only_cbuf_ranges{};
    std::array<u64, NUM_STAGES> handle_only_ssbos{};
    std::array<u32, NUM_STAGES> ssbo_only_cbufs{};
    std::array<std::array<std::pair<u32, u32>, Tegra::Engines::Maxwell3D::Regs::MaxConstBuffers>,
               NUM_STAGES>
        ssbo_only_cbuf_ranges{};
    bool has_any_ssbo{};
    bool ssbo_has_indirect{};
    bool handle_has_indirect_ssbo_ptr{};
    bool back_has_indirect_reads{};
    u8 stages_present_mask{};
    u8 ssbo_stages_mask{};
    u8 handle_cbuf_stages_mask{};
    u8 handle_ssbo_stages_mask{};
    /// Per-pipeline ConfigureBack cache: reuses resolved texture/image handles (and skips SSBO
    /// re-binding/updating when this pipeline ran immediately before) while all watched cbuf
    /// byte spans and dirty serials are unchanged.
    struct BackCacheCbuf {
        u8 stage{};
        u8 slot{};
        bool single_page{};
        GPUVAddr gpu_addr{};
        DAddr dev_addr{};
        u32 size{};
        u32 watch_size{};
    };
    struct SsboBackCache {
        const Tegra::Engines::Maxwell3D* engine{};
        const Tegra::MemoryManager* memory{};
        size_t channel_id{};
        u64 host_serial{};
        u64 map_serial{};
        u64 deletions{};
        u64 ext_cpu_serial{};
        u64 tracked_write_serial{};
        u64 gpu_serial{};
        u64 sync_serial{};
        u64 draw_generation{};
        u64 cb_write_serial{};
        boost::container::small_vector<BackCacheCbuf, 4> cbufs;
        bool valid{};
    };
    SsboBackCache ssbo_back_cache{};
    struct BackCache {
        const Tegra::Engines::Maxwell3D* engine{};
        const Tegra::MemoryManager* memory{};
        size_t channel_id{};
        u64 host_serial{};
        u64 map_serial{};
        u64 deletions{};
        u64 ext_cpu_serial{};
        u64 tracked_write_serial{};
        u64 gpu_serial{};
        u64 sync_serial{};
        u64 draw_generation{};
        u64 cb_write_serial{};
        boost::container::small_vector<BackCacheCbuf, 8> cbufs;
        boost::container::small_vector<u32, 24> handles;
        bool valid{};
    };
    BackCache back_cache{};
    std::array<u32, 5> enabled_uniform_buffer_masks{};
    VideoCommon::UniformBufferSizes uniform_buffer_sizes{};
    u32 num_descriptor_entries{};
    u32 num_buffer_entries{};
    /// Set 1 (Shader::IsSeparateTextureArray): its layout and bindings, which stages keep their
    /// large texture arrays there, and the set the draw being configured binds (and the one the
    /// delta draws keep).
    VkDescriptorSetLayout separate_set_layout{};
    DescriptorPool* separate_pool{};
    std::vector<DescriptorLayoutBuilder::SeparateArray> separate_arrays;
    std::array<bool, NUM_STAGES> stage_separates{};
    std::shared_ptr<SeparateArraySet> current_separate_set;
    std::weak_ptr<SeparateArraySet> delta_separate_set;
    size_t num_image_elements{};
    std::vector<SampledImage> sampled_images;
    u32 num_textures{};
    bool fragment_has_color0_output{};
    bool on_far_plane{};
    u32 color_output_mask{};
    /// Generic attributes the vertex stage loads, and with static vertex input the vertex
    /// buffers they read.
    u32 vertex_generic_loads{};
    u32 static_vertex_reads{};
    bool writes_storage{};
    /// Every texture is sampled with a handle read from a constant buffer: ConfigureImpl can
    /// resolve them from texture_memo.
    bool texture_memo_eligible{};
    VideoCommon::SampledTextureMemo texture_memo;
    bool writes_images{};

    DeltaBlocker delta_blocker{};
    bool delta_views_valid{};
    bool capture_delta{};
    bool verify_delta{};
    bool delta_mismatch{};
    std::array<bool, NUM_STAGES> configured_stages{};
    std::array<u32, NUM_STAGES> handle_constant_buffers{};
    std::array<std::array<std::pair<u32, u32>, Tegra::Engines::Maxwell3D::Regs::MaxConstBuffers>,
               NUM_STAGES>
        handle_ranges{};
    std::vector<std::pair<u32, u32>> handle_words;
    std::array<std::array<std::pair<u16, u16>, Tegra::Engines::Maxwell3D::Regs::MaxConstBuffers>,
               NUM_STAGES>
        handle_word_index{};
    std::vector<VideoCommon::ImageViewInOut> delta_views;
    std::vector<VideoCommon::SamplerId> delta_samplers;
    /// A descriptor whose handles the captured Configure computed at draw time: the descriptor
    /// (stage, kind as ComputedHandleKind, index in its list) and its elements' values, count of
    /// them from delta_computed_values[first_value].
    struct ComputedHandle {
        u8 stage;
        u8 kind;
        u16 descriptor;
        u32 count;
        u32 first_value;
    };
    enum ComputedHandleKind : u8 { TextureBuffer, ImageBuffer, Texture, Image };
    std::vector<ComputedHandle> delta_computed_handles;
    std::vector<u32> delta_computed_values;
    /// Delta draws: the image descriptor entries (first entry and count per
    /// stage) and rescaling words pushed for delta_views, which delta draws push again while no
    /// image changed its scale (TextureCache::ScaleEpoch).
    std::vector<DescriptorUpdateEntry> kept_image_entries;
    std::array<std::pair<u32, u32>, NUM_STAGES> kept_image_ranges{};
    std::array<u32, Shader::Backend::SPIRV::NUM_TEXTURE_AND_IMAGE_SCALING_WORDS> kept_rescaling{};
    u64 kept_scale_epoch{};
    bool kept_images_valid{};

    /// 8-bucket x 2-way (16-slot) cache of resolved image/sampler descriptors for ConfigureRender.
    struct RenderImageCacheEntry {
        u64 hash{};
        boost::container::small_vector<u32, 32> handles;
        bool via_header_index{};
        u64 frame_tick{};
        u64 removal_serial{};
        u64 scale_epoch{};
        u64 sampling_serial{};
        const void* image_table{};
        u64 image_changes{};
        const void* sampler_table{};
        u64 sampler_changes{};
        const void* gpu_memory{};
        TextureCache::ImageSnapshot image_snapshot;
        TextureCache::SamplerSnapshot sampler_snapshot;
        boost::container::small_vector<VideoCommon::ImageViewInOut, 32> views;
        boost::container::small_vector<DescriptorUpdateEntry, 32> entries;
        std::array<std::pair<u16, u16>, NUM_STAGES> stage_ranges{};
        std::array<u32, Shader::Backend::SPIRV::NUM_TEXTURE_AND_IMAGE_SCALING_WORDS> rescaling{};
        u32 use_tick{};
        bool valid{};
    };
    struct RenderImageCache {
        static constexpr size_t Buckets = 8;
        static constexpr size_t Ways = 2;
        std::array<std::array<RenderImageCacheEntry, Ways>, Buckets> buckets{};
        u32 tick{};
        u16 misses{};
    };
    std::unique_ptr<RenderImageCache> render_image_cache;

    VkDescriptorSetLayout descriptor_set_layout{}; ///< Owned by the PipelineLayoutCache
    DescriptorAllocator descriptor_allocator;
    VkPipelineLayout pipeline_layout{}; ///< Owned by the PipelineLayoutCache
    vk::DescriptorUpdateTemplate descriptor_update_template;
    std::array<vk::Pipeline, 4> linked_libraries;
    vk::Pipeline pipeline;

    DescriptorBufferLayout descriptor_buffer_layout;
    std::vector<DescriptorUpdateEntry> last_descriptor_payload;
    VkDeviceSize last_descriptor_buffer_offset{};
    u32 last_descriptor_buffer_chunk{};
    u64 last_descriptor_buffer_generation{};

    const bool worker_only_build;
    bool uses_push_descriptor{false};
    bool uses_descriptor_buffer{false};

    // Mesh emulation (MeshEmulationSetup).
    std::optional<MeshEmulationSetup> mesh_emulation;
    vk::ShaderModule mesh_vertex_module;
    vk::Pipeline mesh_compute_pipeline;
    MeshEmulationChunks mesh_chunks;
    struct MeshEmulationDraw {
        VkDescriptorSet descriptor_set;
        VkDescriptorBufferInfo args;
        u32 vertices;
        u32 primitive_base;
    };
    using MeshEmulationDraws = boost::container::small_vector<MeshEmulationDraw, 1>;
    /// The draws a dispatch commits for its draw command where dispatches are not hoisted
    /// (ConfigureDraw).
    MeshEmulationDraws mesh_draws;
    /// Where they are hoisted, the cell ConfigureDraw made for this draw's dispatch, which
    /// RecordMeshEmulationDraw takes (recording thread only).
    std::shared_ptr<MeshEmulationDraws> pending_mesh_draws;
    vk::Pipeline task_compute_pipeline;
    vk::ShaderModule distribution_module;
    vk::DescriptorSetLayout distribution_set_layout;
    vk::PipelineLayout distribution_layout;
    vk::Pipeline distribution_pipeline;
    DescriptorAllocator distribution_allocator;
    /// Precomputed HandleIsStoragePointer per texture descriptor element (built once in ctor).
    boost::container::small_vector<u8, 32> texture_is_storage_ptr;
    std::array<u32, NUM_STAGES> stage_texture_ptr_base{};
    bool any_texture_is_storage_ptr{false};
    mutable bool built_cached{false};

    bool driver_cache_hit{false};

    // Library pipeline (is_gpl): per-stage descriptor sets 0 (vertex) and 1 (fragment), the
    // fast-linked pipeline in `pipeline` and the optimized one, when done, in lto_pipeline.
    struct LtoControl {
        std::mutex mutex;
        bool alive{true};
    };
    bool is_gpl{false};
    GplLibraryCache* gpl_libraries{};
    Common::ThreadWorker* gpl_lto_worker{};
    GplVertexInputState gpl_vi{};
    GplPreRasterState gpl_pr{};
    GplFragmentState gpl_fs{};
    GplFragmentOutputState gpl_fo{};
    vk::PipelineLayout gpl_pipeline_layout; ///< pipeline_layout of a library pipeline (owned)
    std::array<vk::DescriptorSetLayout, 2> gpl_set_layouts;
    std::array<vk::DescriptorUpdateTemplate, 2> gpl_templates;
    std::array<DescriptorAllocator, 2> gpl_allocators;
    std::atomic<VkPipeline> active_pipeline{VK_NULL_HANDLE};
    std::atomic_bool lto_pipeline_done{false};
    vk::Pipeline lto_pipeline;
    std::shared_ptr<LtoControl> lto_control;

    // Last: its destructor waits for the build, which uses the members above.
    std::optional<PipelineBuild> build;
};

} // namespace Vulkan
