// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include "video_core/page_filter.h"
#include "common/container/unordered_map.h"
#include <utility>
#include <vector>

#include "common/common_types.h"
#include <ranges>
#include "video_core/control/channel_state_cache.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/shader_environment.h"

namespace Tegra {
class MemoryManager;
}

namespace Tegra::Control {
struct ChannelState;
}

namespace VideoCommon::ShaderCacheV2 {
class Cache;
}

namespace VideoCommon {

class GenericEnvironment;

struct ShaderInfo {
    u64 unique_hash{};
    size_t size_bytes{};
    /// Lowered code of a native program, reused when its pipelines are built.
    std::shared_ptr<const LoweredNativeCode> lowered_native;
};

/// A program of the current draw or dispatch, read back from GPU memory for a frame dump.
struct CapturedProgram {
    /// Maxwell program slot, or 6 for compute
    u32 slot{};
    u64 unique_hash{};
    /// NativeProgramKey of a native program, 0 for a guest Maxwell program
    u64 native_key{};
    GPUVAddr address{};
    /// The 128-byte header of a native graphics program, empty otherwise (a Maxwell program's
    /// header is the start of its code)
    std::vector<u8> header;
    std::vector<u8> code;
};

class ShaderCache : public VideoCommon::ChannelSetupCaches<VideoCommon::ChannelInfo> {
    static constexpr u64 LICHII_PAGEBITS = 14;
    static constexpr u64 LICHII_PAGESIZE = u64(1) << LICHII_PAGEBITS;

    static constexpr size_t NUM_PROGRAMS = 6;

    struct Entry {
        VAddr addr_start;
        VAddr addr_end;
        ShaderInfo* data;

        bool is_memory_marked = true;

        bool Overlaps(VAddr start, VAddr end) const noexcept {
            return start < addr_end && addr_start < end;
        }
    };

public:
    ~ShaderCache() override;

    /// Device pages this cache ever registered objects on (InnerInvalidation skips the rest).
    VideoCommon::PageFilter page_filter;

    /// Whether shaders were marked for removal and not removed yet (InvalidateRegions removes them).
    [[nodiscard]] bool HasPendingRemovals() const noexcept {
        return removal_pending.load(std::memory_order_acquire);
    }

    /// @brief Removes shaders inside a given region
    /// @note Checks for ranges
    /// @param addr Start address of the invalidation
    /// @param size Number of bytes of the invalidation
    void InvalidateRegion(VAddr addr, size_t size);

    void InvalidateRegions(std::span<const std::pair<DAddr, size_t>> sequences);

    /// @brief Unmarks a memory region as cached and marks it for removal
    /// @param addr Start address of the CPU write operation
    /// @param size Number of bytes of the CPU write operation
    void OnCacheInvalidation(VAddr addr, size_t size);

    /// @brief Flushes delayed removal operations
    void SyncGuestHost();

    /// Drops the native programs the debug server rejects so their next draw or dispatch lowers
    /// them again (and fails); after an un-reject, forgets every rejection so they are retried.
    /// Runs on the thread that owns the cache, between frames.
    void RefreshDebugRejections(bool unrejected);

    /// The programs of the current draw, for the stages with a hash in unique_hashes (the
    /// pipeline's, after RefreshStages). On the thread that owns the cache, for frame dumps.
    [[nodiscard]] std::vector<CapturedProgram> CaptureGraphicsPrograms(
        const std::array<u64, NUM_PROGRAMS>& unique_hashes) const;
    /// The program of the dispatch about to run, or nothing when it is not cached.
    [[nodiscard]] std::optional<CapturedProgram> CaptureComputeProgram() const;

protected:
    struct GraphicsEnvironments {
        std::array<GraphicsEnvironment, NUM_PROGRAMS> envs;
        std::array<Shader::Environment*, NUM_PROGRAMS> env_ptrs{};

        std::span<Shader::Environment* const> Span() const noexcept {
            return std::span(env_ptrs.begin(), std::ranges::find(env_ptrs, nullptr));
        }
    };

    explicit ShaderCache(Tegra::MaxwellDeviceMemoryManager& device_memory);

    /// @brief Update the hashes and information of shader stages
    /// @param unique_hashes Shader hashes to store into when a stage is enabled
    /// @return True no success, false on error
    bool RefreshStages(std::array<u64, NUM_PROGRAMS>& unique_hashes);

    /// @brief Returns information about the current compute shader
    /// @return Pointer to a valid shader, nullptr on error
    const ShaderInfo* ComputeShader();

    /// @brief Collect the current graphics environments
    void GetGraphicsEnvironments(GraphicsEnvironments& result,
                                 const std::array<u64, NUM_PROGRAMS>& unique_hashes);

    std::array<const ShaderInfo*, NUM_PROGRAMS> shader_infos{};
    bool last_shaders_valid = false;

    /// The v2 cache that records the native programs lowered here, while one is open
    ShaderCacheV2::Cache* shader_cache_v2{};

private:
    friend struct ShaderCacheTestAccess;

    /// @brief Tries to obtain a cached shader starting in a given address
    /// @note Doesn't check for ranges, the given address has to be the start of the shader
    /// @param addr Start address of the shader, this doesn't cache for region
    /// @return Pointer to a valid shader, nullptr when nothing is found
    ShaderInfo* TryGet(VAddr addr) const;

    /// @brief Register in the cache a given entry
    /// @param data Shader to store in the cache
    /// @param addr Start address of the shader that will be registered
    /// @param size Size in bytes of the shader
    void Register(std::unique_ptr<ShaderInfo> data, VAddr addr, size_t size);

    /// @brief Invalidate pages in a given region
    /// @pre invalidation_mutex is locked
    void InvalidatePagesInRegion(VAddr addr, size_t size);

    /// @brief Remove shaders marked for deletion
    /// @pre invalidation_mutex is locked
    void RemovePendingShaders();

    /// @brief Invalidates entries in a given range for the passed page
    /// @param entries         Vector of entries in the page, it will be modified on overlaps
    /// @param addr            Start address of the invalidation
    /// @param addr_end        Non-inclusive end address of the invalidation
    /// @pre invalidation_mutex is locked
    void InvalidatePageEntries(std::vector<Entry*>& entries, VAddr addr, VAddr addr_end);

    /// @brief Removes all references to an entry in the invalidation cache
    /// @param entry Entry to remove from the invalidation cache
    /// @pre invalidation_mutex is locked
    void RemoveEntryFromInvalidationCache(const Entry* entry);

    /// @brief Unmarks an entry from the rasterizer cache
    /// @param entry Entry to unmark from memory
    void UnmarkMemory(Entry* entry);

    /// @brief Creates a new entry in the lookup cache and returns its pointer
    /// @pre lookup_mutex is locked
    Entry* NewEntry(VAddr addr, VAddr addr_end, ShaderInfo* data);

    /// @brief Create a new shader entry and register it
    const ShaderInfo* MakeShaderInfo(GenericEnvironment& env, VAddr cpu_addr);

    std::exception_ptr LookupRejection(VAddr addr, GPUVAddr gpu_addr, u64 map_serial);
    void RememberRejection(VAddr addr, GPUVAddr gpu_addr, u64 map_serial);
    void ClearRejections();
    /// Hash of the state task and mesh programs are translated with.
    u64 MeshStateHash() const;

    Tegra::MaxwellDeviceMemoryManager& device_memory;

    mutable std::mutex lookup_mutex;
    std::mutex invalidation_mutex;

    ::Common::unordered_map<u64, std::unique_ptr<Entry>> lookup_cache;
    ::Common::unordered_map<u64, std::vector<Entry*>> invalidation_cache;
    std::vector<std::unique_ptr<ShaderInfo>> storage;
    std::vector<Entry*> marked_for_removal;
    std::atomic<bool> removal_pending{};

    struct Rejection {
        std::exception_ptr error;
        VAddr first_page;
        std::optional<VAddr> second_page;
        GPUVAddr gpu_addr;
        size_t address_space;
        u64 map_serial;
    };
    struct RejectionPage {
        size_t refs;
        bool cpu_watched;
    };
    void UnwatchRejection(const Rejection& rejection);

    std::mutex rejected_mutex;
    ::Common::unordered_map<u64, Rejection> rejected_native;
    ::Common::unordered_map<VAddr, RejectionPage> rejected_page_refs;
    /// Bounds of the device pages watched so far, with an exclusive upper bound.
    std::atomic<VAddr> rejected_lowest{~VAddr{}};
    std::atomic<VAddr> rejected_highest{};
    /// Removals of a shader or its rejection invalidate the last stage lookup.
    std::atomic<u64> removal_serial{};
    u64 seen_removal_serial{};
    u64 seen_map_serial{};
};

} // namespace VideoCommon
