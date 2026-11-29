// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <source_location>
#include <vector>
#include <boost/container/small_vector.hpp>

#include "common/common_types.h"
#include "common/multi_level_page_table.h"
#include "common/range_map.h"
#include "common/scratch_buffer.h"
#include "common/sparse_large_vector.h"
#include "video_core/invalidation_accumulator.h"
#include "video_core/cache_types.h"
#include "video_core/gpu_trace/map_log.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/pte_kind.h"

namespace VideoCore {
class RasterizerInterface;
}

namespace Core {
class System;
} // namespace Core

namespace VideoCommon::GpuTrace {
struct StateAccess;
}

namespace Tegra {

class MemoryManager final : public std::enable_shared_from_this<MemoryManager> {
    friend struct ::VideoCommon::GpuTrace::StateAccess;

public:
    explicit MemoryManager(Core::System& system_, u64 address_space_bits_ = 40,
                           GPUVAddr split_address = 1ULL << 34, u64 big_page_bits_ = 16,
                           u64 page_bits_ = 12);
    explicit MemoryManager(Core::System& system_, MaxwellDeviceMemoryManager& memory_,
                           u64 address_space_bits_ = 40, GPUVAddr split_address = 1ULL << 34,
                           u64 big_page_bits_ = 16, u64 page_bits_ = 12);
    ~MemoryManager();

    // Switch 2: GPU address of the read-only syncpoint shim (u32 per syncpoint); 0 = none.
    void SetNativeSyncpointShim(GPUVAddr address);
    static constexpr u32 NumShimSyncpoints = 192; // Tegra::Host1x::SyncpointManager

    /// Switch 2 lays out block-linear surfaces with the console's GOB swizzle.
    void EnableNativeTiling() {
        native_tiling = true;
    }
    bool UsesNativeTiling() const {
        return native_tiling;
    }
    bool IsShuttingDown() const;

    static constexpr bool HAS_FLUSH_INVALIDATION = true;

    inline size_t GetID() const noexcept {
        return unique_identifier;
    }

    /// Binds a renderer to the memory manager.
    void BindRasterizer(VideoCore::RasterizerInterface* rasterizer);

    [[nodiscard]] std::optional<DAddr> GpuToCpuAddress(GPUVAddr addr) const;

    [[nodiscard]] std::optional<DAddr> GpuToCpuAddress(GPUVAddr addr, std::size_t size) const;

    template <typename T>
    [[nodiscard]] T Read(GPUVAddr addr) const;

    template <typename T>
    void Write(GPUVAddr addr, T data);

    [[nodiscard]] u8* GetPointer(GPUVAddr addr);
    [[nodiscard]] const u8* GetPointer(GPUVAddr addr) const;

    template <typename T>
    [[nodiscard]] inline T* GetPointer(GPUVAddr addr) noexcept {
        const auto address = GpuToCpuAddress(addr);
        if (!address)
            return {};
        return memory.GetPointer<T>(*address);
    }

    template <typename T>
    [[nodiscard]] inline const T* GetPointer(GPUVAddr addr) const noexcept {
        return GetPointer<T*>(addr);
    }

    /**
     * ReadBlock and WriteBlock are full read and write operations over virtual
     * GPU Memory. It's important to use these when GPU memory may not be continuous
     * in the Host Memory counterpart. Note: This functions cause Host GPU Memory
     * Flushes and Invalidations, respectively to each operation.
     */
    void ReadBlock(GPUVAddr gpu_src_addr, void* dest_buffer, std::size_t size, VideoCommon::CacheType which = VideoCommon::CacheType::All,
                   std::source_location caller = std::source_location::current()) const;
    void WriteBlock(GPUVAddr gpu_dest_addr, const void* src_buffer, std::size_t size, VideoCommon::CacheType which = VideoCommon::CacheType::All);
    void CopyBlock(GPUVAddr gpu_dest_addr, GPUVAddr gpu_src_addr, std::size_t size, VideoCommon::CacheType which = VideoCommon::CacheType::All);

    /**
     * ReadBlockUnsafe and WriteBlockUnsafe are special versions of ReadBlock and
     * WriteBlock respectively. In this versions, no flushing or invalidation is actually
     * done and their performance is similar to a memcpy. This functions can be used
     * on either of this 2 scenarios instead of their safe counterpart:
     * - Memory which is sure to never be represented in the Host GPU.
     * - Memory Managed by a Cache Manager. Example: Texture Flushing should use
     * WriteBlockUnsafe instead of WriteBlock since it shouldn't invalidate the texture
     * being flushed.
     */
    void ReadBlockUnsafe(GPUVAddr gpu_src_addr, void* dest_buffer, std::size_t size,
                         std::source_location caller = std::source_location::current()) const;
    void WriteBlockUnsafe(GPUVAddr gpu_dest_addr, const void* src_buffer, std::size_t size);

    /// Reads `count` consecutive words as Read<u32> would (Switch 2 syncpoint shim included),
    /// without a translation per word.
    void ReadWordsUnsafe(GPUVAddr gpu_src_addr, u32* dest, std::size_t count,
                         std::source_location caller = std::source_location::current()) const;
    void WriteBlockCached(GPUVAddr gpu_dest_addr, const void* src_buffer, std::size_t size);
    /// WriteBlockCached of `count` consecutive words within one device page, in a single write.
    void WriteWordsCached(GPUVAddr gpu_dest_addr, const u32* words, std::size_t count);
    /// Constant buffer data to device memory the caller translated (not Switch 2 sparse memory).
    /// FlushCaching hands the written ranges, merged, to the rasterizer's
    /// InvalidateConstantBufferData instead of InnerInvalidation.
    void WriteConstantBufferData(DAddr device_addr, const void* data, std::size_t size);
    /// Whether device memory at [device_addr, device_addr + size) already holds `data`.
    [[nodiscard]] bool ConstantBufferDataMatches(DAddr device_addr, const void* data,
                                                 std::size_t size);
    /// Whether guest CPU writes to every page of [device_addr, device_addr + size) notify.
    [[nodiscard]] bool IsDeviceRangeCached(DAddr device_addr, std::size_t size) const {
        return memory.IsRangeCached(device_addr, size);
    }

    /**
     * Checks if a gpu region can be simply read with a pointer.
     */
    [[nodiscard]] bool IsGranularRange(GPUVAddr gpu_addr, std::size_t size) const;

    /**
     * Checks if a gpu region is mapped by a single range of device addresses.
     */
    [[nodiscard]] bool IsContinuousRange(GPUVAddr gpu_addr, std::size_t size) const;

    /**
     * Checks if a gpu region is mapped entirely.
     */
    [[nodiscard]] bool IsFullyMappedRange(GPUVAddr gpu_addr, std::size_t size) const;

    /**
     * Returns a vector with all the subranges of device addresses mapped beneath.
     * if the region is continuous, a single pair will be returned. If it's unmapped, an empty
     * vector will be returned;
     */
    boost::container::small_vector<std::pair<GPUVAddr, std::size_t>, 32> GetSubmappedRange(
        GPUVAddr gpu_addr, std::size_t size) const;

    /// The device ranges [gpu_addr, gpu_addr + size) maps to (contiguous pages merged), up to the
    /// end of the address space.
    boost::container::small_vector<std::pair<DAddr, std::size_t>, 32> GetSubmappedDeviceRange(
        GPUVAddr gpu_addr, std::size_t size) const;

    GPUVAddr Map(GPUVAddr gpu_addr, DAddr dev_addr, std::size_t size,
                 PTEKind kind = PTEKind::INVALID, bool is_big_pages = true);
    GPUVAddr MapSparse(GPUVAddr gpu_addr, std::size_t size, bool is_big_pages = true);
    void Unmap(GPUVAddr gpu_addr, std::size_t size);

    void FlushRegion(GPUVAddr gpu_addr, size_t size,
                     VideoCommon::CacheType which = VideoCommon::CacheType::All) const;

    void InvalidateRegion(GPUVAddr gpu_addr, size_t size,
                          VideoCommon::CacheType which = VideoCommon::CacheType::All) const;

    bool IsMemoryDirty(GPUVAddr gpu_addr, size_t size,
                       VideoCommon::CacheType which = VideoCommon::CacheType::All) const;

    /// Switch 2, the split GPU thread's front (GpuSplit::NarrowDrains): whether a read of
    /// [gpu_addr, gpu_addr + size) still needs the full drain: a page of it is unmapped, or GPU
    /// work wrote it through the buffer cache (Nx2IsGpuWritten: newer words may be in the cache,
    /// which only the back may ask or flush), or it reads the syncpoint shim (the back increments
    /// syncpoints). Without any of these IsMemoryDirty(BufferCache) is false: the buffer cache
    /// holds GPU-written data only on pages it marked.
    [[nodiscard]] bool Nx2ReadNeedsDrain(GPUVAddr gpu_addr, std::size_t size) const;

    size_t MaxContinuousRange(GPUVAddr gpu_addr, size_t size) const;

    [[nodiscard]] u64 MapSerial() const {
        return map_serial.load(std::memory_order_acquire);
    }

    /// Upstream: MapSerial() + the device memory's translation generation (#858, not in this
    /// tree). Here only this address space's maps and unmaps change it; Lichii #2519 uses it to
    /// drop a remembered shader rejection after a remap.
    [[nodiscard]] u64 HostPointerSerial() const {
        return MapSerial();
    }

    /// MaxContinuousRange by walking the page tables (the answer with Nx2Perf off).
    size_t MaxContinuousRangeUncached(GPUVAddr gpu_addr, size_t size) const;

    /// GetSubmappedRange and GetSubmappedDeviceRange by walking the page tables.
    boost::container::small_vector<std::pair<GPUVAddr, std::size_t>, 32>
    GetSubmappedRangeUncached(GPUVAddr gpu_addr, std::size_t size) const;
    boost::container::small_vector<std::pair<DAddr, std::size_t>, 32>
    GetSubmappedDeviceRangeUncached(GPUVAddr gpu_addr, std::size_t size) const;

    bool IsWithinGPUAddressRange(GPUVAddr gpu_addr) const {
        return gpu_addr < address_space_size;
    }

    PTEKind GetPageKind(GPUVAddr gpu_addr) const;

    size_t GetMemoryLayoutSize(GPUVAddr gpu_addr,
                               size_t max_size = (std::numeric_limits<size_t>::max)()) const;

    /// GetMemoryLayoutSize from the kind map under its lock (the answer with Nx2Perf off).
    size_t GetMemoryLayoutSizeUncached(GPUVAddr gpu_addr) const;

    void FlushCaching();

    /// Leaves the caches' invalidation of a range already written for the next FlushCaching
    /// (before every draw, dispatch, clear and copy), merged with neighbouring ranges.
    void AccumulateInvalidation(GPUVAddr gpu_addr, std::size_t size) {
        accumulator.Add(gpu_addr, size);
    }

    const u8* GetSpan(const GPUVAddr src_addr, const std::size_t size) const;
    u8* GetSpan(const GPUVAddr src_addr, const std::size_t size);

private:
    template <typename FuncMapped, typename FuncReserved, typename FuncUnmapped>
    inline void MemoryOperation(GPUVAddr gpu_src_addr, std::size_t size, bool is_big_page, FuncMapped&& func_mapped, FuncReserved&& func_reserved, FuncUnmapped&& func_unmapped) const;

    /// Immutable copy of the device-contiguous runs and the kind map that readers query without
    /// a lock; each thread swaps its copy when map_serial changes.
    struct MappingSnapshot {
        struct Run {
            GPUVAddr begin;
            GPUVAddr end;
            DAddr device_addr; ///< Where begin is mapped; the run is contiguous there too.
        };
        std::vector<Run> runs;
        std::vector<std::pair<s64, PTEKind>> kinds;
    };

    /// The segments GetSubmappedRangeImpl walks to, from the snapshot's runs: each run is one
    /// segment, clipped to the range. Returns false for a range outside the address space.
    template <bool is_gpu_address>
    bool SubmappedRangeFromRuns(
        GPUVAddr gpu_addr, std::size_t size,
        boost::container::small_vector<
            std::pair<std::conditional_t<is_gpu_address, GPUVAddr, DAddr>, std::size_t>, 32>&
            result) const;

    /// Rebuilds the runs through the big pages a page table operation touched.
    void UpdateContinuousRuns(GPUVAddr gpu_addr, size_t size);
    const MappingSnapshot& CurrentSnapshot() const;

    void ReadBlockImpl(GPUVAddr gpu_src_addr, void* dest_buffer, std::size_t size, VideoCommon::CacheType which, bool unsafe,
                       std::source_location caller) const;
    /// A download for a guest read not yet in guest memory would land over this write later.
    void FinishReadsBefore(DAddr dev_addr, std::size_t size, bool unsafe) const;
    void WriteBlockImpl(GPUVAddr gpu_dest_addr, const void* src_buffer, std::size_t size, VideoCommon::CacheType which, bool unsafe);

    [[nodiscard]] std::size_t PageEntryIndex(GPUVAddr gpu_addr, bool is_big_page) const {
        if (is_big_page) {
            return (gpu_addr >> big_page_bits) & big_page_table_mask;
        } else {
            return (gpu_addr >> page_bits) & page_table_mask;
        }
    }

    inline bool IsBigPageContinuous(size_t big_page_index) const;
    inline void SetBigPageContinuous(size_t big_page_index, bool value);

    template <bool is_gpu_address>
    void GetSubmappedRangeImpl(
        GPUVAddr gpu_addr, std::size_t size,
        boost::container::small_vector<std::pair<std::conditional_t<is_gpu_address, GPUVAddr, DAddr>, std::size_t>, 32>& result) const;

    std::atomic<GPUVAddr> native_syncpoint_shim{};
    Core::System& system;
    MaxwellDeviceMemoryManager& memory;

    const u64 address_space_bits;
    GPUVAddr split_address;
    const u64 page_bits;
    u64 address_space_size;
    u64 page_size;
    u64 page_mask;
    u64 page_table_mask;
    static constexpr u64 cpu_page_bits{12};

    const u64 big_page_bits;
    u64 big_page_size;
    u64 big_page_mask;
    u64 big_page_table_mask;

    VideoCore::RasterizerInterface* rasterizer = nullptr;

    enum class EntryType : u64 {
        Free = 0,
        Reserved = 1,
        Mapped = 2,
    };

    std::vector<u64> entries;
    std::vector<u64> big_entries;

    GPUVAddr PageTableOp(GPUVAddr gpu_addr, [[maybe_unused]] DAddr dev_addr, size_t size, PTEKind kind, EntryType entry_type);
    GPUVAddr BigPageTableOp(GPUVAddr gpu_addr, [[maybe_unused]] DAddr dev_addr, size_t size, PTEKind kind, EntryType entry_type);

    inline EntryType GetEntry(size_t position, bool is_big_page) const;
    inline void SetEntry(size_t position, EntryType entry, bool is_big_page);

    Common::MultiLevelPageTable<u32> page_table;
    Common::RangeMap<GPUVAddr, PTEKind> kind_map;
    Common::SparseLargeVector<u32> big_page_table_dev;

    std::vector<u64> big_page_continuous;
    boost::container::small_vector<std::pair<DAddr, std::size_t>, 32> page_stash{};
    boost::container::small_vector<std::pair<DAddr, std::size_t>, 32> page_stash2{};

    bool native_tiling{};
    /// What this address space maps, for a GPU trace that starts later (gpu_trace/recorder.h).
    VideoCommon::GpuTrace::MapLog trace_maps;
    mutable std::mutex guard;
    /// Bumped after each page table change; readers keep their MappingSnapshot until then.
    std::atomic<u64> map_serial{};

    struct ContinuousRun {
        GPUVAddr end;
        DAddr device_addr;
    };
    /// Maximal GPU ranges, keyed by their start, that are mapped to one device range: what
    /// MaxContinuousRangeUncached walks to. Kept only with Nx2Perf on.
    std::map<GPUVAddr, ContinuousRun> continuous_runs;
    mutable std::shared_ptr<const MappingSnapshot> snapshot;
    mutable u64 snapshot_serial{};
    mutable std::mutex runs_guard;

    static constexpr size_t continuous_bits = 64;

    const size_t unique_identifier;
    VideoCommon::InvalidationAccumulator accumulator;
    boost::container::small_vector<std::pair<DAddr, std::size_t>, 32> constant_buffer_writes;

    static std::atomic<size_t> unique_identifier_generator;

    Common::ScratchBuffer<u8> tmp_buffer;
};

} // namespace Tegra
