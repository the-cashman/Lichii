// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>

#include "common/common_types.h"

namespace Vulkan {

/// Images over both limits are never backed (title 1's sparse texture arrays reach 4.5G texels,
/// ~23 GB): VMA would quietly place them in system memory once VRAM is full. Texels alone also
/// caught Metroid Prime 4's 1408x256x1008 BC1 and BC6H light volumes (173 and 346 MiB), which
/// then sampled as zero and drew the world black.
constexpr u64 MaxBackedImageTexels = u64{1} << 28;
constexpr u64 MaxBackedImageBytes = u64{1} << 30;

constexpr bool IsTooLargeToBack(u64 texels, u64 bytes) {
    return texels > MaxBackedImageTexels && bytes > MaxBackedImageBytes;
}

/// How a large image gets its memory.
enum class LargeImagePlan : u8 {
    Back,   ///< Within the dense limit.
    Admit,  ///< Over it, on a device whose "system memory" is its own.
    Reject, ///< Over it, where the spill would cost the rest of the process.
};

/// What decides an image over the dense limit. A unified-memory device has nowhere else to put it:
/// the system memory the limit guards against is the memory the GPU draws from, so admitting the
/// image costs memory the process already owns. Nothing sparse can hold it either, or the caller
/// would not be asking.
struct LargeImageAdmission {
    u64 texels{};
    u64 bytes{};
    u64 max_allocation_size{}; ///< maxMemoryAllocationSize, 0 when the device reports none.
    u64 free_bytes{};          ///< The heap's budget less its usage, or the heap itself.
    u64 admitted_bytes{};      ///< What the images admitted over the limit hold right now.
    bool unified_memory{};     ///< Integrated: the device's memory is the host's.
    bool sparse_residency{};   ///< Sparse images can bind it a layer or block at a time.
};

/// The share of the free memory the admitted images may take between them, so the rest of the frame
/// keeps room and a small machine falls back to a compacted image rather than swapping under the
/// game. Two arrays asking together must not take half of what is free.
constexpr u64 LargeImageFreeShare = 4;

constexpr LargeImagePlan AdmitLargeImage(const LargeImageAdmission& admission) {
    if (!IsTooLargeToBack(admission.texels, admission.bytes)) {
        return LargeImagePlan::Back;
    }
    if (!admission.unified_memory || admission.sparse_residency ||
        admission.max_allocation_size == 0 || admission.bytes > admission.max_allocation_size ||
        admission.admitted_bytes + admission.bytes >
            admission.free_bytes / LargeImageFreeShare) {
        return LargeImagePlan::Reject;
    }
    return LargeImagePlan::Admit;
}

/// Bytes the mip levels from first_level on take. Every format that reaches this takes 16 bytes a
/// block: BC6H at 4x4 and ASTC at its own block size.
constexpr u64 CompressedMipTailBytes(u32 width, u32 height, u32 levels, u32 layers, u32 block_width,
                                     u32 block_height, u32 first_level) {
    u64 bytes = 0;
    for (u32 level = first_level; level < levels; ++level) {
        const u32 blocks_x = ((std::max)(width >> level, 1U) + block_width - 1) / block_width;
        const u32 blocks_y = ((std::max)(height >> level, 1U) + block_height - 1) / block_height;
        bytes += u64{blocks_x} * blocks_y * 16 * layers;
    }
    return bytes;
}

/// The first mip level whose tail fits the compacted budget.
constexpr u32 CompactFirstMip(u32 width, u32 height, u32 levels, u32 layers, u32 block_width,
                              u32 block_height) {
    constexpr u64 limit = u64{128} << 20;
    u32 first_level = 1;
    while (first_level + 1 < levels &&
           CompressedMipTailBytes(width, height, levels, layers, block_width, block_height,
                                  first_level) > limit) {
        ++first_level;
    }
    return first_level;
}

constexpr u64 Bc6hMipTailBytes(u32 width, u32 height, u32 levels, u32 layers, u32 first_level) {
    return CompressedMipTailBytes(width, height, levels, layers, 4, 4, first_level);
}

constexpr u32 CompactBc6hFirstMip(u32 width, u32 height, u32 levels, u32 layers) {
    return CompactFirstMip(width, height, levels, layers, 4, 4);
}

} // namespace Vulkan
