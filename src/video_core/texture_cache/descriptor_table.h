// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstring>
#include <span>
#include <vector>

#include "common/alignment.h"
#include "common/common_types.h"
#include "common/div_ceil.h"
#include "common/assert.h"
#include "core/memory.h"
#include "video_core/memory_manager.h"
#include "video_core/rasterizer_interface.h"

namespace VideoCommon {

template <typename T, typename Id = u32>
class DescriptorTable {
public:
    struct Snapshot {
        std::vector<std::pair<u32, u32>> runs;
        std::vector<T> entries;
        bool valid{};
    };

    void CaptureSnapshot(std::span<u32> indices, Snapshot& snapshot) const {
        std::ranges::sort(indices);
        const auto duplicates = std::ranges::unique(indices);
        snapshot.runs.clear();
        snapshot.entries.clear();
        snapshot.valid = !invalidated;
        for (const u32 index : std::span{indices.begin(), duplicates.begin()}) {
            if (!ContainsIndex(index)) {
                continue;
            }
            if (!HasRead(index)) {
                snapshot.valid = false;
                return;
            }
            if (!snapshot.runs.empty() &&
                snapshot.runs.back().first + snapshot.runs.back().second == index) {
                ++snapshot.runs.back().second;
            } else {
                snapshot.runs.emplace_back(index, 1);
            }
            snapshot.entries.push_back(descriptors[index]);
        }
    }

    template <class MemoryManager>
    [[nodiscard]] bool MatchesSnapshot(const MemoryManager& gpu_memory,
                                       const Snapshot& snapshot) const noexcept {
        if (!snapshot.valid) {
            return false;
        }
        const auto* expected = reinterpret_cast<const u8*>(snapshot.entries.data());
        for (const auto& [first, count] : snapshot.runs) {
            GPUVAddr addr = current_gpu_addr + size_t{first} * sizeof(T);
            for (size_t left = size_t{count} * sizeof(T); left != 0;) {
                const size_t bytes =
                    (std::min<size_t>)(left, Core::Memory::LICHII_PAGESIZE -
                                                 (addr & Core::Memory::LICHII_PAGEMASK));
                const u8* host = gpu_memory.GetPointer(addr);
                if (!host || std::memcmp(host, expected, bytes) != 0) {
                    return false;
                }
                addr += bytes;
                expected += bytes;
                left -= bytes;
            }
        }
        return true;
    }

    [[nodiscard]] bool Synchronize(GPUVAddr gpu_addr, u32 limit) noexcept {
        bool ret = !(current_gpu_addr == gpu_addr && current_limit == limit);
        if (ret) {
            Refresh(gpu_addr, limit);
        }
        return ret;
    }

    void Invalidate() noexcept {
        // Cleared on the next read: the texture cache invalidates every channel's tables for
        // each image it deletes, dozens of times a frame while its collector runs.
        invalidated = true;
        ++changes;
    }

    std::span<Id> LiveBoundIds() noexcept {
        return std::span{bound_ids}.first(
            (std::min)(bound_ids.size(), size_t{current_limit} + 1));
    }

    [[nodiscard]] bool ContainsIndex(u32 index) const noexcept {
        return index <= current_limit && index < bound_ids.size();
    }

    void Retry(u32 index) noexcept {
        read_descriptors[index / 64] &= ~(1ULL << (index % 64));
    }

    template <class MemoryManager>
    [[nodiscard]] std::pair<T, bool> Read(const MemoryManager& gpu_memory, u32 index) noexcept {
        DEBUG_ASSERT(ContainsIndex(index));
        if (invalidated) {
            ClearReadDescriptors();
            invalidated = false;
        }
        const GPUVAddr gpu_addr = current_gpu_addr + index * sizeof(T);
        std::pair<T, bool> result;
        // This runs for every texture and sampler of every draw. An entry within one page is
        // contiguous in host memory, so a single page lookup replaces the generic block read.
        const bool one_page =
            (gpu_addr & Core::Memory::LICHII_PAGEMASK) + sizeof(T) <= Core::Memory::LICHII_PAGESIZE;
        if (const u8* const host = one_page ? gpu_memory.GetPointer(gpu_addr) : nullptr) {
            std::memcpy(std::addressof(result.first), host, sizeof(T));
        } else {
            gpu_memory.ReadBlockUnsafe(gpu_addr, std::addressof(result.first), sizeof(T));
        }
        if (HasRead(index)) {
            result.second = result.first != descriptors[index];
        } else {
            read_descriptors[index / 64] |= 1ULL << (index % 64);
            result.second = true;
        }
        if (result.second) {
            descriptors[index] = result.first;
        }
        return result;
    }

    void Refresh(GPUVAddr gpu_addr, u32 limit) noexcept {
        current_gpu_addr = gpu_addr;
        current_limit = limit;
        ++changes;
        // Mario Brothership reallocates a lot of times, so use aggressive pre-alloc sizes
        // std::vector<T> by default uses quadratic growth, but that isn't even enough to satisfy brothership
        const size_t num_descriptors = ((limit + 0x80000) & (~0x7ffff)) + 1;
        read_descriptors.resize(Common::DivCeil(num_descriptors, 64U));
        ClearReadDescriptors();
        invalidated = false;
        //
        descriptors.resize(num_descriptors);
        bound_ids.resize(num_descriptors, Id{0});
    }

    std::vector<u64> read_descriptors;
    std::vector<T> descriptors;
    std::vector<Id> bound_ids;
    GPUVAddr current_gpu_addr{};
    u32 current_limit{};
    bool invalidated{}; ///< read_descriptors is to be cleared before the next read
    /// Bumped by every Invalidate and Refresh: the ids and descriptors read before are only good
    /// while it stays the same.
    u64 changes{};

private:
    [[nodiscard]] bool HasRead(u32 index) const noexcept {
        return (read_descriptors[index / 64] & (1ULL << (index % 64))) != 0;
    }

    void ClearReadDescriptors() noexcept {
        // Reserved capacity is not addressable. A later limit increase clears its new range.
        const size_t words = (std::min)(read_descriptors.size(), size_t{current_limit} / 64 + 1);
        std::fill_n(read_descriptors.begin(), words, u64{0});
        const size_t ids = (std::min)(bound_ids.size(), size_t{current_limit} + 1);
        std::fill_n(bound_ids.begin(), ids, Id{0});
    }
};

} // namespace VideoCommon
