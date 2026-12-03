// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <deque>
#include <limits>
#include <source_location>

#include <boost/container/small_vector.hpp>

#include "video_core/buffer_cache/buffer_cache_base.h"
#include "video_core/buffer_cache/memory_tracker_base.h"
#include "video_core/buffer_cache/texel_view_cache.h"
#include "video_core/buffer_cache/usage_tracker.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/renderer_vulkan/vk_compute_pass.h"
#include "video_core/renderer_vulkan/vk_master_semaphore.h"
#include "video_core/renderer_vulkan/vk_multi_range_buffer.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/surface.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class DescriptorPool;
class Scheduler;
struct HostVertexBinding;

class BufferCacheRuntime;

class Buffer : public VideoCommon::BufferBase {
public:
    explicit Buffer(BufferCacheRuntime&, VideoCommon::NullBufferParams null_params);
    explicit Buffer(BufferCacheRuntime& runtime, VAddr cpu_addr_, u64 size_bytes_,
                    bool sparse_compatible_);

    /// A texel buffer view a binding will use, with the stamp it refreshes where its binding is
    /// recorded, since a tick can complete in between.
    using TexelView = VideoCommon::TexelViewCache<vk::BufferView>::BoundView;

    [[nodiscard]] TexelView View(VkDeviceSize offset, VkDeviceSize size, VkFormat format);

    [[nodiscard]] VkBuffer Handle() const noexcept {
        return *buffer;
    }

    /// True for the buffer cache's null buffer slot, which unmapped bindings share.
    [[nodiscard]] bool IsNull() const noexcept {
        return is_null || !buffer;
    }

    [[nodiscard]] VkDeviceAddress DeviceAddress() const noexcept {
        return device_address;
    }

    [[nodiscard]] bool IsSparseCompatible() const noexcept {
        return sparse_compatible;
    }

    [[nodiscard]] vk::MemoryLocation Location() const noexcept {
        return buffer.Location();
    }

    [[nodiscard]] bool IsRegionUsed(u64 offset, u64 size) const noexcept {
        return tracker.IsUsed(offset, size);
    }

    void MarkUsage(u64 offset, u64 size) noexcept;

    void ResetUsageTracking() noexcept {
        tracker.Reset();
    }

    [[nodiscard]] u64 LastUsageTick() const noexcept {
        return last_usage_tick;
    }

    [[nodiscard]] std::span<const u8> Mapped() const noexcept {
        return buffer.IsHostCoherent() ? buffer.Mapped() : std::span<const u8>{};
    }

    operator VkBuffer() const noexcept {
        return *buffer;
    }

private:
    const Device* device{};
    BufferCacheRuntime* runtime{};
    Scheduler* scheduler{};
    vk::Buffer buffer;
    VideoCommon::TexelViewCache<vk::BufferView> views;
    VideoCommon::UsageTracker tracker;
    VkDeviceAddress device_address{};
    u64 last_usage_tick{};
    bool is_null{};
    bool sparse_compatible{};
};

class QuadArrayIndexBuffer;
class QuadStripIndexBuffer;

class BufferCacheRuntime {
    friend Buffer;

    using PrimitiveTopology = Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology;
    using IndexFormat = Tegra::Engines::Maxwell3D::Regs::IndexFormat;

public:
    explicit BufferCacheRuntime(const Device& device_, MemoryAllocator& memory_manager_,
                                Scheduler& scheduler_, StagingBufferPool& staging_pool_,
                                GuestDescriptorQueue& guest_descriptor_queue,
                                ComputePassDescriptorQueue& compute_pass_descriptor_queue,
                                DescriptorPool& descriptor_pool);

    void TickFrame(Common::SlotVector<Buffer>& slot_buffers) noexcept;

    /// Returns the mask of bindings whose repacked state changed.
    u32 SetVertexRepackLayout(const Tegra::Engines::Maxwell3D::Regs& regs, bool dynamic_input);

    bool IsVertexRepacked(u32 binding) const {
        return (vertex_repack_mask & (1U << binding)) != 0;
    }

    bool AnyVertexRepacked() const {
        return vertex_repack_mask != 0;
    }

    /// Retires a swept texel buffer view for delayed destruction.
    void RetireTexelView(vk::BufferView&& view) {
        retired_texel_views.Push(std::move(view));
    }
    /// Scheduler::CurrentTick, inline: the stream uniform reuse asks for it on every small
    /// uniform buffer bind.
    u64 CurrentTick() const noexcept {
        return master_semaphore.CurrentTick();
    }

    bool IsFree(u64 tick);

    void Wait(u64 tick);

    /// Waits for a submitted tick without flushing: safe on threads other than the GPU thread.
    void WaitSubmittedTick(u64 tick);

    void Finish();

    void FinishForHostRead();

    /// FinishForHostRead without the wait: submits, and returns the tick to wait for.
    u64 SubmitForHostRead();

    /// SubmitForHostRead without the submission: the copies go with the GPU thread's next one, as
    /// a fence's do (Scheduler::DeferFlush). Returns the tick they go in.
    u64 QueueForHostRead();

    /// Waits for a SubmitForHostRead or QueueForHostRead tick, on any thread.
    void WaitForHostRead(u64 tick);

    /// Whether the host GPU completed `tick`, asking it when the tick is submitted but not known
    /// to be done.
    [[nodiscard]] bool IsFreeNow(u64 tick);

    u64 GetDeviceLocalMemory() const;

    u64 GetDeviceMemoryUsage() const;

    bool CanReportMemoryUsage() const;

    /// Bytes each cached buffer allocates past its size.
    u64 GetBufferAllocationTail() const;

    u32 GetUniformBufferAlignment() const {
        return uniform_buffer_alignment;
    }

    u32 GetStorageBufferAlignment() const {
        return storage_buffer_alignment;
    }

    /// Largest range a storage buffer binding may have
    u64 GetMaxStorageBufferRange() const;

    [[nodiscard]] StagingBufferRef UploadStagingBuffer(size_t size);

    [[nodiscard]] StagingBufferRef DownloadStagingBuffer(size_t size, bool deferred = false);

    bool CanReorderUpload(Buffer& buffer, std::span<const VideoCommon::BufferCopy> copies);

    void FreeDeferredStagingBuffer(StagingBufferRef& ref);

    void PreCopyBarrier();

    void CopyBuffer(VkBuffer dst_buffer, VkBuffer src_buffer,
                    std::span<const VideoCommon::BufferCopy> copies, bool barrier,
                    bool can_reorder_upload = false,
                    std::source_location location = std::source_location::current());

    void PostCopyBarrier();

    void ClearBuffer(VkBuffer dest_buffer, u32 offset, size_t size, u32 value);

    void BindIndexBuffer(PrimitiveTopology topology, IndexFormat index_format, u32 num_indices,
                         u32 base_vertex, VkBuffer buffer, u32 offset, u32 size);

    void BindQuadIndexBuffer(PrimitiveTopology topology, u32 first, u32 count);

    bool WidensUint8IndicesOnHost() const {
        return device.IsMoltenVK() && !device.IsExtIndexTypeUint8Supported();
    }

    void BindHostUint8IndexBuffer(std::span<const u8> indices);

    void BindVertexBuffer(u32 index, VkBuffer buffer, u32 offset, u32 size, u32 stride);

    void BindVertexBuffers(VideoCommon::HostBindings<Buffer>& bindings);

    void BindTransformFeedbackBuffer(u32 index, VkBuffer buffer, u32 offset, u32 size);

    void BindTransformFeedbackBuffers(VideoCommon::HostBindings<Buffer>& bindings);

    /// This and the two members below are the hooks of VideoCommon::StreamUniformReusable
    /// (buffer_cache/uniform_stream_reuse.h).
    struct StreamUniformRef {
        VkBuffer buffer;
        VkDeviceAddress device_address; // base of `buffer`, 0 without buffer device address
        u32 offset;
    };

    std::span<u8> BindMappedUniformBuffer([[maybe_unused]] size_t stage,
                                          [[maybe_unused]] u32 binding_index,
                                          u32 size) {
        const StagingBufferRef ref = staging_pool.Request(size, MemoryUsage::Upload);
        last_stream_uniform = StreamUniformRef{
            .buffer = ref.buffer,
            .device_address = ref.device_address,
            .offset = static_cast<u32>(ref.offset),
        };
        RebindStreamUniform(last_stream_uniform, size);
        return ref.mapped_span;
    }

    /// The allocation of the latest BindMappedUniformBuffer call.
    [[nodiscard]] StreamUniformRef LastStreamUniformRef() const noexcept {
        return last_stream_uniform;
    }

    /// Adds `ref` to the descriptor payload exactly as BindMappedUniformBuffer did when it made
    /// the allocation (it is the very same call). The caller guarantees the allocation is still
    /// live: made on the scheduler tick that is current now, so the staging pool has not recycled
    /// it and the GPU has not even started on it.
    void RebindStreamUniform(const StreamUniformRef& ref, u32 size) {
        guest_descriptor_queue.AddBuffer(ref.buffer, ref.device_address, ref.offset, size);
    }

    /// EDEN_NX2_CHAIN_KEEP (VideoCommon::ChainKeepRuntime): the draw's descriptor payload so far.
    using DescriptorEntry = DescriptorUpdateEntry;
    [[nodiscard]] size_t DescriptorCount() const noexcept {
        return guest_descriptor_queue.UpdateCount();
    }
    [[nodiscard]] const DescriptorUpdateEntry* DescriptorData() const noexcept {
        return guest_descriptor_queue.UpdateData();
    }
    void AddDescriptorEntries(const DescriptorUpdateEntry* entries, size_t count) {
        guest_descriptor_queue.AddEntries(entries, count);
    }
    void RewindDescriptors(size_t count) {
        guest_descriptor_queue.Rewind(count);
    }

    [[nodiscard]] VkDeviceSize SparseAlignmentFor(bool sparse_compatible) const noexcept {
        if (!sparse_compatible || !multi_range_buffers.use_sparse) {
            return 0;
        }
        return multi_range_buffers.block_size;
    }

    [[nodiscard]] bool PrefersSparseSources() const noexcept {
        return multi_range_buffers.use_sparse;
    }

    void ResetMultiRange() noexcept {
        multi_range_sources.clear();
        multi_range_total = 0;
    }

    void PushMultiRangeSource(const Buffer& buffer, u32 offset, u32 size) {
        const vk::MemoryLocation location = buffer.Location();
        multi_range_sources.push_back(MultiRangeSource{
            .handle = buffer.Handle(),
            .memory = location.memory,
            .memory_offset = location.offset,
            .offset = offset,
            .size = size,
            .write_tick = buffer.getWriteTick(),
            .memory_type = location.memory_type,
        });
        multi_range_total += size;
    }

    bool BindMultiRangeStorageBuffer(u64 key, bool is_written);

    void InvalidateMultiRange(u64 key) {
        multi_range_buffers.Invalidate(key);
    }

    [[nodiscard]] bool RetireBufferIfSparseSource(Buffer& buffer);

    /// Call after GPU work finishes, before the live buffer cache destroys its sources.
    void ClearMultiRangeBuffers() {
        multi_range_buffers.Clear();
    }

    void BindUniformBuffer(const Buffer& buffer, u32 offset, u32 size) {
        BindBuffer(buffer, offset, size);
    }

    void BindStorageBuffer(const Buffer& buffer, u32 offset, u32 size,
                           [[maybe_unused]] bool is_written) {
        BindBuffer(buffer, offset, size);
    }

    void BindTextureBuffer(Buffer& buffer, u32 offset, u32 size,
                           VideoCore::Surface::PixelFormat format);

    bool ShouldLimitDynamicStorageBuffers() const {
        return limit_dynamic_storage_buffers;
    }

    u32 GetMaxDynamicStorageBuffers() const {
        return max_dynamic_storage_buffers;
    }

    // List draws (nx2_list_draw.h): the arguments of an array draw whose vertex count and first vertex
    // are two GPU-written words (Nx2ListDraw). The rasterizer asks for them before it prepares
    // the draw, the pipeline records their copy before it requests the render pass, and the draw
    // takes them.
    struct ListDrawArgs {
        VkBuffer buffer{};
        VkDeviceSize offset{};
        bool mesh{}; ///< A task/mesh draw command (group counts)
    };
    /// `keep_id`: the id the copy of the words is kept as (KeepListWords), 0 for none.
    void RequestListDrawArgs(u64 keep_id = 0) noexcept {
        list_draw_requested = true;
        list_draw_args = {};
        list_draw_keep_id = keep_id;
    }
    [[nodiscard]] bool ListDrawArgsRequested() const noexcept {
        return list_draw_requested;
    }
    /// Records the copy of the words at `offset` of `source`, outside the render pass, into a
    /// vertex draw command or (`mesh`) a task/mesh one.
    void RecordListDrawArgs(VkBuffer source, VkDeviceSize offset, bool mesh);
    /// List dispatches: the grid at `offset` of `source`, held to the compute limits, in a slot
    /// to dispatch from indirectly.
    ListDrawArgs RecordListGrid(VkBuffer source, VkDeviceSize offset);
    /// The arguments recorded since the request (no buffer if none were), ending the request.
    [[nodiscard]] ListDrawArgs TakeListDrawArgs() noexcept {
        list_draw_requested = false;
        list_draw_keep_id = 0;
        return std::exchange(list_draw_args, {});
    }

    // List draws and list dispatches: copies of list words kept for the front, which reads them
    // back when it needs their values after all (RasterizerInterface::Nx2ReadKeptListWords).
    /// Records, outside the render pass, a copy of `count` (up to 3) words at `offset` of
    /// `source` as `keep_id`.
    void KeepListWords(u64 keep_id, VkBuffer source, VkDeviceSize offset, u32 count);
    /// Keeps words the host read itself as `keep_id`.
    void KeepListWordsRead(u64 keep_id, std::span<const u32> words);
    /// The words kept as `keep_id`, waiting for the host GPU to copy them if it must. False if
    /// none are (a later copy took the slot).
    [[nodiscard]] bool ReadKeptListWords(u64 keep_id, std::span<u32> words);

private:
    void BindBuffer(const Buffer& buffer, u32 offset, u32 size) {
        const VkBuffer handle = buffer.Handle();
        if (handle == VK_NULL_HANDLE) {
            guest_descriptor_queue.AddBuffer(handle, 0, 0, VK_WHOLE_SIZE);
        } else {
            // A descriptor range of 0 is invalid; an unmapped binding covers the null buffer.
            const VkDeviceSize range = buffer.IsNull() && size == 0 ? NullBufferSize() : size;
            guest_descriptor_queue.AddBuffer(handle, buffer.DeviceAddress(), offset, range);
        }
    }

    void ReserveNullBuffer();
    vk::Buffer CreateNullBuffer();
    VkDeviceSize NullBufferSize() const;

    const Device& device;
    MemoryAllocator& memory_allocator;
    Scheduler& scheduler;
    const MasterSemaphore& master_semaphore; ///< The scheduler's, for CurrentTick
    StagingBufferPool& staging_pool;
    GuestDescriptorQueue& guest_descriptor_queue;

    std::shared_ptr<QuadArrayIndexBuffer> quad_array_index_buffer;
    std::shared_ptr<QuadStripIndexBuffer> quad_strip_index_buffer;

    vk::Buffer null_buffer;

    /// Slots of two draw commands each, a vertex one (count, 1 instance, first, instance 0) and a
    /// task/mesh one (count, 1, 1): the host GPU copies the list words over the count and the
    /// first vertex, the other words are written once.
    static constexpr u32 LIST_DRAW_SLOTS = 1024;
    static constexpr u32 LIST_DRAW_SLOT_BYTES = 32;
    /// Then grid slots (x, y, z) for list dispatches, then the clamp counters (3 words).
    static constexpr u32 LIST_GRID_SLOTS = 256;
    static constexpr u32 LIST_GRID_SLOT_BYTES = 16;
    static constexpr VkDeviceSize LIST_GRID_OFFSET = VkDeviceSize{LIST_DRAW_SLOTS} * LIST_DRAW_SLOT_BYTES;
    static constexpr VkDeviceSize LIST_COUNTER_OFFSET =
        LIST_GRID_OFFSET + VkDeviceSize{LIST_GRID_SLOTS} * LIST_GRID_SLOT_BYTES;
    static constexpr VkDeviceSize LIST_BUFFER_BYTES = LIST_COUNTER_OFFSET + 16;
    void EnsureListBuffer();
    void LogListClamps();
    vk::Buffer list_draw_buffer;
    u32 list_draw_cursor{};
    u32 list_grid_cursor{};
    std::unique_ptr<Nx2ListArgsPass> list_args_pass;
    DescriptorPool* list_descriptor_pool{};
    ComputePassDescriptorQueue* list_descriptor_queue{};
    std::array<u32, 3> list_clamps_seen{};
    u32 list_clamp_logs{};
    bool list_draw_requested{};
    ListDrawArgs list_draw_args{};
    u64 list_draw_keep_id{};

    /// Kept list words, by keep id: a host-readable slot of 16 bytes each.
    static constexpr u32 LIST_KEEP_SLOTS = 1024;
    static constexpr u32 LIST_KEEP_SLOT_BYTES = 16;
    struct ListKeep {
        u64 keep_id{};
        u64 tick{};   ///< The submission that copies them, if on_gpu
        bool on_gpu{};
        u32 count{};
        std::array<u32, 3> words{}; ///< If not on_gpu
    };
    void EnsureListKeepBuffer();
    vk::Buffer list_keep_buffer;
    std::array<ListKeep, LIST_KEEP_SLOTS> list_keeps{};

    std::unique_ptr<Uint8Pass> uint8_pass;
    std::unique_ptr<VertexRepackPass> vertex_repack_pass;
    u32 vertex_repack_mask{};
    bool static_vertex_repack{};
    QuadIndexedPass quad_index_pass;

    struct RetiredSparseSource {
        // Optional so a retirement slot can be allocated before the buffer moves
        // into it; Buffer has no default constructor.
        std::optional<Buffer> buffer;
        std::optional<u64> tick{};
    };
    std::deque<RetiredSparseSource> retired_sparse_sources;

    /// Swept texel buffer views keep their driver objects this many frame ticks before they are
    /// destroyed, so a view a draw still reads cannot be freed by a sweep that ran a tick early.
    static constexpr size_t TEXEL_VIEW_TICKS_TO_DESTROY = 8;
    VideoCommon::DelayedDestructionRing<vk::BufferView, TEXEL_VIEW_TICKS_TO_DESTROY>
        retired_texel_views;

    MultiRangeBufferCache multi_range_buffers;
    boost::container::small_vector<MultiRangeSource, 16> multi_range_sources;
    VkDeviceSize multi_range_total{};

    StreamUniformRef last_stream_uniform{};

    u32 uniform_buffer_alignment{1}; ///< Asked once per bound uniform buffer: kept here
    u32 storage_buffer_alignment{1};

    bool limit_dynamic_storage_buffers = false;
    u32 max_dynamic_storage_buffers = (std::numeric_limits<u32>::max)();

    /// The index buffer BindIndexBuffer recorded last, at scheduler recording epoch bound_index_epoch.
    VkBuffer bound_index_buffer = VK_NULL_HANDLE;
    VkDeviceSize bound_index_offset = 0;
    VkIndexType bound_index_type = VK_INDEX_TYPE_UINT32;
    u64 bound_index_epoch = 0;
    bool bound_index_valid = false;
};

struct BufferCacheParams {
    using Runtime = Vulkan::BufferCacheRuntime;
    using Buffer = Vulkan::Buffer;
    using Async_Buffer = Vulkan::StagingBufferRef;
    using MemoryTracker = VideoCommon::MemoryTrackerBase<Tegra::MaxwellDeviceMemoryManager>;

    static constexpr bool IS_OPENGL = false;
    static constexpr bool HAS_PERSISTENT_UNIFORM_BUFFER_BINDINGS = false;
    static constexpr bool HAS_FULL_INDEX_AND_PRIMITIVE_SUPPORT = false;
    static constexpr bool NEEDS_BIND_UNIFORM_INDEX = false;
    static constexpr bool NEEDS_BIND_STORAGE_INDEX = false;
    static constexpr bool USE_MEMORY_MAPS = true;
    static constexpr bool SEPARATE_IMAGE_BUFFER_BINDINGS = false;
    static constexpr bool USE_MEMORY_MAPS_FOR_UPLOADS = true;
};

using BufferCache = VideoCommon::BufferCache<BufferCacheParams>;

} // namespace Vulkan
