// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>

#include <algorithm>
#include <array>
#include <optional>
#include <vector>
#include <boost/container/small_vector.hpp>

#include "common/common_funcs.h"
#include "common/common_types.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/image_view_info.h"
#include "video_core/texture_cache/types.h"

namespace VideoCommon {

enum class ImageFlagBits : u32 {
    AcceleratedUpload = 1 << 0, ///< Upload can be accelerated in the GPU
    Converted = 1 << 1,   ///< Guest format is not supported natively and it has to be converted
    CpuModified = 1 << 2, ///< Contents have been modified from the CPU
    GpuModified = 1 << 3, ///< Contents have been modified from the GPU
    Tracked = 1 << 4,     ///< Writes and reads are being hooked from the CPU JIT
    Strong = 1 << 5,      ///< Exists in the image table, the dimensions are can be trusted
    Registered = 1 << 6,  ///< True when the image is registered
    Picked = 1 << 7,      ///< Temporary flag to mark the image as picked
    Remapped = 1 << 8,    ///< Image has been remapped.
    Sparse = 1 << 9,      ///< Image has non continuous submemory.

    // Garbage Collection Flags
    BadOverlap = 1 << 10, ///< This image overlaps other but doesn't fit, has higher
                          ///< garbage collection priority
    Alias = 1 << 11,      ///< This image has aliases and has priority on garbage
                          ///< collection
    CostlyLoad = 1 << 12, ///< Protected from low-tier GC as it is costly to load back.

    // Rescaler
    Rescaled = 1 << 13,
    CheckingRescalable = 1 << 14,
    IsRescalable = 1 << 15,

    AsynchronousDecode = 1 << 16,
    IsDecoding = 1 << 17, ///< Is currently being decoded asynchronously.
    Unbacked = 1 << 18,   ///< Host image has no memory (too big to back); never upload/download.
    /// The host image keeps only mip levels >= host_level_offset (its decoded copy would not fit
    /// in VRAM); uploads skip the rest, downloads are never done.
    TrimmedLevels = 1 << 19,
    ZeroFilled = 1 << 20, ///< Cleared to zero blocks before its first asynchronous decode.
    /// Over Switch 2 sparse blocks nobody wrote: all zeros, so the host image has no memory
    /// (Unbacked) until the first write, which makes a backed image replace it.
    UnwrittenSparse = 1 << 21,
    /// A large array over Switch 2 sparse blocks: unbacked, each layer gets device memory when
    /// something is written to it (Image::BindLayers) and only those layers are uploaded.
    SparseLayers = 1 << 22,
    /// A large single image over Switch 2 sparse blocks: unbacked, each host sparse block gets
    /// device memory when the guest memory under it can hold data (Image::BindTiles), and only
    /// the parts written are uploaded.
    SparseTiles = 1 << 23,
    /// Its own address space mapped it to more than one device range when it was made (with
    /// Sparse only when the texture says so).
    NonContiguous = 1 << 24,
    GuestReplacedContents = 1 << 25,
    CompactLayers = 1 << 26,
    /// A large array over the dense limit that the allocator backed anyway (a unified-memory device
    /// has nowhere else to put it): its layers are uploaded as they are written like the sparse
    /// ones, where a full upload of it is over a gigabyte.
    StreamedLayers = 1 << 27,
};
DECLARE_ENUM_FLAG_OPERATORS(ImageFlagBits)

/// A layer is found by its offset from the image's start, which an image the guest mapped in more
/// than one piece does not have: its writes upload whole.
[[nodiscard]] constexpr bool LayersByOffset(ImageFlagBits flags) noexcept {
    return False(flags & ImageFlagBits::NonContiguous);
}

/// A large array the allocator admitted over the dense limit streams the layers it is written to,
/// as the sparse ones do, unless the host holds it in a format the guest did not write.
[[nodiscard]] constexpr bool UploadsAdmittedLayers(ImageFlagBits flags) noexcept {
    constexpr ImageFlagBits excluded = ImageFlagBits::Converted | ImageFlagBits::Unbacked |
                                       ImageFlagBits::Sparse | ImageFlagBits::Remapped;
    return True(flags & ImageFlagBits::StreamedLayers) && False(flags & excluded);
}

struct ImageViewInfo;

struct AliasedImage {
    std::vector<ImageCopy> copies;
    ImageId id;
};

struct NullImageParams {};

struct ImageBase {
    explicit ImageBase(const ImageInfo& info, GPUVAddr gpu_addr, VAddr cpu_addr);
    explicit ImageBase(const NullImageParams&);

    [[nodiscard]] std::optional<SubresourceBase> TryFindBase(GPUVAddr other_addr) const noexcept;

    [[nodiscard]] ImageViewId FindView(const ImageViewInfo& view_info) const noexcept;

    void InsertView(const ImageViewInfo& view_info, ImageViewId image_view_id);

    [[nodiscard]] bool IsSafeGpuCopy() const noexcept;

    [[nodiscard]] bool Overlaps(VAddr overlap_cpu_addr, size_t overlap_size) const noexcept {
        const VAddr overlap_end = overlap_cpu_addr + overlap_size;
        return cpu_addr < overlap_end && overlap_cpu_addr < cpu_addr_end;
    }

    [[nodiscard]] bool OverlapsGPU(GPUVAddr overlap_gpu_addr, size_t overlap_size) const noexcept {
        const VAddr overlap_end = overlap_gpu_addr + overlap_size;
        const GPUVAddr gpu_addr_end = gpu_addr + guest_size_bytes;
        return gpu_addr < overlap_end && overlap_gpu_addr < gpu_addr_end;
    }

    void CheckBadOverlapState();
    void CheckAliasState();

    bool HasScaled() const {
        return has_scaled;
    }

    ImageInfo info;

    u64 guest_size_bytes = 0;
    u32 unswizzled_size_bytes = 0;
    u32 converted_size_bytes = 0;
    u32 scale_rating = 0;
    u32 host_level_offset = 0; ///< Guest mip level held by host mip 0 (see TrimmedLevels).
    /// Large layered images uploaded by layer: one bit per layer written since the last upload
    /// while CpuModified. Empty while CpuModified means the whole image.
    std::vector<u64> dirty_layers;
    /// SparseTiles images: the guest byte ranges (offset, size) written since the last upload while
    /// CpuModified. Empty while CpuModified means all of it that can hold data.
    std::vector<std::pair<u64, u64>> dirty_ranges;
    u64 scale_tick = 0;
    bool has_scaled = false;

    /// The channel and GPU address space whose page table RegisterImage put the image in.
    size_t channel = 0;
    size_t address_space = 0;

    ImageFlagBits flags = ImageFlagBits::CpuModified;
    /// The host image came from the image pool (EDEN_NX2_IMAGE_POOL) and still holds its previous
    /// user's contents: cleared at the image's first definition (its first refresh, or the join's
    /// clear or copies that write it whole). A refresh whose definition throws keeps it set.
    bool recycled = false;

    GPUVAddr gpu_addr = 0;
    VAddr cpu_addr = 0;
    VAddr cpu_addr_end = 0;

    /// Set through SetModificationTick.
    u64 modification_tick = 0;
    /// At least the newest modification_tick among aliased_images (raised when an alias's tick is
    /// set or an alias is added): SynchronizeAliases has nothing to do while it is not newer.
    u64 newest_alias_tick = 0;
    /// modification_tick of the latest GPU write that covered the whole image (a clear).
    u64 full_write_tick = 0;
    /// Last frame the image was prepared for use in (TextureCache::PrepareImage), 0 before.
    u64 last_use_frame = 0;
    /// The cache's modification counter when the image took its contents from guest memory or
    /// other images (made, or uploaded again), or a clear replaced all of them: write-backs noted
    /// after it are bytes it holds older copies of, unless it rendered over them itself (which the
    /// cache can't tell from a render elsewhere in it).
    u64 load_tick = 0;
    /// frame_tick + 1 of the first frame a render pass other than a clear wrote it, or 0.
    u64 first_written_frame = 0;
    bool xenoblade_gob_view = false;
    /// Levels whose every layer a shader last wrote through a storage view. Any other GPU write
    /// (render pass, clear, copy, alias copy) and an upload from guest memory clear them.
    u32 storage_written_levels = 0;

    /// A guest CPU upload replaces GPU-produced contents and their draw-history evidence.
    void InvalidateGpuWriteHistoryOnCpuUpload() noexcept {
        storage_written_levels = 0;
        first_written_frame = 0;
    }
    size_t lru_index = SIZE_MAX;
    /// The tick lru_index's entry was last inserted or touched with (TouchLru).
    u64 lru_tick = 0;

    std::array<u32, MAX_MIP_LEVELS> mip_level_offsets{};

    std::vector<ImageViewInfo> image_view_infos;
    std::vector<ImageViewId> image_view_ids;

    boost::container::small_vector<u32, 16> slice_offsets;
    boost::container::small_vector<SubresourceBase, 16> slice_subresources;

    std::vector<AliasedImage> aliased_images;
    std::vector<ImageId> overlapping_images;
    ImageMapId map_view_id{};
};

struct ImageMapView {
    explicit ImageMapView(GPUVAddr gpu_addr, VAddr cpu_addr, size_t size, ImageId image_id);

    [[nodiscard]] bool Overlaps(VAddr overlap_cpu_addr, size_t overlap_size) const noexcept {
        const VAddr overlap_end = overlap_cpu_addr + overlap_size;
        const VAddr cpu_addr_end = cpu_addr + size;
        return cpu_addr < overlap_end && overlap_cpu_addr < cpu_addr_end;
    }

    [[nodiscard]] bool OverlapsGPU(GPUVAddr overlap_gpu_addr, size_t overlap_size) const noexcept {
        const GPUVAddr overlap_end = overlap_gpu_addr + overlap_size;
        const GPUVAddr gpu_addr_end = gpu_addr + size;
        return gpu_addr < overlap_end && overlap_gpu_addr < gpu_addr_end;
    }

    GPUVAddr gpu_addr;
    VAddr cpu_addr;
    size_t size;
    ImageId image_id;
    bool picked{};
};

struct ImageAllocBase {
    std::vector<ImageId> images;
};

bool AddImageAlias(ImageBase& lhs, ImageBase& rhs, ImageId lhs_id, ImageId rhs_id);

/// Records a shader's storage write through `range`, given the levels written before it: a write
/// over every layer adds its levels, a partial one keeps what the other layers held.
void NoteStorageWrite(ImageBase& image, u32 levels_before, const SubresourceRange& range) noexcept;

/// Whether every level `range` covers holds a shader's storage writes and nothing newer.
[[nodiscard]] bool HoldsStorageWrites(const ImageBase& image,
                                      const SubresourceRange& range) noexcept;

/// Bumped whenever an image may start to need PrepareImage before it is sampled: marked CPU
/// modified, aliased, or a newer alias written (SamplingChangesImage). Views checked to need no
/// preparation stay so while it is the same.
inline std::atomic<u64> g_sampling_change_serial{};

inline void NoteSamplingChange() noexcept {
    g_sampling_change_serial.fetch_add(1, std::memory_order_relaxed);
}

/// Sets an image's modification tick and raises its aliases' newest_alias_tick to it.
template <typename Images>
void SetModificationTick(Images& images, ImageBase& image, u64 tick) {
    image.flags &= ~ImageFlagBits::GuestReplacedContents;
    image.modification_tick = tick;
    if (!image.aliased_images.empty()) {
        NoteSamplingChange();
    }
    for (const AliasedImage& alias : image.aliased_images) {
        u64& newest = images[alias.id].newest_alias_tick;
        newest = (std::max)(newest, tick);
    }
}

} // namespace VideoCommon
