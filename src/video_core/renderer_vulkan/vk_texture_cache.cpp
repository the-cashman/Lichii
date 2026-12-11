// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>
#include <boost/container/small_vector.hpp>
#include "common/alignment.h"
#include "common/bit_util.h"
#include "common/div_ceil.h"
#include "common/literals.h"
#include "common/memory_detect.h"
#include "common/settings.h"
#include "shader_recompiler/byte_addressed_image.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/typeless_read_format.h"

#include <atomic>
#include "video_core/gpu_logging/gpu_logging.h"
#include "video_core/nx2.h"
#include "video_core/nx2_stutter_trace.h"
#include "video_core/fire_emblem_upscale.h"
#include "video_core/fsr.h"
#include "video_core/render_trace.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/texture_cache/host_mip_limits.h"

#include "video_core/engines/fermi_2d.h"
#include "video_core/renderer_vulkan/blit_image.h"
#include "video_core/renderer_vulkan/framebuffer_limits.h"
#include "video_core/renderer_vulkan/maxwell_to_vk.h"
#include "video_core/renderer_vulkan/vk_compute_pass.h"
#include "video_core/renderer_vulkan/vk_depth_stencil_download.h"
#include "video_core/renderer_vulkan/vk_ocarina_camera_motion.h"
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/compatible_formats.h"
#include "video_core/surface.h"
#include "video_core/texture_cache/formatter.h"
#include "video_core/texture_cache/image_pool.h"
#include "video_core/texture_cache/samples_helper.h"
#include "video_core/texture_cache/util.h"
#include "video_core/dlss_contract.h"
#include "video_core/vulkan_common/vulkan_device.h"
#ifdef EGLANTINE_STREAMLINE
#include "video_core/vulkan_common/streamline.h"
#endif
#include "video_core/vulkan_common/unbacked_fallback.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"
#include "video_core/textures/decoders.h"

namespace Vulkan {

using Tegra::Engines::Fermi2D;
using Tegra::Texture::SwizzleSource;
using Tegra::Texture::TextureMipmapFilter;
using VideoCommon::BufferImageCopy;
using VideoCommon::ImageFlagBits;
using VideoCommon::ImageInfo;
using VideoCommon::ImageType;
using VideoCommon::SubresourceRange;
using VideoCore::Surface::BytesPerBlock;
using VideoCore::Surface::HasAlpha;
using VideoCore::Surface::IsPixelFormatASTC;
using VideoCore::Surface::IsPixelFormatInteger;
using VideoCore::Surface::IsPixelFormatSRGB;
using VideoCore::Surface::SurfaceType;

namespace {
[[nodiscard]] u32 HostMipCount(const VideoCommon::ImageInfo& info) {
    if (info.num_samples > 1)
        return 1;
    return VideoCommon::HostMipLevelCount(info.size.width, info.size.height, info.size.depth,
                                          static_cast<u32>(info.resources.levels));
}

[[nodiscard]] std::span<const VideoCommon::ImageCopy> HostImageCopies(
    const Image& dst, const Image& src, std::span<const VideoCommon::ImageCopy> copies,
    boost::container::small_vector<VideoCommon::ImageCopy, 16>& filtered) {
    if (src.HostMipLevels() >= static_cast<u32>(src.info.resources.levels) &&
        dst.HostMipLevels() >= static_cast<u32>(dst.info.resources.levels))
        return copies;
    const s32 src_skip = True(src.flags & ImageFlagBits::CompactLayers)
                             ? static_cast<s32>(src.host_level_offset) : 0;
    const s32 dst_skip = True(dst.flags & ImageFlagBits::CompactLayers)
                             ? static_cast<s32>(dst.host_level_offset) : 0;
    for (const auto& copy : copies) {
        const s32 src_level = copy.src_subresource.base_level - src_skip;
        const s32 dst_level = copy.dst_subresource.base_level - dst_skip;
        if (VideoCommon::IsHostMipLevel(src_level, src.HostMipLevels()) &&
            VideoCommon::IsHostMipLevel(dst_level, dst.HostMipLevels())) {
            auto& adjusted = filtered.emplace_back(copy);
            adjusted.src_subresource.base_level = src_level;
            adjusted.dst_subresource.base_level = dst_level;
        }
    }
    return filtered;
}

constexpr bool ENABLE_MSAA_TILER_RESOLVE = true;
constexpr bool ENABLE_MSAA_RESOLVE_CONSUME = true;
constexpr bool ENABLE_MSAA_COLOR_DISCARD = true;
constexpr bool ENABLE_MSAA_DEPTH_STENCIL_DISCARD = true;

[[nodiscard]] constexpr bool NeedsExplicitBorderColorFormat(VkFormat format) {
    switch (format) {
    case VK_FORMAT_B4G4R4A4_UNORM_PACK16:
    case VK_FORMAT_B5G6R5_UNORM_PACK16:
    case VK_FORMAT_B5G5R5A1_UNORM_PACK16:
        return true;
    default:
        return false;
    }
}

constexpr VkBorderColor ConvertBorderColor(const std::array<float, 4>& color) {
    if (color == std::array<float, 4>{0, 0, 0, 0}) {
        return VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    } else if (color == std::array<float, 4>{0, 0, 0, 1}) {
        return VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    } else if (color == std::array<float, 4>{1, 1, 1, 1}) {
        return VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    }
    if (color[0] + color[1] + color[2] > 1.35f) {
        // If color elements are brighter than roughly 0.5 average, use white border
        return VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    } else if (color[3] > 0.5f) {
        return VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    } else {
        return VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    }
}

[[nodiscard]] VkImageType ConvertImageType(const ImageType type) {
    switch (type) {
    case ImageType::e1D:
        return VK_IMAGE_TYPE_1D;
    case ImageType::e2D:
    case ImageType::Linear:
        return VK_IMAGE_TYPE_2D;
    case ImageType::e3D:
        return VK_IMAGE_TYPE_3D;
    case ImageType::Buffer:
        break;
    }
    ASSERT_MSG(false, "Invalid image type={}", type);
    return {};
}

[[nodiscard]] VkSampleCountFlagBits ConvertSampleCount(u32 num_samples) {
    switch (num_samples) {
    case 1:
        return VK_SAMPLE_COUNT_1_BIT;
    case 2:
        return VK_SAMPLE_COUNT_2_BIT;
    case 4:
        return VK_SAMPLE_COUNT_4_BIT;
    case 8:
        return VK_SAMPLE_COUNT_8_BIT;
    case 16:
        return VK_SAMPLE_COUNT_16_BIT;
    default:
        ASSERT_MSG(false, "Invalid number of samples={}", num_samples);
        return VK_SAMPLE_COUNT_1_BIT;
    }
}

[[nodiscard]] VkImageUsageFlags ImageUsageFlags(const MaxwellToVK::FormatInfo& info,
                                                PixelFormat format, bool allow_storage = true) {
    VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                              VK_IMAGE_USAGE_SAMPLED_BIT;
    if (info.attachable) {
        switch (VideoCore::Surface::GetFormatType(format)) {
        case VideoCore::Surface::SurfaceType::ColorTexture:
            usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            break;
        case VideoCore::Surface::SurfaceType::Depth:
        case VideoCore::Surface::SurfaceType::Stencil:
        case VideoCore::Surface::SurfaceType::DepthStencil:
            usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
            break;
        default:
            ASSERT_MSG(false, "Invalid surface type");
            break;
        }
    }
    if (info.storage && allow_storage) {
        usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    }
    return usage;
}

// An ASTC 2D array whose RGBA8 decode exceeds 1 GiB (title 1's 8192x8192x68 terrain textures).
// These stay on the GPU decoder as RGBA8 with trimmed levels (TrimmedHostInfo) even when other
// ASTC images are re-compressed to BC1/BC3 on the CPU: re-compressing them would not fit either.
[[nodiscard]] bool IsHugeAstcArray(const Device& device, const ImageInfo& info) {
    if (!IsPixelFormatASTC(info.format) || device.IsOptimalAstcSupported() ||
        info.type != ImageType::e2D || info.size.depth != 1) {
        return false;
    }
    u64 bytes = 0;
    for (s32 level = 0; level < static_cast<s32>(HostMipCount(info)); ++level) {
        bytes += u64{(std::max)(info.size.width >> level, 1U)} *
                 (std::max)(info.size.height >> level, 1U) * 4;
    }
    return bytes * info.resources.layers > (u64{1} << 30);
}

// Whether a block-compressed copy of `info` has a mip level whose size in 4x4 blocks is not its
// level 0 block count shifted down (341 texels: 86 blocks at level 0, 85 texels = 22 blocks at
// level 2, not 86 >> 2 = 21). On AMD (RX 6600 XT, Windows driver) the BC1/BC3 copies of such
// images show dark lines along the seams of distant terrain in title 1; RGBA8 copies don't.
[[nodiscard]] bool HasUnevenBlockMips(const ImageInfo& info) {
    const u32 blocks_x = Common::DivCeil(info.size.width, 4U);
    const u32 blocks_y = Common::DivCeil(info.size.height, 4U);
    for (s32 level = 1; level < info.resources.levels; ++level) {
        const u32 level_x = Common::DivCeil((std::max)(info.size.width >> level, 1U), 4U);
        const u32 level_y = Common::DivCeil((std::max)(info.size.height >> level, 1U), 4U);
        if (level_x != (std::max)(blocks_x >> level, 1U) ||
            level_y != (std::max)(blocks_y >> level, 1U)) {
            return true;
        }
    }
    return false;
}

// ASTC that would be re-compressed to BC1/BC3 but has uneven block mips (HasUnevenBlockMips) on
// an AMD driver, which samples those wrong: kept as the GPU decoder's RGBA8 instead, like huge
// arrays.
[[nodiscard]] bool IsUnevenMipRgba8Astc(const Device& device, const ImageInfo& info) {
    if (!IsPixelFormatASTC(info.format) || device.IsOptimalAstcSupported() ||
        info.type != ImageType::e2D || info.size.depth != 1 || info.resources.levels <= 1 ||
        Settings::values.accelerate_astc.GetValue() != Settings::AstcDecodeMode::Gpu ||
        Settings::GetAstcRecompression() == Settings::AstcRecompression::Uncompressed) {
        return false;
    }
    const VkDriverIdKHR id = device.GetDriverID();
    if (id != VK_DRIVER_ID_AMD_PROPRIETARY && id != VK_DRIVER_ID_AMD_OPEN_SOURCE &&
        id != VK_DRIVER_ID_MESA_RADV) {
        return false;
    }
    // RGBA8 is 4-16x the BC size: Ocarina of Time's uneven ASTC 8x8 images took ~3.4 GB instead
    // of ~0.6 GB at area loads on a Steam Deck, where VRAM and system RAM are the same memory and
    // the load peaks got the emulator killed. Integrated GPUs and cards under 6 GiB keep BC.
    using namespace Common::Literals;
    if (device.IsIntegrated() || device.GetDeviceLocalHeapSize() < 6_GiB) {
        return false;
    }
    return HasUnevenBlockMips(info) && !IsHugeAstcArray(device, info);
}

// A large image over Switch 2 sparse blocks nobody has written (title 1's terrain layer pools, 2.9
// GB of R8/RG16/R16 that stay empty in the attract demo) is all zeros: it gets no device memory
// until a write makes the texture cache replace it.
[[nodiscard]] bool IsUnwrittenSparse(const Device& device, const ImageInfo& info, GPUVAddr gpu_addr) {
    if (!device.CanUseUnbackedSparseImages()) {
        return false;
    }
    constexpr u32 MinSize = 32U << 20;
    const u64 size = VideoCommon::CalculateGuestSizeInBytes(info);
    return size >= MinSize && info.type != ImageType::e1D && info.type != ImageType::Buffer &&
           info.type != ImageType::Linear && Tegra::Nx2SparseUnwritten(gpu_addr, size);
}

// A large color array in a Switch 2 sparse region (title 1's terrain arrays: 13-26% of their
// blocks written) gets memory by layer, as its layers are written: unbacked at first, then
// Image::BindLayers. Only formats uploaded layer by layer: huge ASTC arrays (GPU decode) and
// formats the host samples as they are.
[[nodiscard]] bool UsesSparseLayers(const Device& device, const ImageInfo& info, GPUVAddr gpu_addr) {
    if (!device.CanUseUnbackedSparseImages() || !device.IsSparseResidencyImage2DSupported() ||
        info.type != ImageType::e2D ||
        info.resources.layers <= 1 || info.num_samples != 1 ||
        VideoCore::Surface::GetFormatType(info.format) != VideoCore::Surface::SurfaceType::ColorTexture) {
        return false;
    }
    const bool layer_uploads =
        IsHugeAstcArray(device, info) ||
        (!IsPixelFormatASTC(info.format) &&
         (!IsPixelFormatBCn(info.format) || device.IsOptimalBcnSupported()));
    const u64 size = VideoCommon::CalculateGuestSizeInBytes(info);
    return layer_uploads && size >= (32U << 20) && Tegra::Nx2InSparseRegion(gpu_addr, size);
}

[[nodiscard]] bool CanCompactLayers(const Device& device, const ImageInfo& info, GPUVAddr gpu_addr) {
    const u64 bytes = VideoCommon::CalculateGuestSizeInBytes(info);
    const bool compactable =
        (info.format == PixelFormat::BC6H_UFLOAT || info.format == PixelFormat::BC6H_SFLOAT)
            ? device.IsOptimalBcnSupported()
            : IsPixelFormatASTC(info.format) && device.IsOptimalAstcSupported();
    return info.type == ImageType::e2D && info.size.depth == 1 && info.num_samples == 1 &&
           info.resources.layers > 1 && HostMipCount(info) > 1 && compactable &&
           bytes > MaxBackedImageBytes && Tegra::Nx2InSparseRegion(gpu_addr, bytes);
}

// How SparseTiles images leave the blocks without data: unbound (reads give zero), or all bound to
// one zeroed block where the driver can't sample unbound memory (AMD) but lets blocks share
// memory. EDEN_NX2_SPARSE_ALIASED=1 takes the shared block wherever it is supported, =0 never.
enum class SparseTilesMode {
    None,
    Unbound,
    Aliased,
};

[[nodiscard]] SparseTilesMode SparseTilesModeOf(const Device& device) {
    static const char force_aliased = [] {
        const char* value = std::getenv("EDEN_NX2_SPARSE_ALIASED");
        return value == nullptr ? '\0' : value[0];
    }();
    if (!device.IsSparseResidencyImage2DSupported()) {
        return SparseTilesMode::None;
    }
    const bool aliased = device.IsSparseResidencyAliasedSupported() && force_aliased != '0';
    if (aliased && force_aliased == '1') {
        return SparseTilesMode::Aliased;
    }
    if (device.CanUseUnbackedSparseImages()) {
        return SparseTilesMode::Unbound;
    }
    return aliased ? SparseTilesMode::Aliased : SparseTilesMode::None;
}

// A large single 2D image in a Switch 2 sparse region (title 1's world-sized R8/RG16/R16 masks,
// 170-341 MB, of which the game maps a few MiB) gets memory by sparse block where the guest memory
// under it can hold data: unbacked at first, then Image::BindTiles. Formats of one texel per
// block that the host samples as they are.
[[nodiscard]] bool UsesSparseTiles(const Device& device, const ImageInfo& info, GPUVAddr gpu_addr) {
    if (SparseTilesModeOf(device) == SparseTilesMode::None || info.type != ImageType::e2D || info.resources.layers != 1 || info.num_samples != 1 ||
        info.size.depth != 1 || info.block.width != 0 ||
        VideoCore::Surface::DefaultBlockWidth(info.format) != 1 ||
        VideoCore::Surface::DefaultBlockHeight(info.format) != 1 ||
        VideoCore::Surface::GetFormatType(info.format) != VideoCore::Surface::SurfaceType::ColorTexture) {
        return false;
    }
    const u64 size = VideoCommon::CalculateGuestSizeInBytes(info);
    return size >= (32U << 20) && Tegra::Nx2InSparseRegion(gpu_addr, size);
}

// Vulkan's standard sparse block shape for single-sampled 2D images (64 KiB blocks), in texel
// blocks, for a texel block of `block_bytes`. Only valid when the device reports
// residencyStandard2DBlockShape.
[[nodiscard]] bool StandardSparseBlockShape(const Device& device, u64 block_bytes,
                                            VkExtent3D& shape) {
    if (!device.GetPhysical().GetProperties().sparseProperties.residencyStandard2DBlockShape) {
        return false;
    }
    switch (block_bytes) {
    case 1:
        shape = {256, 256, 1};
        return true;
    case 2:
        shape = {256, 128, 1};
        return true;
    case 4:
        shape = {128, 128, 1};
        return true;
    case 8:
        shape = {128, 64, 1};
        return true;
    case 16:
        shape = {64, 64, 1};
        return true;
    default:
        return false;
    }
}

// The most device memory one SparseLayers image binds: 768 MiB, 384 MiB on GPUs with less than
// 7 GiB (title 1's BC6H arrays are 85 MB a layer).
[[nodiscard]] VkDeviceSize SparseLayersCap(const Device& device) {
    return device.GetDeviceLocalMemory() < (u64{7} << 30) ? (VkDeviceSize{384} << 20)
                                                           : (VkDeviceSize{768} << 20);
}

// The host format of a huge ASTC array or of ASTC with uneven block mips: the GPU decoder's RGBA8
// (sRGB kept for sampling).
[[nodiscard]] std::optional<VkFormat> HugeAstcHostFormat(const Device& device, const ImageInfo& info) {
    if (!IsHugeAstcArray(device, info) && !IsUnevenMipRgba8Astc(device, info)) {
        return std::nullopt;
    }
    return VideoCore::Surface::IsPixelFormatSRGB(info.format) ? VK_FORMAT_A8B8G8R8_SRGB_PACK32
                                                              : VK_FORMAT_A8B8G8R8_UNORM_PACK32;
}

constexpr std::array<VkFormat, 2> HugeAstcViewFormats{VK_FORMAT_A8B8G8R8_UNORM_PACK32,
                                                       VK_FORMAT_A8B8G8R8_SRGB_PACK32};

// Opaque ASTC (ImageInfo::astc_opaque) re-compressed to BC1 instead of BC3.
[[nodiscard]] bool IsOpaqueBc1Astc(const Device& device, const ImageInfo& info) {
    return info.astc_opaque && IsPixelFormatASTC(info.format) && !IsHugeAstcArray(device, info) &&
           !IsUnevenMipRgba8Astc(device, info);
}

constexpr std::array<VkFormat, 2> OpaqueAstcViewFormats{VK_FORMAT_BC1_RGBA_UNORM_BLOCK,
                                                         VK_FORMAT_BC1_RGBA_SRGB_BLOCK};

[[nodiscard]] std::optional<VkFormat> AstcHostFormat(const Device& device, const ImageInfo& info) {
    if (IsOpaqueBc1Astc(device, info)) {
        return VideoCore::Surface::IsPixelFormatSRGB(info.format) ? VK_FORMAT_BC1_RGBA_SRGB_BLOCK
                                                                  : VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    }
    return HugeAstcHostFormat(device, info);
}

// Finished fallback decode images wait for the next texture of their shape, up to this much memory.
constexpr u64 MaxFreeTranscodeBytes = u64{64} << 20;

// ASTC that the GPU decodes and re-compresses to BC1/BC3 itself (TranscodeAstcToBcn): no CPU
// decode, so streamed textures are ready the frame they are first used instead of seconds later.
[[nodiscard]] bool WillUseGpuBcnTranscode(const Device& device, const ImageInfo& info) {
    if (!IsPixelFormatASTC(info.format) || device.IsOptimalAstcSupported() ||
        IsHugeAstcArray(device, info) || IsUnevenMipRgba8Astc(device, info) ||
        info.type != ImageType::e2D || info.size.depth != 1) {
        return false;
    }
    return Settings::values.accelerate_astc.GetValue() == Settings::AstcDecodeMode::Gpu &&
           Settings::GetAstcRecompression() != Settings::AstcRecompression::Uncompressed;
}

[[nodiscard]] bool WillUseAcceleratedAstcDecode(const Device& device, const ImageInfo& info) {
    if (!IsPixelFormatASTC(info.format) || device.IsOptimalAstcSupported()) {
        return false;
    }
    if (IsHugeAstcArray(device, info) || IsUnevenMipRgba8Astc(device, info)) {
        return true;
    }
    if (Settings::values.accelerate_astc.GetValue() != Settings::AstcDecodeMode::Gpu) {
        return false;
    }
    return Settings::GetAstcRecompression() == Settings::AstcRecompression::Uncompressed &&
           info.size.depth == 1;
}

// The most a trimmed ASTC array keeps on the host: 512 MiB, 256 MiB on GPUs with less than 7 GiB
// (title 1's two terrain arrays took 724 MiB of a 6 GB card next to ~1.2 GB of other sparse terrain
// textures). EDEN_NX2_ASTC_ARRAY_MIB=<MiB> sets it.
[[nodiscard]] u64 TrimmedAstcArrayLimit(const Device& device) {
    static const u64 forced = [] {
        const char* value = std::getenv("EDEN_NX2_ASTC_ARRAY_MIB");
        return value != nullptr ? std::strtoull(value, nullptr, 10) << 20 : 0ULL;
    }();
    if (forced != 0) {
        return forced;
    }
    return device.GetDeviceLocalMemory() < (u64{7} << 30) ? (u64{256} << 20) : (u64{512} << 20);
}

// The host shape of an image whose decoded copy would not fit in VRAM: a GPU-decoded ASTC array
// over 1 GiB as RGBA8 (title 1's 8192x8192x68 ASTC 8x8 virtual textures are 24 GB each) keeps only
// its mip levels from `level_offset` on, so host mip 0 is guest mip `level_offset`. Normalized
// coordinates and derivative LOD still address it correctly; explicit LODs sample one level lower.
[[nodiscard]] ImageInfo TrimmedHostInfo(const Device& device, const ImageInfo& info, u32& level_offset) {
    level_offset = 0;
    if (!WillUseAcceleratedAstcDecode(device, info) || info.type != ImageType::e2D) {
        return info;
    }
    const auto decoded_bytes = [&](u32 skip) {
        u64 bytes = 0;
        for (s32 level = static_cast<s32>(skip); level < static_cast<s32>(HostMipCount(info));
             ++level) {
            bytes += u64{(std::max)(info.size.width >> level, 1U)} *
                     (std::max)(info.size.height >> level, 1U) * 4;
        }
        return bytes * info.resources.layers;
    };
    if (decoded_bytes(0) <= (u64{1} << 30)) {
        return info;
    }
    const u64 limit = TrimmedAstcArrayLimit(device);
    while (level_offset + 1 < static_cast<u32>(HostMipCount(info)) &&
           decoded_bytes(level_offset) > limit) {
        ++level_offset;
    }
    ImageInfo host = info;
    host.size.width = (std::max)(info.size.width >> level_offset, 1U);
    host.size.height = (std::max)(info.size.height >> level_offset, 1U);
    host.resources.levels -= static_cast<s32>(level_offset);
    LOG_WARNING(Render_Vulkan, "{}x{}x{} ASTC image would be {} MiB decoded; keeping mip levels {}+ ({}x{})",
                info.size.width, info.size.height, info.resources.layers, decoded_bytes(0) >> 20,
                level_offset, host.size.width, host.size.height);
    return host;
}

[[nodiscard]] bool IsCubeCompatible(const Device& device, const ImageInfo& info) {
    return info.type == ImageType::e2D && info.resources.layers >= 6 &&
           info.size.width == info.size.height && !device.HasBrokenCubeImageCompatibility();
}

[[nodiscard]] std::optional<VideoCommon::DepthImageReuseKey> DepthImageKey(const ImageInfo& info) {
    if (!info.native_tiling || info.is_sparse || info.type != ImageType::e2D ||
        info.format != PixelFormat::D32_FLOAT || info.num_samples != 1 ||
        info.resources.levels != 1 || info.resources.layers < 2 || info.resources.layers > 4 ||
        info.size.width == 0 || info.size.height == 0 || info.size.depth != 1) {
        return std::nullopt;
    }
    return VideoCommon::DepthImageReuseKey{info.size.width, info.size.height,
                                           static_cast<u32>(info.resources.layers)};
}

[[nodiscard]] VkImageCreateInfo MakeImageCreateInfo(const Device& device, const ImageInfo& info,
                                                    std::optional<VkFormat> format_override = {}) {
    auto format_info =
        MaxwellToVK::SurfaceFormat(device, FormatType::Optimal, false, info.format);
    if (format_override) {
        format_info.format = *format_override;
        format_info.attachable = false;
        format_info.storage = true;
    }
    VkImageCreateFlags flags{};
    if (IsCubeCompatible(device, info)) {
        flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    }
    if (info.type == ImageType::e3D) {
        flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    }
    const auto [samples_x, samples_y] = VideoCommon::SamplesLog2(info.num_samples);
    const bool allow_storage =
        info.num_samples == 1 || device.IsStorageImageMultisampleSupported();
    if (HostMipCount(info) < static_cast<u32>(info.resources.levels)) {
        static std::atomic<u32> reported{};
        if (reported.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_WARNING(Render_Vulkan,
                        "Host mip limit: {}x{}x{} requested={} host={}; guest layout retained",
                        info.size.width, info.size.height, info.size.depth, info.resources.levels,
                        HostMipCount(info));
        }
    }
    return VkImageCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = flags,
        .imageType = ConvertImageType(info.type),
        .format = format_info.format,
        .extent{
            .width = info.size.width >> samples_x,
            .height = info.size.height >> samples_y,
            .depth = info.size.depth,
        },
        .mipLevels = static_cast<u32>(HostMipCount(info)),
        .arrayLayers = static_cast<u32>(info.resources.layers),
        .samples = ConvertSampleCount(info.num_samples),
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = ImageUsageFlags(format_info, info.format, allow_storage),
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
}

[[nodiscard]] VkImageCreateInfo MakeMsaaScratchImageCreateInfo(const Device& device,
                                                               const ImageInfo& info,
                                                               VkImageUsageFlags usage) {
    ImageInfo temp_info = info;
    temp_info.num_samples = 1;
    VkImageCreateInfo image_ci = MakeImageCreateInfo(device, temp_info);
    image_ci.format =
        MaxwellToVK::SurfaceFormat(device, FormatType::Optimal, true, info.format).format;
    image_ci.usage = usage;
    return image_ci;
}

[[nodiscard]] VideoCommon::TransientImageReuseKey MakeTransientImageReuseKey(
    const Device& device, const ImageInfo& info, std::span<const VkFormat> view_formats) {
    if (info.is_sparse || info.type != ImageType::e2D || info.size.width == 0 ||
        info.size.height == 0 || info.size.depth != 1) {
        return {};
    }
    if (device.DisablesColorCompression() &&
        VideoCore::Surface::GetFormatType(info.format) ==
            VideoCore::Surface::SurfaceType::ColorTexture) {
        return {};
    }
    VkImageCreateInfo image_ci = MakeImageCreateInfo(device, info);
    u64 view_formats_hash = 0;
    if (view_formats.size() > 1) {
        image_ci.flags |=
            VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        const bool has_storage_compatible_view =
            std::any_of(view_formats.begin(), view_formats.end(), [&device](VkFormat view_format) {
                return device.IsFormatSupported(view_format, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT,
                                                FormatType::Optimal);
            });
        if (has_storage_compatible_view) {
            image_ci.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        }
        view_formats_hash = 14695981039346656037ULL ^ static_cast<u64>(view_formats.size());
        for (const VkFormat vf : view_formats) {
            view_formats_hash ^= static_cast<u64>(vf);
            view_formats_hash *= 1099511628211ULL;
        }
    }
    return VideoCommon::TransientImageReuseKey{
        .format = static_cast<u32>(image_ci.format),
        .width = image_ci.extent.width,
        .height = image_ci.extent.height,
        .layers = image_ci.arrayLayers,
        .levels = image_ci.mipLevels,
        .samples = static_cast<u32>(image_ci.samples),
        .flags = static_cast<u32>(image_ci.flags),
        .usage = static_cast<u32>(image_ci.usage),
        .view_formats_hash = view_formats_hash,
    };
}

// EDEN_NX2_IMAGE_POOL=1: the host images of destroyed cache images (the texture cache sentenced
// them until the host GPU was done) are kept for a few seconds, and a new image with the same
// create info takes one instead of a new VkImage and allocation. Ocarina of Time puts each frame's
// render targets at shifting offsets of a transient heap: while the camera moves, about 80 a second
// are made and collected again, with a handful of shapes. A taken image starts with an undefined
// layout and its previous user's contents; where its first use defines none of it, the texture
// cache gives it zeros (DefineRecycledContents). EDEN_NX2_IMAGE_POOL_MIB caps retained allocation
// bytes including deferred frees (initially 256 MiB, maximum 1024 MiB).
[[nodiscard]] bool ImagePoolEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_IMAGE_POOL");
        return value != nullptr && value[0] == '1';
    }();
    return enabled;
}

using ImagePool = VideoCommon::ImagePool<vk::Image, ImagePoolKey>;

/// The pool, made on first use (only with EDEN_NX2_IMAGE_POOL: every caller checks
/// ImagePoolEnabled first) and kept for the process. Null for good if it could not be made: every
/// caller then goes on as without the pool. Made once under the function-local static's own guard,
/// so threads that reach it together wait for one another. It logs nothing: a log line allocates
/// too, in a noexcept backend, and would end the process in just the state that left no pool.
/// TextureCacheRuntime::TickFrame logs its absence, once.
[[nodiscard]] ImagePool* GetImagePool() noexcept {
    static ImagePool* const pool = []() noexcept {
        const char* value = std::getenv("EDEN_NX2_IMAGE_POOL_MIB");
        const u64 mib = value != nullptr ? std::strtoull(value, nullptr, 10) : 0;
        const u64 fixed_cap = (std::min)(mib, ImagePool::MaxPoolBytes >> 20) << 20;
        static std::optional<ImagePool> storage;
        return VideoCommon::TryMakePool(storage, fixed_cap);
    }();
    return pool;
}

[[nodiscard]] vk::Image MakeImage(const Device& device, const MemoryAllocator& allocator,
                                  const ImageInfo& info, std::span<const VkFormat> view_formats,
                                  std::optional<VkFormat> format_override = {},
                                  bool unbacked = false, bool aliased = false,
                                  bool may_fail = false, ImagePoolKey* pool_key = nullptr,
                                  bool* taken = nullptr, bool may_take = true) {
    if (taken != nullptr) {
        // Each make says whether its own image came from the pool.
        *taken = false;
    }
    if (pool_key != nullptr) {
        // The caller may make several images in turn: a key left from an earlier one must not
        // describe this one.
        *pool_key = {};
    }
    if (info.type == ImageType::Buffer) {
        return vk::Image{};
    }
    VkImageCreateInfo image_ci = MakeImageCreateInfo(device, info, format_override);
    const VkImageFormatListCreateInfo image_format_list = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
        .pNext = nullptr,
        .viewFormatCount = static_cast<u32>(view_formats.size()),
        .pViewFormats = view_formats.data(),
    };
    if (view_formats.size() > 1) {
        image_ci.flags |=
            VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;

        const bool has_storage_compatible_view =
            std::any_of(view_formats.begin(), view_formats.end(), [&device](VkFormat view_format) {
                return device.IsFormatSupported(view_format, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT,
                                                FormatType::Optimal);
            });
        if (has_storage_compatible_view) {
            image_ci.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        }

        if (device.IsKhrImageFormatListSupported()) {
            image_ci.pNext = &image_format_list;
        }
    }
    VkImageCompressionControlEXT compression_control{
        .sType = VK_STRUCTURE_TYPE_IMAGE_COMPRESSION_CONTROL_EXT,
        .pNext = image_ci.pNext,
        .flags = VK_IMAGE_COMPRESSION_DISABLED_EXT,
        .compressionControlPlaneCount = 0,
        .pFixedRateFlags = nullptr,
    };
    // Depth keeps its compression: disabling it would also drop HTILE (HiZ).
    if (device.DisablesColorCompression() &&
        VideoCore::Surface::GetFormatType(info.format) ==
            VideoCore::Surface::SurfaceType::ColorTexture) {
        image_ci.pNext = &compression_control;
    }
    if (unbacked) {
        if (vk::Image image = allocator.CreateUnbackedImage(image_ci, aliased)) {
            return image;
        }
    }
    const bool poolable = pool_key != nullptr && ImagePoolEnabled() && !format_override &&
                          info.format != PixelFormat::Invalid &&
                          (info.format != PixelFormat::S8_UINT || image_ci.format == VK_FORMAT_S8_UINT) &&
                          VideoCore::Surface::DefaultBlockWidth(info.format) == 1 &&
                          VideoCore::Surface::DefaultBlockHeight(info.format) == 1;
    ImagePool* const pool = poolable ? GetImagePool() : nullptr;
    if (pool != nullptr) {
        u64 formats = view_formats.size();
        for (const VkFormat format : view_formats) {
            formats = formats * 1000003ULL ^ static_cast<u64>(format);
        }
        *pool_key = ImagePoolKey{
            .valid = true,
            .compression_disabled = image_ci.pNext == &compression_control,
            .flags = image_ci.flags,
            .type = image_ci.imageType,
            .format = image_ci.format,
            .width = image_ci.extent.width,
            .height = image_ci.extent.height,
            .depth = image_ci.extent.depth,
            .levels = image_ci.mipLevels,
            .layers = image_ci.arrayLayers,
            .samples = image_ci.samples,
            .tiling = image_ci.tiling,
            .usage = image_ci.usage,
            .view_formats = formats,
        };
        if (vk::Image image = may_take ? pool->Take(*pool_key) : vk::Image{}) {
            if (taken != nullptr) {
                *taken = true;
            }
            return image;
        }
    }
    return may_fail ? allocator.TryCreateImage(image_ci) : allocator.CreateImage(image_ci);
}

[[nodiscard]] vk::ImageView MakeStorageView(const vk::Device& device, u32 level, VkImage image,
                                            VkFormat format, u32 base_layer = 0,
                                            u32 layer_count = VK_REMAINING_ARRAY_LAYERS) {
    static constexpr VkImageViewUsageCreateInfo storage_image_view_usage_create_info{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
        .pNext = nullptr,
        .usage = VK_IMAGE_USAGE_STORAGE_BIT,
    };
    return device.CreateImageView(VkImageViewCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = &storage_image_view_usage_create_info,
        .flags = 0,
        .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY,
        .format = format,
        .components{
            .r = VK_COMPONENT_SWIZZLE_IDENTITY,
            .g = VK_COMPONENT_SWIZZLE_IDENTITY,
            .b = VK_COMPONENT_SWIZZLE_IDENTITY,
            .a = VK_COMPONENT_SWIZZLE_IDENTITY,
        },
        .subresourceRange{
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = level,
            .levelCount = 1,
            .baseArrayLayer = base_layer,
            .layerCount = layer_count,
        },
    });
}

[[nodiscard]] VkImageAspectFlags ImageAspectMask(PixelFormat format) {
    switch (VideoCore::Surface::GetFormatType(format)) {
    case VideoCore::Surface::SurfaceType::ColorTexture:
        return VK_IMAGE_ASPECT_COLOR_BIT;
    case VideoCore::Surface::SurfaceType::Depth:
        return VK_IMAGE_ASPECT_DEPTH_BIT;
    case VideoCore::Surface::SurfaceType::Stencil:
        return VK_IMAGE_ASPECT_STENCIL_BIT;
    case VideoCore::Surface::SurfaceType::DepthStencil:
        return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    default:
        ASSERT_MSG(false, "Invalid surface type");
        return VkImageAspectFlags{};
    }
}

[[nodiscard]] bool IsLdrAstcFormat(VkFormat format) {
    return format >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && format <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK;
}

[[nodiscard]] VkImageAspectFlags ImageViewAspectMask(const VideoCommon::ImageViewInfo& info) {
    if (info.IsRenderTarget()) {
        return ImageAspectMask(info.format);
    }
    bool any_r =
        std::ranges::any_of(info.Swizzle(), [](SwizzleSource s) { return s == SwizzleSource::R; });
    switch (info.format) {
    case PixelFormat::D24_UNORM_S8_UINT:
    case PixelFormat::D32_FLOAT_S8_UINT:
        // R = depth, G = stencil
        return any_r ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT;
    case PixelFormat::S8_UINT_D24_UNORM:
        // R = stencil, G = depth
        return any_r ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
    case PixelFormat::D16_UNORM:
    case PixelFormat::D32_FLOAT:
    case PixelFormat::X8_D24_UNORM:
        return VK_IMAGE_ASPECT_DEPTH_BIT;
    case PixelFormat::S8_UINT:
        return VK_IMAGE_ASPECT_STENCIL_BIT;
    default:
        return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

[[nodiscard]] VkComponentSwizzle ComponentSwizzle(SwizzleSource swizzle) {
    switch (swizzle) {
    case SwizzleSource::Zero:
        return VK_COMPONENT_SWIZZLE_ZERO;
    case SwizzleSource::R:
        return VK_COMPONENT_SWIZZLE_R;
    case SwizzleSource::G:
        return VK_COMPONENT_SWIZZLE_G;
    case SwizzleSource::B:
        return VK_COMPONENT_SWIZZLE_B;
    case SwizzleSource::A:
        return VK_COMPONENT_SWIZZLE_A;
    case SwizzleSource::OneFloat:
    case SwizzleSource::OneInt:
        return VK_COMPONENT_SWIZZLE_ONE;
    }
    ASSERT_MSG(false, "Invalid swizzle={}", swizzle);
    return VK_COMPONENT_SWIZZLE_ZERO;
}

void SanitizeDepthStencilSwizzle(std::array<SwizzleSource, 4>& swizzle,
                                 bool supports_depth_stencil_swizzle_one) {
    if (supports_depth_stencil_swizzle_one) {
        return;
    }
    std::replace_if(swizzle.begin(), swizzle.end(),
                    [](SwizzleSource value) {
                        return value == SwizzleSource::OneFloat ||
                               value == SwizzleSource::OneInt;
                    },
                    SwizzleSource::Zero);
}

[[nodiscard]] VkImageViewType ImageViewType(Shader::TextureType type) {
    switch (type) {
    case Shader::TextureType::Color1D:
        return VK_IMAGE_VIEW_TYPE_1D;
    case Shader::TextureType::Color2D:
    case Shader::TextureType::Color2DRect:
        return VK_IMAGE_VIEW_TYPE_2D;
    case Shader::TextureType::ColorCube:
        return VK_IMAGE_VIEW_TYPE_CUBE;
    case Shader::TextureType::Color3D:
        return VK_IMAGE_VIEW_TYPE_3D;
    case Shader::TextureType::ColorArray1D:
        return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    case Shader::TextureType::ColorArray2D:
        return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case Shader::TextureType::ColorArrayCube:
        return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    case Shader::TextureType::Buffer:
        ASSERT_MSG(false, "Texture buffers can't be image views");
        return VK_IMAGE_VIEW_TYPE_1D;
    }
    ASSERT_MSG(false, "Invalid image view type={}", type);
    return VK_IMAGE_VIEW_TYPE_2D;
}

[[nodiscard]] VkImageViewType ImageViewType(VideoCommon::ImageViewType type) {
    switch (type) {
    case VideoCommon::ImageViewType::e1D:
        return VK_IMAGE_VIEW_TYPE_1D;
    case VideoCommon::ImageViewType::e2D:
    case VideoCommon::ImageViewType::Rect:
        return VK_IMAGE_VIEW_TYPE_2D;
    case VideoCommon::ImageViewType::Cube:
        return VK_IMAGE_VIEW_TYPE_CUBE;
    case VideoCommon::ImageViewType::e3D:
        return VK_IMAGE_VIEW_TYPE_3D;
    case VideoCommon::ImageViewType::e1DArray:
        return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    case VideoCommon::ImageViewType::e2DArray:
        return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case VideoCommon::ImageViewType::CubeArray:
        return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    case VideoCommon::ImageViewType::Buffer:
        ASSERT_MSG(false, "Texture buffers can't be image views");
        return VK_IMAGE_VIEW_TYPE_1D;
    }
    ASSERT_MSG(false, "Invalid image view type={}", type);
    return VK_IMAGE_VIEW_TYPE_2D;
}

[[nodiscard]] VkImageSubresourceLayers MakeImageSubresourceLayers(
    VideoCommon::SubresourceLayers subresource, VkImageAspectFlags aspect_mask) {
    return VkImageSubresourceLayers{
        .aspectMask = aspect_mask,
        .mipLevel = static_cast<u32>(subresource.base_level),
        .baseArrayLayer = static_cast<u32>(subresource.base_layer),
        .layerCount = static_cast<u32>(subresource.num_layers),
    };
}

[[nodiscard]] VkOffset3D MakeOffset3D(VideoCommon::Offset3D offset3d) {
    return VkOffset3D{
        .x = offset3d.x,
        .y = offset3d.y,
        .z = offset3d.z,
    };
}

[[nodiscard]] VkExtent3D MakeExtent3D(VideoCommon::Extent3D extent3d) {
    return VkExtent3D{
        .width = static_cast<u32>(extent3d.width),
        .height = static_cast<u32>(extent3d.height),
        .depth = static_cast<u32>(extent3d.depth),
    };
}

[[nodiscard]] VkImageCopy MakeImageCopy(const VideoCommon::ImageCopy& copy,
                                        VkImageAspectFlags aspect_mask) noexcept {
    return VkImageCopy{
        .srcSubresource = MakeImageSubresourceLayers(copy.src_subresource, aspect_mask),
        .srcOffset = MakeOffset3D(copy.src_offset),
        .dstSubresource = MakeImageSubresourceLayers(copy.dst_subresource, aspect_mask),
        .dstOffset = MakeOffset3D(copy.dst_offset),
        .extent = MakeExtent3D(copy.extent),
    };
}

[[nodiscard]] VkBufferImageCopy MakeBufferImageCopy(const VideoCommon::ImageCopy& copy, bool is_src,
                                                    VkImageAspectFlags aspect_mask) noexcept {
    return VkBufferImageCopy{
        .bufferOffset = 0,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource = MakeImageSubresourceLayers(
            is_src ? copy.src_subresource : copy.dst_subresource, aspect_mask),
        .imageOffset = MakeOffset3D(is_src ? copy.src_offset : copy.dst_offset),
        .imageExtent = MakeExtent3D(copy.extent),
    };
}

[[maybe_unused]] [[nodiscard]] boost::container::small_vector<VkBufferCopy, 16>
TransformBufferCopies(std::span<const VideoCommon::BufferCopy> copies, size_t buffer_offset) {
    boost::container::small_vector<VkBufferCopy, 16> result(copies.size());
    std::ranges::transform(
        copies, result.begin(), [buffer_offset](const VideoCommon::BufferCopy& copy) {
            return VkBufferCopy{
                .srcOffset = static_cast<VkDeviceSize>(copy.src_offset + buffer_offset),
                .dstOffset = static_cast<VkDeviceSize>(copy.dst_offset),
                .size = static_cast<VkDeviceSize>(copy.size),
            };
        });
    return result;
}

[[nodiscard]] boost::container::small_vector<VkBufferImageCopy, 16> TransformBufferImageCopies(
    std::span<const BufferImageCopy> copies, size_t buffer_offset, VkImageAspectFlags aspect_mask) {
    struct Maker {
        VkBufferImageCopy operator()(const BufferImageCopy& copy) const {
            return VkBufferImageCopy{
                .bufferOffset = copy.buffer_offset + buffer_offset,
                .bufferRowLength = copy.buffer_row_length,
                .bufferImageHeight = copy.buffer_image_height,
                .imageSubresource =
                    {
                        .aspectMask = aspect_mask,
                        .mipLevel = static_cast<u32>(copy.image_subresource.base_level),
                        .baseArrayLayer = static_cast<u32>(copy.image_subresource.base_layer),
                        .layerCount = static_cast<u32>(copy.image_subresource.num_layers),
                    },
                .imageOffset =
                    {
                        .x = copy.image_offset.x,
                        .y = copy.image_offset.y,
                        .z = copy.image_offset.z,
                    },
                .imageExtent =
                    {
                        .width = copy.image_extent.width,
                        .height = copy.image_extent.height,
                        .depth = copy.image_extent.depth,
                    },
            };
        }
        size_t buffer_offset;
        VkImageAspectFlags aspect_mask;
    };
    if (aspect_mask == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
        boost::container::small_vector<VkBufferImageCopy, 16> result(copies.size() * 2);
        std::ranges::transform(copies, result.begin(),
                               Maker{buffer_offset, VK_IMAGE_ASPECT_DEPTH_BIT});
        std::ranges::transform(copies, result.begin() + copies.size(),
                               Maker{buffer_offset, VK_IMAGE_ASPECT_STENCIL_BIT});
        return result;
    } else {
        boost::container::small_vector<VkBufferImageCopy, 16> result(copies.size());
        std::ranges::transform(copies, result.begin(), Maker{buffer_offset, aspect_mask});
        return result;
    }
}

[[nodiscard]] VkImageSubresourceRange MakeSubresourceRange(VkImageAspectFlags aspect_mask,
                                                           const SubresourceRange& range) {
    return VkImageSubresourceRange{
        .aspectMask = aspect_mask,
        .baseMipLevel = static_cast<u32>(range.base.level),
        .levelCount = static_cast<u32>(range.extent.levels),
        .baseArrayLayer = static_cast<u32>(range.base.layer),
        .layerCount = static_cast<u32>(range.extent.layers),
    };
}

// A guest view's levels on a host image that keeps only levels >= host_level_offset.
[[nodiscard]] SubresourceRange HostRange(const Image& image, SubresourceRange range) {
    const s32 skip = static_cast<s32>(image.host_level_offset);
    const s32 host_levels = static_cast<s32>(HostMipCount(image.info)) - skip;
    const auto limited = VideoCommon::LimitHostMipRange(
        range.base.level - skip, range.extent.levels, static_cast<u32>(host_levels));
    range.base.level = limited.base;
    range.extent.levels = limited.count;
    return range;
}

[[nodiscard]] VkImageSubresourceRange MakeSubresourceRange(const ImageView* image_view) {
    SubresourceRange range = image_view->range;
    if (True(image_view->flags & VideoCommon::ImageViewFlagBits::Slice)) {
        // Slice image views always affect a single layer, but their subresource range corresponds
        // to the slice. Override the value to affect a single layer.
        range.base.layer = 0;
        range.extent.layers = 1;
    }
    return MakeSubresourceRange(ImageAspectMask(image_view->format), range);
}

[[nodiscard]] VkImageSubresourceLayers MakeSubresourceLayers(const ImageView* image_view) {
    return VkImageSubresourceLayers{
        .aspectMask = ImageAspectMask(image_view->format),
        .mipLevel = static_cast<u32>(image_view->range.base.level),
        .baseArrayLayer = static_cast<u32>(image_view->range.base.layer),
        .layerCount = static_cast<u32>(image_view->range.extent.layers),
    };
}

[[nodiscard]] SwizzleSource ConvertGreenRed(SwizzleSource value) {
    switch (value) {
    case SwizzleSource::G:
        return SwizzleSource::R;
    default:
        return value;
    }
}

[[nodiscard]] SwizzleSource SwapBlueRed(SwizzleSource value) {
    switch (value) {
    case SwizzleSource::R:
        return SwizzleSource::B;
    case SwizzleSource::B:
        return SwizzleSource::R;
    default:
        return value;
    }
}

[[nodiscard]] SwizzleSource SwapGreenRed(SwizzleSource value) {
    switch (value) {
    case SwizzleSource::R:
        return SwizzleSource::G;
    case SwizzleSource::G:
        return SwizzleSource::R;
    default:
        return value;
    }
}

[[nodiscard]] SwizzleSource SwapSpecial(SwizzleSource value) {
    switch (value) {
    case SwizzleSource::A:
        return SwizzleSource::R;
    case SwizzleSource::R:
        return SwizzleSource::A;
    case SwizzleSource::G:
        return SwizzleSource::B;
    case SwizzleSource::B:
        return SwizzleSource::G;
    default:
        return value;
    }
}
struct RangedBarrierRange {
    u32 min_mip = (std::numeric_limits<u32>::max)();
    u32 max_mip = (std::numeric_limits<u32>::min)();
    u32 min_layer = (std::numeric_limits<u32>::max)();
    u32 max_layer = (std::numeric_limits<u32>::min)();

    void AddLayers(const VkImageSubresourceLayers& layers) {
        min_mip = (std::min)(min_mip, layers.mipLevel);
        max_mip = (std::max)(max_mip, layers.mipLevel + 1);
        min_layer = (std::min)(min_layer, layers.baseArrayLayer);
        max_layer = (std::max)(max_layer, layers.baseArrayLayer + layers.layerCount);
    }

    VkImageSubresourceRange SubresourceRange(VkImageAspectFlags aspect_mask) const noexcept {
        return VkImageSubresourceRange{
            .aspectMask = aspect_mask,
            .baseMipLevel = min_mip,
            .levelCount = max_mip - min_mip,
            .baseArrayLayer = min_layer,
            .layerCount = max_layer - min_layer,
        };
    }
};
void CopyBufferToImage(vk::CommandBuffer cmdbuf, VkBuffer src_buffer, VkImage image,
                       VkImageAspectFlags aspect_mask, bool is_initialized,
                       std::span<const VkBufferImageCopy> copies) {
    static constexpr VkAccessFlags WRITE_ACCESS_FLAGS =
        VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    static constexpr VkAccessFlags READ_ACCESS_FLAGS =
        VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;

    //  Compute exact mip/layer range being written to
    RangedBarrierRange range;
    for (const auto& region : copies) {
        range.AddLayers(region.imageSubresource);
    }
    const VkImageSubresourceRange subresource_range = range.SubresourceRange(aspect_mask);

    const VkImageMemoryBarrier read_barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = WRITE_ACCESS_FLAGS,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = is_initialized ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = subresource_range,
    };

    const VkImageMemoryBarrier write_barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = WRITE_ACCESS_FLAGS | READ_ACCESS_FLAGS,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = subresource_range,
    };

    cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, read_barrier);
    cmdbuf.CopyBufferToImage(src_buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, copies);
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                           vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, 0, write_barrier);
}

[[nodiscard]] VkImageBlit MakeImageBlit(const Region2D& dst_region, const Region2D& src_region,
                                        const VkImageSubresourceLayers& dst_layers,
                                        const VkImageSubresourceLayers& src_layers) {
    return VkImageBlit{
        .srcSubresource = src_layers,
        .srcOffsets =
            {
                {
                    .x = src_region.start.x,
                    .y = src_region.start.y,
                    .z = 0,
                },
                {
                    .x = src_region.end.x,
                    .y = src_region.end.y,
                    .z = 1,
                },
            },
        .dstSubresource = dst_layers,
        .dstOffsets =
            {
                {
                    .x = dst_region.start.x,
                    .y = dst_region.start.y,
                    .z = 0,
                },
                {
                    .x = dst_region.end.x,
                    .y = dst_region.end.y,
                    .z = 1,
                },
            },
    };
}

[[nodiscard]] bool HaveSameExtent(const Region2D& dst_region, const Region2D& src_region) {
    return dst_region.end.x - dst_region.start.x == src_region.end.x - src_region.start.x &&
           dst_region.end.y - dst_region.start.y == src_region.end.y - src_region.start.y;
}

[[nodiscard]] VkImageResolve MakeImageResolve(const Region2D& dst_region,
                                              const Region2D& src_region,
                                              const VkImageSubresourceLayers& dst_layers,
                                              const VkImageSubresourceLayers& src_layers) {
    return VkImageResolve{
        .srcSubresource = src_layers,
        .srcOffset =
            {
                .x = src_region.start.x,
                .y = src_region.start.y,
                .z = 0,
            },
        .dstSubresource = dst_layers,
        .dstOffset =
            {
                .x = dst_region.start.x,
                .y = dst_region.start.y,
                .z = 0,
            },
        .extent =
            {
                .width = static_cast<u32>(dst_region.end.x - dst_region.start.x),
                .height = static_cast<u32>(dst_region.end.y - dst_region.start.y),
                .depth = 1,
            },
    };
}

void TryTransformSwizzleIfNeeded(PixelFormat format, std::array<SwizzleSource, 4>& swizzle,
                                 bool emulate_bgr565, bool emulate_a4b4g4r4) {
    switch (format) {
    case PixelFormat::A1B5G5R5_UNORM:
        std::ranges::transform(swizzle, swizzle.begin(), SwapBlueRed);
        break;
    case PixelFormat::B5G6R5_UNORM:
        if (emulate_bgr565) {
            std::ranges::transform(swizzle, swizzle.begin(), SwapBlueRed);
        }
        break;
    case PixelFormat::A5B5G5R1_UNORM:
        std::ranges::transform(swizzle, swizzle.begin(), SwapSpecial);
        break;
    case PixelFormat::G4R4_UNORM:
        std::ranges::transform(swizzle, swizzle.begin(), SwapGreenRed);
        break;
    case PixelFormat::A4B4G4R4_UNORM:
        if (emulate_a4b4g4r4) {
            std::ranges::reverse(swizzle);
        }
        break;
    default:
        break;
    }
}



/// SPIR-V's Rgba8 family takes R8G8B8A8 views (the Vulkan formats it is compatible with), where
/// the cache keeps A8B8G8R8 images.
[[nodiscard]] std::optional<VkFormat> TypelessReadViewFormat(VkFormat host_format) {
    switch (host_format) {
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
        return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_A8B8G8R8_SNORM_PACK32:
        return VK_FORMAT_R8G8B8A8_SNORM;
    case VK_FORMAT_A8B8G8R8_UINT_PACK32:
        return VK_FORMAT_R8G8B8A8_UINT;
    case VK_FORMAT_A8B8G8R8_SINT_PACK32:
        return VK_FORMAT_R8G8B8A8_SINT;
    default:
        return std::nullopt;
    }
}

[[nodiscard]] VkFormat Format(Shader::ImageFormat format) {
    switch (format) {
    case Shader::ImageFormat::Typeless:
        break;
    case Shader::ImageFormat::R8_SINT:
        return VK_FORMAT_R8_SINT;
    case Shader::ImageFormat::R8_UINT:
        return VK_FORMAT_R8_UINT;
    case Shader::ImageFormat::R16_UINT:
        return VK_FORMAT_R16_UINT;
    case Shader::ImageFormat::R16_SINT:
        return VK_FORMAT_R16_SINT;
    case Shader::ImageFormat::R32_UINT:
        return VK_FORMAT_R32_UINT;
    case Shader::ImageFormat::R32G32_UINT:
        return VK_FORMAT_R32G32_UINT;
    case Shader::ImageFormat::R32G32B32A32_UINT:
        return VK_FORMAT_R32G32B32A32_UINT;
    }
    ASSERT_MSG(false, "Invalid image format={}", format);
    return VK_FORMAT_R32_UINT;
}

void BlitScale(Scheduler& scheduler, VkImage src_image, VkImage dst_image, const ImageInfo& info,
               VkImageAspectFlags aspect_mask, const Settings::ResolutionScalingInfo& resolution,
               bool up_scaling = true) {
    const bool is_2d = info.type == ImageType::e2D;
    auto resources = info.resources;
    resources.levels = static_cast<s32>(HostMipCount(info));
    const VkExtent2D extent{
        .width = info.size.width,
        .height = info.size.height,
    };
    // Depth and integer formats must use NEAREST filter for blits.
    const bool is_color{aspect_mask == VK_IMAGE_ASPECT_COLOR_BIT};
    const bool is_bilinear{is_color && !IsPixelFormatInteger(info.format)};
    const VkFilter vk_filter = is_bilinear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;

    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([dst_image, src_image, extent, resources, aspect_mask, resolution, is_2d,
                      vk_filter, up_scaling](vk::CommandBuffer cmdbuf) {
        const u32 scaled_width = resolution.ScaleUp(extent.width);
        const u32 scaled_height = is_2d ? resolution.ScaleUp(extent.height) : extent.height;
        const VkOffset2D src_size{
            .x = static_cast<s32>(up_scaling ? extent.width : scaled_width),
            .y = static_cast<s32>(up_scaling ? extent.height : scaled_height),
        };
        const VkOffset2D dst_size{
            .x = static_cast<s32>(up_scaling ? scaled_width : extent.width),
            .y = static_cast<s32>(up_scaling ? scaled_height : extent.height),
        };
        boost::container::small_vector<VkImageBlit, 4> regions;
        regions.reserve(resources.levels);
        for (s32 level = 0; level < resources.levels; level++) {
            regions.push_back({
                .srcSubresource{
                    .aspectMask = aspect_mask,
                    .mipLevel = static_cast<u32>(level),
                    .baseArrayLayer = 0,
                    .layerCount = static_cast<u32>(resources.layers),
                },
                .srcOffsets{
                    {
                        .x = 0,
                        .y = 0,
                        .z = 0,
                    },
                    {
                        .x = (std::max)(1, src_size.x >> level),
                        .y = (std::max)(1, src_size.y >> level),
                        .z = 1,
                    },
                },
                .dstSubresource{
                    .aspectMask = aspect_mask,
                    .mipLevel = static_cast<u32>(level),
                    .baseArrayLayer = 0,
                    .layerCount = static_cast<u32>(resources.layers),
                },
                .dstOffsets{
                    {
                        .x = 0,
                        .y = 0,
                        .z = 0,
                    },
                    {
                        .x = (std::max)(1, dst_size.x >> level),
                        .y = (std::max)(1, dst_size.y >> level),
                        .z = 1,
                    },
                },
            });
        }
        const VkImageSubresourceRange subresource_range{
            .aspectMask = aspect_mask,
            .baseMipLevel = 0,
            .levelCount = VK_REMAINING_MIP_LEVELS,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        };
        const std::array read_barriers{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange = subresource_range,
            },
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, // Discard contents
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange = subresource_range,
            },
        };
        const std::array write_barriers{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = 0,
                .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange = subresource_range,
            },
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange = subresource_range,
            },
        };
        cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       0, nullptr, nullptr, read_barriers);
        cmdbuf.BlitImage(src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst_image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, regions, vk_filter);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, vk::PIPELINE_STAGE_GRAPHICS_COMPUTE,
                       0, nullptr, nullptr, write_barriers);
    });
}

// Uncompressed ASTC needs more video memory than a Switch 2 title leaves under a 12 GiB budget
// (Mario Kart World filled a 16 GB card's 13.5 GB budget; a 12 GB card has ~11.2 GB): there the
// textures went unbacked (garbage) and the game crashed. Use BC3 for this session.
void UseBc3ForSwitch2OnSmallCards(const Device& device) {
    using namespace Common::Literals;
    if (!Settings::CurrentProgramIsSwitch2() || device.IsOptimalAstcSupported() ||
        Settings::GetAstcRecompression() != Settings::AstcRecompression::Uncompressed) {
        return;
    }
    const u64 budget = device.GetDeviceMemoryBudget();
    const u64 memory = budget != 0 ? budget : device.GetDeviceLocalMemory();
    const char* keep = std::getenv("EDEN_NX2_KEEP_ASTC");
    if (memory >= 20_GiB || (keep != nullptr && keep[0] == '1')) {
        return;
    }
    LOG_WARNING(Render_Vulkan,
                "Switch 2 program with a {} MiB video memory budget: ASTC textures are "
                "re-compressed to BC3 for this session (uncompressed ASTC needs a 20 GiB budget). "
                "Set EDEN_NX2_KEEP_ASTC=1 to keep them uncompressed",
                memory >> 20);
    Settings::SetAstcRecompressionOverride(Settings::AstcRecompression::Bc3);
}
} // Anonymous namespace

TextureCacheRuntime::TextureCacheRuntime(const Device& device_, Scheduler& scheduler_,
                                         MemoryAllocator& memory_allocator_,
                                         StagingBufferPool& staging_buffer_pool_,
                                         BlitImageHelper& blit_image_helper_,
                                         RenderPassCache& render_pass_cache_,
                                         DescriptorPool& descriptor_pool_,
                                         ComputePassDescriptorQueue& compute_pass_descriptor_queue_)
    : device{device_}, scheduler{scheduler_}, memory_allocator{memory_allocator_},
      staging_buffer_pool{staging_buffer_pool_}, blit_image_helper{blit_image_helper_},
      render_pass_cache{render_pass_cache_}, descriptor_pool{descriptor_pool_},
      compute_pass_descriptor_queue{compute_pass_descriptor_queue_},
      resolution{Settings::values.resolution_info} {
    // Before anything below reads astc_recompression (passes, view formats).
    UseBc3ForSwitch2OnSmallCards(device);
    memory_allocator.SetImageReclaimCallback([this] { return ReclaimTransientImages(); });
    // Huge ASTC arrays always decode on the GPU (IsHugeAstcArray), whatever the decode setting.
    if (Settings::values.accelerate_astc.GetValue() == Settings::AstcDecodeMode::Gpu ||
        !device.IsOptimalAstcSupported()) {
        astc_decoder_pass.emplace(device, scheduler, descriptor_pool, staging_buffer_pool,
                                  compute_pass_descriptor_queue, memory_allocator);
        if (Settings::GetAstcRecompression() != Settings::AstcRecompression::Uncompressed) {
            bc_encoder_pass.emplace(device, scheduler, descriptor_pool,
                                    compute_pass_descriptor_queue);
            const char* fused = std::getenv("EDEN_NX2_ASTC_FUSED");
            if (fused != nullptr && std::string_view{fused} == "1") {
                astc_bc_pass.emplace(device, scheduler, descriptor_pool,
                                     compute_pass_descriptor_queue);
            }
        }
    }
    if (!device.IsKhrImageFormatListSupported()) {
        return;
    }
    for (size_t index_a = 0; index_a < VideoCore::Surface::MaxPixelFormat; index_a++) {
        const auto image_format = static_cast<PixelFormat>(index_a);
        if (IsPixelFormatASTC(image_format) && !device.IsOptimalAstcSupported() &&
            Settings::GetAstcRecompression() == Settings::AstcRecompression::Uncompressed) {
            view_formats[index_a].push_back(VK_FORMAT_A8B8G8R8_UNORM_PACK32);
        }
        for (size_t index_b = 0; index_b < VideoCore::Surface::MaxPixelFormat; index_b++) {
            const auto view_format = static_cast<PixelFormat>(index_b);
            if (VideoCore::Surface::IsViewCompatible(image_format, view_format, false, true)) {
                const auto view_info =
                    MaxwellToVK::SurfaceFormat(device, FormatType::Optimal, true, view_format);
                view_formats[index_a].push_back(view_info.format);
                if (!device.IsFormatlessImageLoadSupported()) {
                    if (const auto read_format = TypelessReadViewFormat(view_info.format)) {
                        view_formats[index_a].push_back(*read_format);
                    }
                }
            }
        }
    }

    if (Settings::values.gpu_unswizzle_enabled.GetValue()) {
        bl3d_unswizzle_pass.emplace(device, scheduler, descriptor_pool,
                                   staging_buffer_pool, compute_pass_descriptor_queue);
    }
}

TextureCacheRuntime::~TextureCacheRuntime() {
    memory_allocator.SetImageReclaimCallback({});
    // The pool's images belong to this device: destroyed before it is. Neither getting the pool
    // nor Trim throws. With the pool on and never used, this makes it only to trim nothing:
    // telling whether it was made would take a second static.
    TrimImagePool(0);
}

void TextureCacheRuntime::Finish() {
    scheduler.Finish();
}

StagingBufferRef TextureCacheRuntime::UploadStagingBuffer(size_t size, bool deferred) {
    return staging_buffer_pool.Request(size, MemoryUsage::Upload, deferred);
}

StagingBufferRef TextureCacheRuntime::DownloadStagingBuffer(size_t size, bool deferred) {
    return staging_buffer_pool.Request(size, MemoryUsage::Download, deferred);
}

void TextureCacheRuntime::FreeDeferredStagingBuffer(StagingBufferRef& ref) {
    staging_buffer_pool.FreeDeferred(ref);
}

bool TextureCacheRuntime::ShouldReinterpret(Image& dst, Image& src) {
    if (VideoCore::Surface::GetFormatType(dst.info.format) ==
            VideoCore::Surface::SurfaceType::DepthStencil &&
        !device.IsExtShaderStencilExportSupported()) {
        return true;
    }

    if (VideoCore::Surface::GetFormatType(src.info.format) ==
            VideoCore::Surface::SurfaceType::DepthStencil &&
        !device.IsExtShaderStencilExportSupported()) {
        return true;
    }

    if (dst.info.format == PixelFormat::D32_FLOAT_S8_UINT ||
        src.info.format == PixelFormat::D32_FLOAT_S8_UINT) {
        return true;
    }
    return false;
}

VkBuffer TextureCacheRuntime::GetTemporaryBuffer(size_t needed_size) {
    const auto level = (8 * sizeof(size_t)) - std::countl_zero(needed_size - 1ULL);
    if (buffers[level]) {
        return *buffers[level];
    }
    const auto new_size = Common::NextPow2(needed_size);
    static constexpr VkBufferUsageFlags flags =
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
        VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT;
    const VkBufferCreateInfo temp_ci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .size = new_size,
        .usage = flags,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
    buffers[level] = memory_allocator.CreateBuffer(temp_ci, MemoryUsage::DeviceLocal);
    return *buffers[level];
}

VkImageView TextureCacheRuntime::GetOrCreateResolveShadow(VkImage msaa_image, VkFormat format,
                                                          VkExtent2D extent, u32 layers,
                                                          VkImageAspectFlags aspect_mask) {
    ResolveShadow& shadow = resolve_shadows[msaa_image];
    if (shadow.image && shadow.format == format && shadow.extent.width == extent.width &&
        shadow.extent.height == extent.height && shadow.layers == layers &&
        shadow.aspect_mask == aspect_mask) {
        return *shadow.view;
    }
    VkImageUsageFlags shadow_usage =
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if ((aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0) {
        shadow_usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    } else {
        shadow_usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    }
    if (shadow.image) {
        pending_resolve_shadows.emplace_back(scheduler.CurrentTick(), std::move(shadow));
    }
    shadow.image = memory_allocator.CreateImage(VkImageCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = {extent.width, extent.height, 1},
        .mipLevels = 1,
        .arrayLayers = layers,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = shadow_usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    });
    shadow.view = device.GetLogical().CreateImageView(VkImageViewCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .image = *shadow.image,
        .viewType = layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D,
        .format = format,
        .components{},
        .subresourceRange{
            .aspectMask = aspect_mask,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = layers,
        },
    });
    shadow.format = format;
    shadow.extent = extent;
    shadow.layers = layers;
    shadow.aspect_mask = aspect_mask;
    shadow.up_to_date = false;
    return *shadow.view;
}

const TextureCacheRuntime::ResolveShadow* TextureCacheRuntime::GetValidResolveShadow(
    VkImage msaa_image) const {
    const auto it = resolve_shadows.find(msaa_image);
    if (it == resolve_shadows.end() || !it->second.up_to_date || !it->second.image) {
        return nullptr;
    }
    return &it->second;
}

void TextureCacheRuntime::MarkResolveShadowUpToDate(VkImage msaa_image) {
    const auto it = resolve_shadows.find(msaa_image);
    if (it != resolve_shadows.end()) {
        it->second.up_to_date = true;
    }
}

void TextureCacheRuntime::InvalidateResolveShadow(VkImage msaa_image) {
    const auto it = resolve_shadows.find(msaa_image);
    if (it != resolve_shadows.end()) {
        it->second.up_to_date = false;
    }
}

void TextureCacheRuntime::EraseResolveShadow(VkImage msaa_image) {
    const auto it = resolve_shadows.find(msaa_image);
    if (it == resolve_shadows.end()) {
        return;
    }
    if (it->second.image) {
        pending_resolve_shadows.emplace_back(scheduler.CurrentTick(), std::move(it->second));
    }
    resolve_shadows.erase(it);
}

void TextureCacheRuntime::BarrierFeedbackLoop() {
    scheduler.RequestOutsideRenderPassOperationContext();
}

VkImageView TextureCacheRuntime::ResolveColorFeedback(const ImageView& sampled,
                                                      const ImageView& attachment) {
    const Image* image = sampled.BackingImage();
    const auto is_2d = [](const ImageView& view) {
        return view.type == VideoCommon::ImageViewType::e2D ||
               view.type == VideoCommon::ImageViewType::e2DArray ||
               view.type == VideoCommon::ImageViewType::Rect;
    };
    if (!image || !sampled.ImageHandle() || sampled.ImageHandle() != attachment.ImageHandle() ||
        !is_2d(sampled) || !is_2d(attachment) || sampled.Samples() != VK_SAMPLE_COUNT_1_BIT ||
        attachment.Samples() != VK_SAMPLE_COUNT_1_BIT ||
        sampled.format != PixelFormat::A2B10G10R10_UNORM || attachment.format != sampled.format ||
        image->info.format != sampled.format || sampled.range.extent.levels != 1 ||
        sampled.range.extent.layers != 1 || attachment.range != sampled.range ||
        sampled.range.base.level < 0 || sampled.range.base.layer < 0 ||
        static_cast<u32>(sampled.range.base.level) >= image->HostMipLevels() ||
        sampled.range.base.layer >= image->info.resources.layers ||
        image->info.type != ImageType::e2D || image->host_level_offset != 0 ||
        image->info.is_sparse || image->IsRescaled() ||
        True(image->flags & (ImageFlagBits::Converted | ImageFlagBits::Unbacked |
                             ImageFlagBits::SparseLayers | ImageFlagBits::SparseTiles)) ||
        sampled.ImageHandle() != image->Handle() || sampled.size.depth != 1 ||
        sampled.size.width == 0 || sampled.size.height == 0 ||
        !(image->UsageFlags() & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
        return VK_NULL_HANDLE;
    }
    constexpr VkFormat format = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    if (!device.IsFormatSupported(format,
                                  VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                      VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                                      VK_FORMAT_FEATURE_TRANSFER_DST_BIT,
                                  FormatType::Optimal)) {
        return VK_NULL_HANDLE;
    }
    const VkImage src = sampled.ImageHandle();
    const VkImageSubresourceRange src_range =
        MakeSubresourceRange(VK_IMAGE_ASPECT_COLOR_BIT, sampled.range);

    ColorFeedbackSnapshot* snapshot{};
    const VkComponentMapping swizzle = sampled.Swizzle();
    for (auto& candidate : color_feedback_snapshots) {
        if (!candidate.used_this_frame && scheduler.IsFree(candidate.tick) &&
            candidate.size == sampled.size && candidate.swizzle.r == swizzle.r &&
            candidate.swizzle.g == swizzle.g && candidate.swizzle.b == swizzle.b &&
            candidate.swizzle.a == swizzle.a) {
            snapshot = &candidate;
            break;
        }
    }
    if (!snapshot) {
        ColorFeedbackSnapshot created{
            .image = memory_allocator.TryCreateImage(VkImageCreateInfo{
                .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                .imageType = VK_IMAGE_TYPE_2D,
                .format = format,
                .extent = {sampled.size.width, sampled.size.height, 1},
                .mipLevels = 1,
                .arrayLayers = 1,
                .samples = VK_SAMPLE_COUNT_1_BIT,
                .tiling = VK_IMAGE_TILING_OPTIMAL,
                .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            }),
            .view = {},
            .size = sampled.size,
            .swizzle = swizzle,
        };
        // Out of memory: sample the attachment as before rather than an unbacked copy.
        if (!created.image || created.image.IsUnbacked()) {
            return VK_NULL_HANDLE;
        }
        created.view = device.GetLogical().CreateImageView(VkImageViewCreateInfo{
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = *created.image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = format,
            .components = swizzle,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        });
        color_feedback_snapshots.push_back(std::move(created));
        snapshot = &color_feedback_snapshots.back();
    }
    scheduler.RequestOutsideRenderPassOperationContext();
    snapshot->used_this_frame = true;
    snapshot->unused_frames = 0;
    const VkImage dst = *snapshot->image;
    const VkImageCopy copy{
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, src_range.baseMipLevel,
                           src_range.baseArrayLayer, 1},
        .srcOffset = {},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .dstOffset = {},
        .extent = {sampled.size.width, sampled.size.height, 1},
    };
    scheduler.Record([src, dst, src_range, copy](vk::CommandBuffer cmdbuf) {
        const VkImageSubresourceRange dst_range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        const std::array before{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src,
                .subresourceRange = src_range,
            },
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcAccessMask = 0,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst,
                .subresourceRange = dst_range,
            },
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, nullptr, nullptr, before);
        cmdbuf.CopyImage(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, copy);
        const std::array after{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src,
                .subresourceRange = src_range,
            },
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst,
                .subresourceRange = dst_range,
            },
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT,
                               0, nullptr, nullptr, after);
    });
    return *snapshot->view;
}

ByteAddressedShadow TextureCacheRuntime::CreateByteAddressedShadow(const ImageView& view) {
    const auto* image{view.BackingImage()};
    const auto extent{PackedByteAddressedExtent(view.size.width, view.size.height)};
    if (!image || !extent || view.format != PixelFormat::R16_FLOAT ||
        (view.type != VideoCommon::ImageViewType::e2D &&
         view.type != VideoCommon::ImageViewType::Rect) ||
        view.Samples() != VK_SAMPLE_COUNT_1_BIT || view.range.base.level != 0 ||
        view.range.base.layer != 0 || view.range.extent.layers != 1 ||
        view.range.extent.levels != 1 || view.size.depth != 1 || view.IsRescaled() ||
        image->info.is_sparse || image->info.type != ImageType::e2D ||
        True(image->flags & (ImageFlagBits::SparseLayers | ImageFlagBits::SparseTiles)) ||
        HostMipCount(image->info) != 1 || image->info.resources.layers != 1 ||
        image->info.size != view.size || image->info.format != PixelFormat::R16_FLOAT ||
        view.ImageHandle() != image->Handle() ||
        (image->UsageFlags() &
         (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) !=
            (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
        !device.IsFormatSupported(VK_FORMAT_R16_SFLOAT,
                                  VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                                      VK_FORMAT_FEATURE_TRANSFER_DST_BIT,
                                  FormatType::Optimal) ||
        !device.IsFormatSupported(VK_FORMAT_R32_UINT,
                                  VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT |
                                      VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                                      VK_FORMAT_FEATURE_TRANSFER_DST_BIT,
                                  FormatType::Optimal)) {
        throw Shader::RuntimeError("Unsupported packed R16 byte-addressed image binding");
    }
    PendingByteAddressedShadow pending{
        .tick = (std::numeric_limits<u64>::max)(),
        .image = memory_allocator.CreateImage(VkImageCreateInfo{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_R32_UINT,
            .extent = {extent->width, extent->height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                     VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        }),
        .view = {},
        .bridge = memory_allocator.CreateBuffer(VkBufferCreateInfo{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = u64{view.size.width} * view.size.height * 2,
            .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        }, MemoryUsage::DeviceLocal),
    };
    pending.view = device.GetLogical().CreateImageView(VkImageViewCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = *pending.image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R32_UINT,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    });
    const ByteAddressedShadow result{
        .original = image->Handle(),
        .packed = *pending.image,
        .view = *pending.view,
        .bridge = *pending.bridge,
        .extent = *extent,
    };
    pending_byte_addressed_shadows.push_back(std::move(pending));
    return result;
}

void TextureCacheRuntime::RetireByteAddressedShadow(const ByteAddressedShadow& shadow) {
    for (auto& pending : pending_byte_addressed_shadows) {
        if (*pending.image == shadow.packed) {
            pending.tick = scheduler.CurrentTick();
            return;
        }
    }
}

void TextureCacheRuntime::CopyByteAddressedShadow(vk::CommandBuffer cmdbuf,
                                                 const ByteAddressedShadow& shadow, bool unpack) {
    const VkImage src{unpack ? shadow.packed : shadow.original};
    const VkImage dst{unpack ? shadow.original : shadow.packed};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    const std::array pre{
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = src,
            .subresourceRange = range,
        },
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = unpack ? VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT : 0U,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = unpack ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = dst,
            .subresourceRange = range,
        },
    };
    const VkBufferMemoryBarrier bridge_reuse{
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = unpack ? VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT : 0U,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = shadow.bridge,
        .offset = 0,
        .size = VK_WHOLE_SIZE,
    };
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0, {}, bridge_reuse, pre);
    const VkBufferImageCopy src_copy{
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {shadow.extent.width * (unpack ? 1U : 2U), shadow.extent.height, 1},
    };
    const VkBufferImageCopy dst_copy{
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {shadow.extent.width * (unpack ? 2U : 1U), shadow.extent.height, 1},
    };
    cmdbuf.CopyImageToBuffer(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shadow.bridge, src_copy);
    const VkMemoryBarrier bridge_barrier{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
    };
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0, bridge_barrier);
    cmdbuf.CopyBufferToImage(shadow.bridge, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, dst_copy);
    const std::array post{
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = src,
            .subresourceRange = range,
        },
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = dst,
            .subresourceRange = range,
        },
    };
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                           0, {}, {}, post);
}

void TextureCacheRuntime::ReinterpretImage(Image& dst, Image& src,
                                           std::span<const VideoCommon::ImageCopy> copies) {
    boost::container::small_vector<VideoCommon::ImageCopy, 16> host_copies;
    copies = HostImageCopies(dst, src, copies, host_copies);
    if (copies.empty())
        return;

    if (ENABLE_MSAA_RESOLVE_CONSUME) {
        InvalidateResolveShadow(dst.Handle());
    }
    boost::container::small_vector<VkBufferImageCopy, 16> vk_in_copies(copies.size());
    boost::container::small_vector<VkBufferImageCopy, 16> vk_out_copies(copies.size());
    const VkImageAspectFlags src_aspect_mask = src.AspectMask();
    const VkImageAspectFlags dst_aspect_mask = dst.AspectMask();
    // A VkBufferImageCopy region may name only one aspect (VUID-VkBufferImageCopy-aspectMask-09103).
    // Combined depth-stencil images were copied with DEPTH|STENCIL in a single region, which is
    // undefined behaviour and loses the device on NVIDIA (no VK_EXT_shader_stencil_export, so every
    // colour <-> depth-stencil alias lands here). Reinterpret through the depth aspect only.
    const auto copy_aspect = [](VkImageAspectFlags mask) {
        return mask == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)
                   ? VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT}
                   : mask;
    };
    const VkImageAspectFlags src_copy_aspect = copy_aspect(src_aspect_mask);
    const VkImageAspectFlags dst_copy_aspect = copy_aspect(dst_aspect_mask);

    const auto bpp_in = BytesPerBlock(src.info.format) / DefaultBlockWidth(src.info.format);
    const auto bpp_out = BytesPerBlock(dst.info.format) / DefaultBlockWidth(dst.info.format);
    std::ranges::transform(copies, vk_in_copies.begin(),
                           [src_copy_aspect, bpp_in, bpp_out](const auto& copy) {
                               auto copy2 = copy;
                               copy2.src_offset.x = (bpp_out * copy.src_offset.x) / bpp_in;
                               copy2.extent.width = (bpp_out * copy.extent.width) / bpp_in;
                               return MakeBufferImageCopy(copy2, true, src_copy_aspect);
                           });
    std::ranges::transform(copies, vk_out_copies.begin(), [dst_copy_aspect](const auto& copy) {
        return MakeBufferImageCopy(copy, false, dst_copy_aspect);
    });
    const u32 img_bpp = BytesPerBlock(dst.info.format);
    size_t total_size = 0;
    for (const auto& copy : copies) {
        total_size += copy.extent.width * copy.extent.height * copy.extent.depth * img_bpp;
    }
    const VkBuffer copy_buffer = GetTemporaryBuffer(total_size);
    const VkImage dst_image = dst.Handle();
    const VkImage src_image = src.Handle();
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([dst_image, src_image, copy_buffer, src_aspect_mask, dst_aspect_mask,
                      vk_in_copies, vk_out_copies](vk::CommandBuffer cmdbuf) {
        RangedBarrierRange dst_range;
        RangedBarrierRange src_range;
        for (const VkBufferImageCopy& copy : vk_in_copies) {
            src_range.AddLayers(copy.imageSubresource);
        }
        for (const VkBufferImageCopy& copy : vk_out_copies) {
            dst_range.AddLayers(copy.imageSubresource);
        }
        static constexpr VkMemoryBarrier READ_BARRIER{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        };
        static constexpr VkMemoryBarrier WRITE_BARRIER{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        };
        const std::array pre_barriers{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange = src_range.SubresourceRange(src_aspect_mask),
            },
        };
        const std::array middle_in_barrier{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = 0,
                .dstAccessMask = 0,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange = src_range.SubresourceRange(src_aspect_mask),
            },
        };
        const std::array middle_out_barrier{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange = dst_range.SubresourceRange(dst_aspect_mask),
            },
        };
        const std::array post_barriers{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange = dst_range.SubresourceRange(dst_aspect_mask),
            },
        };
        cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       0, {}, {}, pre_barriers);

        cmdbuf.CopyImageToBuffer(src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, copy_buffer,
                                 vk_in_copies);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, vk::PIPELINE_STAGE_GRAPHICS_COMPUTE,
                       0, WRITE_BARRIER, nullptr, middle_in_barrier);

        cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       0, READ_BARRIER, {}, middle_out_barrier);
        // middle_out_barrier moved dst to TRANSFER_DST_OPTIMAL; naming GENERAL here mismatched the
        // actual layout (VUID-vkCmdCopyBufferToImage-dstImageLayout-00180).
        cmdbuf.CopyBufferToImage(copy_buffer, dst_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 vk_out_copies);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, vk::PIPELINE_STAGE_GRAPHICS_COMPUTE,
                       0, {}, {}, post_barriers);
    });
}

bool TextureCacheRuntime::WantsTemporalUpscaleDepth() const {
    // FSR 3.1 replaces DLSS; the temporal stand-in only runs when FSR cannot (no depth, a device
    // without the formats, a failed start). EDEN_NX2_DLSS_REPLACEMENT=standin forces
    // the stand-in for A/B runs.
    static const bool force_standin = [] {
        const char* const value = std::getenv("EDEN_NX2_DLSS_REPLACEMENT");
        return value && std::string_view{value} == "standin";
    }();
    if (force_standin) {
        return false;
    }
#ifdef EGLANTINE_STREAMLINE
    if (Streamline::IsDlssAvailable() && !dlss_unsupported) {
        return true;
    }
#endif
    return !fsr3_unsupported;
}

bool TextureCacheRuntime::UsesNvidiaDlss() const {
#ifdef EGLANTINE_STREAMLINE
    static const bool force_fsr = [] {
        const char* const value = std::getenv("EDEN_NX2_DLSS_REPLACEMENT");
        return value && std::string_view{value} == "fsr";
    }();
    return !force_fsr && !dlss_unsupported && Streamline::IsDlssAvailable();
#else
    return false;
#endif
}

std::optional<VideoCore::GameDlssProbe> TextureCacheRuntime::ProbeGameDlssOutput(
    ImageView& input, ImageView& output, std::optional<std::array<u32, 2>> input_region) {
    if (!dlss_network_probe) {
        dlss_network_probe = std::make_unique<DlssNetworkProbe>(
            device, scheduler, descriptor_pool, compute_pass_descriptor_queue, memory_allocator);
    }
    return dlss_network_probe->Probe(input.Handle(Shader::TextureType::Color2D),
                                     output.Handle(Shader::TextureType::Color2D),
                                     input_region.value_or(std::array<u32, 2>{}));
}

bool TextureCacheRuntime::UpscaleWithFsr3(Framebuffer* dst_framebuffer, ImageView& input_color,
                                          ImageView& motion_vectors, ImageView& depth,
                                          std::array<u32, 2> render_size,
                                          std::array<f32, 2> jitter,
                                          std::array<f32, 2> motion_scale) {
    if (!WantsTemporalUpscaleDepth()) {
        return false;
    }
    const VkExtent2D extent = dst_framebuffer->RenderArea();
    // A gap in the evaluations (a menu, a movie, a load) starts the history again.
    const auto now = std::chrono::steady_clock::now();
    const f32 frame_time_ms =
        fsr3_last_evaluation
            ? std::chrono::duration<f32, std::milli>(now - *fsr3_last_evaluation).count()
            : 1000.0f / 30.0f;
    const bool reset = !fsr3_last_evaluation || frame_time_ms > 250.0f;
    fsr3_last_evaluation = now;
#ifdef EGLANTINE_STREAMLINE
    if (UpscaleWithDlss(dst_framebuffer, input_color, motion_vectors, depth, render_size, jitter,
                        motion_scale, reset)) {
        return true;
    }
#endif
    if (fsr3_unsupported) {
        return false;
    }
    // Reversed D32 depth (Fire Emblem, The Duskbloods) or standard D24 depth (Fast Fusion).
    const auto fsr3_profile = depth.format == PixelFormat::D32_FLOAT
                                  ? Fsr3Upscaler::Profile::HdrReversedDepth
                                  : Fsr3Upscaler::Profile::HdrStandardDepth;
    if (fsr3_upscaler && fsr3_upscaler->GetProfile() != fsr3_profile) {
        scheduler.Finish(); // its images may still be in use
        fsr3_upscaler.reset();
    }
    if (!fsr3_upscaler) {
        if (!Fsr3Upscaler::IsSupported(device)) {
            LOG_WARNING(Render_Vulkan, "FSR 3.1 needs formats or features this device lacks; "
                                       "using the temporal stand-in");
            fsr3_unsupported = true;
            return false;
        }
        try {
            fsr3_upscaler = std::make_unique<Fsr3Upscaler>(device, scheduler, memory_allocator,
                                                           staging_buffer_pool, descriptor_pool,
                                                           compute_pass_descriptor_queue,
                                                           fsr3_profile);
        } catch (const vk::Exception& exception) {
            LOG_ERROR(Render_Vulkan, "FSR 3.1 failed to start ({}); using the temporal stand-in",
                      exception.what());
            fsr3_unsupported = true;
            return false;
        }
    }
    // FSR's own RCAS, set by the sharpness slider: FSR takes 0-1 for 2 to 0 stops, and the slider
    // stores stops x 100, so this is the percentage the slider shows; 0% (stored 200) is off.
    // EDEN_NX2_TEMPORAL_SHARPEN=<stops>|off overrides the slider.
    static const char* const sharpen_override = std::getenv("EDEN_NX2_TEMPORAL_SHARPEN");
    const int slider = Settings::values.fsr_sharpening_slider.GetValue();
    bool sharpen = slider < 200;
    f32 stops = static_cast<f32>(slider) / 100.0f;
    if (sharpen_override) {
        sharpen = std::string_view{sharpen_override} != "off";
        stops = static_cast<f32>(std::strtod(sharpen_override, nullptr));
    }
    try {
        fsr3_upscaler->Upscale({
            .color = input_color.Handle(Shader::TextureType::Color2D),
            .depth = depth.DepthView(),
            .motion_vectors = motion_vectors.Handle(Shader::TextureType::Color2D),
            .render_size = {render_size[0], render_size[1]},
            .upscale_size = extent,
            .jitter = jitter,
            .motion_vector_scale = {motion_scale[0] * static_cast<f32>(render_size[0]),
                                    motion_scale[1] * static_cast<f32>(render_size[1])},
            .frame_time_ms = frame_time_ms,
            .reset = reset,
            .sharpen = sharpen,
            .sharpness = FSR::RcasSharpnessFromStops(stops),
        });
    } catch (const vk::Exception& exception) {
        LOG_ERROR(Render_Vulkan, "FSR 3.1 evaluation unavailable ({}); using the temporal stand-in",
                  exception.what());
        fsr3_unsupported = true;
        return false;
    }
    DrawUpscaledOutput(dst_framebuffer, fsr3_upscaler->OutputView(), fsr3_upscaler->OutputImage(),
                       fsr3_upscaler->PointSampler());
    static bool logged{};
    if (!logged) {
        logged = true;
        LOG_INFO(Render_Vulkan, "DLSS replaced by FSR 3.1: {}x{} -> {}x{}", render_size[0],
                 render_size[1], extent.width, extent.height);
    }
    return true;
}

namespace {
/// bazzite: Fire Emblem: Fortune's Weave's DLSS evaluation goes through FSR 4 when the FSR 4
/// setting (amd_fsr4) is on; EDEN_NX2_FE_FSR4=0 keeps FSR 3.1 for A/B runs.
bool FireEmblemFsr4Requested() {
    static const bool refused = [] {
        const char* const value = std::getenv("EDEN_NX2_FE_FSR4");
        return value && value[0] == '0';
    }();
    return !refused && Settings::values.amd_fsr4.GetValue() &&
           Settings::GetCurrentProgramID() == VideoCommon::FireEmblemUpscale::ProgramId;
}
} // Anonymous namespace

bool TextureCacheRuntime::UpscaleWithFsr4(Framebuffer* dst_framebuffer, ImageView& input_color,
                                          ImageView& motion_vectors, ImageView& depth,
                                          std::array<u32, 2> render_size,
                                          std::array<f32, 2> jitter,
                                          std::array<f32, 2> motion_scale) {
    if (fsr4_unsupported) {
        return false;
    }
    if (!fsr4_upscaler) {
        // Logs why when the device can't run it.
        if (!Fsr4Upscaler::IsWanted(device)) {
            fsr4_unsupported = true;
            return false;
        }
        // As the FSR 3.1 path takes them: linear HDR colour with automatic exposure, reversed
        // depth (1 = near) with an infinite far plane.
        try {
            fsr4_upscaler = std::make_unique<Fsr4Upscaler>(
                device, scheduler, memory_allocator,
                Fsr4Upscaler::Options{.hdr = true,
                                      .depth_inverted = true,
                                      .depth_infinite = true,
                                      .auto_exposure = true});
        } catch (const vk::Exception& exception) {
            LOG_ERROR(Render_Vulkan, "DLSS replacement: FSR 4 failed to start ({}); using FSR 3.1",
                      exception.what());
            fsr4_unsupported = true;
            return false;
        }
        fsr4_point_sampler = device.GetLogical().CreateSampler(VkSamplerCreateInfo{
            .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .magFilter = VK_FILTER_NEAREST,
            .minFilter = VK_FILTER_NEAREST,
            .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
            .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .mipLodBias = 0.0f,
            .anisotropyEnable = VK_FALSE,
            .maxAnisotropy = 1.0f,
            .compareEnable = VK_FALSE,
            .compareOp = VK_COMPARE_OP_NEVER,
            .minLod = 0.0f,
            .maxLod = VK_LOD_CLAMP_NONE,
            .borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,
            .unnormalizedCoordinates = VK_FALSE,
        });
    }
    const VkExtent2D extent = dst_framebuffer->RenderArea();
    // A gap in the evaluations (a menu, a movie, a load) starts the history again.
    const auto now = std::chrono::steady_clock::now();
    const f32 frame_time_ms =
        fsr4_last_evaluation
            ? std::chrono::duration<f32, std::milli>(now - *fsr4_last_evaluation).count()
            : 1000.0f / 60.0f;
    const bool reset = !fsr4_last_evaluation || frame_time_ms > 250.0f;
    fsr4_last_evaluation = now;
    const auto image = [&](ImageView& view, VkImageAspectFlags aspect) {
        return Fsr4Upscaler::Image{
            .image = view.ImageHandle(),
            .format =
                MaxwellToVK::SurfaceFormat(device, FormatType::Optimal, false, view.format).format,
            .range{
                .aspectMask = aspect,
                .baseMipLevel = static_cast<u32>(view.range.base.level),
                .levelCount = 1,
                .baseArrayLayer = static_cast<u32>(view.range.base.layer),
                .layerCount = 1,
            },
            .barrier_aspect = ImageAspectMask(view.format),
        };
    };
    // Sharpening as for FSR 3.1: the FSR slider (stored 200 = off), or EDEN_NX2_TEMPORAL_SHARPEN.
    static const char* const sharpen_override = std::getenv("EDEN_NX2_TEMPORAL_SHARPEN");
    const int slider = Settings::values.fsr_sharpening_slider.GetValue();
    bool sharpen = slider < 200;
    f32 stops = static_cast<f32>(slider) / 100.0f;
    if (sharpen_override) {
        sharpen = std::string_view{sharpen_override} != "off";
        stops = static_cast<f32>(std::strtod(sharpen_override, nullptr));
    }
    // The colour goes to FSR 4 as an RGBA16F copy: the format fsr4-vk is known to take (Ocarina's
    // colour is one), which the game's B10G11R11 is not.
    const VkExtent2D color_extent{render_size[0], render_size[1]};
    if (!fsr4_color_copy || fsr4_color_extent.width != color_extent.width ||
        fsr4_color_extent.height != color_extent.height) {
        if (fsr4_color_copy) {
            scheduler.Finish(); // the old copy may still be in use
        }
        fsr4_color_copy = memory_allocator.CreateImage(VkImageCreateInfo{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_R16G16B16A16_SFLOAT,
            .extent = {color_extent.width, color_extent.height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        });
        fsr4_color_extent = color_extent;
        fsr4_color_fresh = true;
    }
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([source = input_color.ImageHandle(), copy = *fsr4_color_copy,
                      extent = color_extent, fresh = fsr4_color_fresh](vk::CommandBuffer cmdbuf) {
        constexpr VkAccessFlags WRITES = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                         VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        constexpr VkImageSubresourceRange RANGE{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        const auto barrier = [&](VkImage target, VkAccessFlags src_access, VkAccessFlags dst_access,
                                 VkImageLayout old_layout) {
            return VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = src_access,
                .dstAccessMask = dst_access,
                .oldLayout = old_layout,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = target,
                .subresourceRange = RANGE,
            };
        };
        const std::array before{
            barrier(source, WRITES, VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL),
            barrier(copy, fresh ? VkAccessFlags{0} : VkAccessFlags{VK_ACCESS_SHADER_READ_BIT},
                    VK_ACCESS_TRANSFER_WRITE_BIT,
                    fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL),
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, {}, {}, before);
        const s32 width = static_cast<s32>(extent.width);
        const s32 height = static_cast<s32>(extent.height);
        const VkImageBlit region{
            .srcSubresource{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .srcOffsets{{0, 0, 0}, {width, height, 1}},
            .dstSubresource{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .dstOffsets{{0, 0, 0}, {width, height, 1}},
        };
        cmdbuf.BlitImage(source, VK_IMAGE_LAYOUT_GENERAL, copy, VK_IMAGE_LAYOUT_GENERAL, region,
                         VK_FILTER_NEAREST);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                               barrier(copy, VK_ACCESS_TRANSFER_WRITE_BIT,
                                       VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL));
    });
    fsr4_color_fresh = false;
    const bool done = fsr4_upscaler->Upscale({
        .color{
            .image = *fsr4_color_copy,
            .format = VK_FORMAT_R16G16B16A16_SFLOAT,
            .range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
            .barrier_aspect = VK_IMAGE_ASPECT_COLOR_BIT,
        },
        .depth = image(depth, VK_IMAGE_ASPECT_DEPTH_BIT),
        .motion_vectors = image(motion_vectors, VK_IMAGE_ASPECT_COLOR_BIT),
        .reactive = std::nullopt,
        .render_size = color_extent,
        .upscale_size = extent,
        .frame_time_ms = frame_time_ms,
        .reset = reset,
        .sharpen = sharpen,
        .sharpness = FSR::RcasSharpnessFromStops(stops),
        .vertical_fov = 1.0f,
        .camera_near = 0.1f,
        .camera_far = 100000.0f,
        .jitter = jitter,
        .motion_vector_scale = {motion_scale[0] * static_cast<f32>(render_size[0]),
                                motion_scale[1] * static_cast<f32>(render_size[1])},
    });
    scheduler.InvalidateState();
    if (!done || fsr4_upscaler->Failed()) {
        LOG_ERROR(Render_Vulkan, "DLSS replacement: FSR 4 can't evaluate; using FSR 3.1");
        fsr4_unsupported = true;
        return false;
    }
    DrawUpscaledOutput(dst_framebuffer, fsr4_upscaler->OutputView(), fsr4_upscaler->OutputImage(),
                       *fsr4_point_sampler);
    // Once, then every 3600 evaluations: what a run's log shows is still drawing.
    static u32 logged{};
    if (const u32 n = logged++; n % 3600 == 0) {
        LOG_INFO(Render_Vulkan, "DLSS replaced by FSR 4 (#{}): {}x{} -> {}x{}", n, render_size[0],
                 render_size[1], extent.width, extent.height);
    }
    return true;
}

void TextureCacheRuntime::DrawUpscaledOutput(Framebuffer* dst_framebuffer, VkImageView view,
                                             VkImage output, VkSampler sampler) {
    // Draw the result into the DLSS output, which keeps its own format; the blit leaves the
    // upscaler's output image in SHADER_READ_ONLY_OPTIMAL, so return it to GENERAL for the next
    // frame.
    const VkExtent2D extent = dst_framebuffer->RenderArea();
    const Region2D region{
        .start = {0, 0},
        .end = {static_cast<s32>(extent.width), static_cast<s32>(extent.height)},
    };
    blit_image_helper.BlitColor(dst_framebuffer, view, output, sampler, region, region,
                                {extent.width, extent.height, 1});
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([output](vk::CommandBuffer cmdbuf) {
        const VkImageMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = output,
            .subresourceRange{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, barrier);
    });
}

#ifdef EGLANTINE_STREAMLINE
bool TextureCacheRuntime::UpscaleWithDlss(Framebuffer* dst_framebuffer, ImageView& input_color,
                                          ImageView& motion_vectors, ImageView& depth,
                                          std::array<u32, 2> render_size,
                                          std::array<f32, 2> jitter,
                                          std::array<f32, 2> motion_scale, bool reset) {
    // EDEN_NX2_DLSS_REPLACEMENT=fsr keeps FSR 3.1 for A/B runs.
    static const bool force_fsr = [] {
        const char* const value = std::getenv("EDEN_NX2_DLSS_REPLACEMENT");
        return value && std::string_view{value} == "fsr";
    }();
    if (force_fsr || dlss_unsupported) {
        return false;
    }
    if (!dlss_upscaler) {
        // Off in the settings, or Streamline didn't start: it has said why.
        if (!Streamline::IsDlssAvailable()) {
            dlss_unsupported = true;
            return false;
        }
        try {
            dlss_upscaler =
                std::make_unique<StreamlineDlssUpscaler>(device, scheduler, memory_allocator);
        } catch (const vk::Exception& exception) {
            LOG_WARNING(Render_Vulkan, "NVIDIA DLSS unavailable ({}); using FSR 3.1",
                        exception.what());
            dlss_unsupported = true;
            return false;
        }
    }
    const auto image = [&](ImageView& view, VkImageView handle, VkImageAspectFlags aspect) {
        return StreamlineDlssUpscaler::Image{
            .view = handle,
            .image = view.ImageHandle(),
            .format = MaxwellToVK::SurfaceFormat(device, FormatType::Optimal, false, view.format)
                          .format,
            .range{
                .aspectMask = aspect,
                .baseMipLevel = static_cast<u32>(view.range.base.level),
                .levelCount = 1,
                .baseArrayLayer = static_cast<u32>(view.range.base.layer),
                .layerCount = 1,
            },
            .barrier_aspect = ImageAspectMask(view.format),
        };
    };
    const bool native_resolution =
        Settings::GetNvidiaDlssRuntimeSettings().quality == Settings::NvidiaDlssQuality::Native;
    const VkExtent2D extent = native_resolution ? VkExtent2D{render_size[0], render_size[1]}
                                                : dst_framebuffer->RenderArea();
    bool upscaled{};
    try {
        upscaled = dlss_upscaler->Upscale({
            .color = image(input_color, input_color.Handle(Shader::TextureType::Color2D),
                           VK_IMAGE_ASPECT_COLOR_BIT),
            .depth = image(depth, depth.DepthView(), VK_IMAGE_ASPECT_DEPTH_BIT),
            .motion_vectors = image(motion_vectors,
                                    motion_vectors.Handle(Shader::TextureType::Color2D),
                                    VK_IMAGE_ASPECT_COLOR_BIT),
            .render_size = {render_size[0], render_size[1]},
            .upscale_size = extent,
            .jitter = jitter,
            .motion_vector_scale = {motion_scale[0] * static_cast<f32>(render_size[0]),
                                    motion_scale[1] * static_cast<f32>(render_size[1])},
            .reset = reset,
            // Reversed D32 depth (Fire Emblem, The Duskbloods) or standard D24 (Fast Fusion), as
            // in UpscaleWithFsr3.
            .depth_inverted = depth.format == PixelFormat::D32_FLOAT,
        });
    } catch (const vk::Exception& exception) {
        LOG_WARNING(Render_Vulkan, "NVIDIA DLSS evaluation unavailable ({}); using FSR 3.1",
                    exception.what());
    }
    if (!upscaled) {
        dlss_unsupported = true;
        return false;
    }
    DrawUpscaledOutput(dst_framebuffer, dlss_upscaler->OutputView(), dlss_upscaler->OutputImage(),
                       native_resolution ? dlss_upscaler->LinearSampler()
                                         : dlss_upscaler->PointSampler());
    static bool logged{};
    if (!logged) {
        logged = true;
        LOG_INFO(Render_Vulkan, "DLSS replaced by NVIDIA DLSS: {}x{} -> {}x{}", render_size[0],
                 render_size[1], extent.width, extent.height);
    }
    return true;
}
#endif

bool TextureCacheRuntime::TemporalUpscale(Framebuffer* dst_framebuffer, ImageView& dst,
                                          ImageView& input_color, ImageView& motion_vectors,
                                          ImageView* depth, std::array<u32, 2> render_size,
                                          std::array<f32, 2> jitter,
                                          std::array<f32, 2> motion_scale, bool use_history) {
    // Which backend drew the DLSS output and why, logged when that changes. A rejection is not
    // logged: the caller may retry without history or depth, and the retry reports what drew.
    const auto report = [this](std::string_view backend, std::string_view reason) {
        if (backend == last_upscale_backend && reason == last_upscale_reason) {
            return;
        }
        last_upscale_backend = backend;
        last_upscale_reason = reason;
        LOG_INFO(Render_Vulkan, "DLSS replacement drawn by {}: {}", backend, reason);
    };
    if (dst.Samples() != VK_SAMPLE_COUNT_1_BIT || ImageAspectMask(dst.format) != VK_IMAGE_ASPECT_COLOR_BIT) {
        return false;
    }
    const auto plain = [](const ImageView& view) {
        return view.Samples() == VK_SAMPLE_COUNT_1_BIT && view.range.base.level == 0 &&
               view.range.base.layer == 0;
    };
    // A view's size in host pixels, after resolution scaling.
    const auto host_extent = [&](const ImageView& view) -> std::optional<std::array<u32, 2>> {
        const Image* image = view.BackingImage();
        if (!image) {
            return std::nullopt;
        }
        return image->IsRescaled()
            ? std::array{resolution.ScaleUp(view.size.width), resolution.ScaleUp(view.size.height)}
            : std::array{view.size.width, view.size.height};
    };
    const auto fits = [&](const ImageView& view, std::array<u32, 2> requested) {
        const auto view_extent = host_extent(view);
        return view_extent && VideoCommon::DlssContract::FitsExtent(requested, *view_extent);
    };
    const VkExtent2D output_extent = dst_framebuffer->RenderArea();
    if (!plain(dst) || !plain(input_color) || !fits(input_color, render_size) ||
        !fits(dst, {output_extent.width, output_extent.height}) ||
        !VideoCommon::DlssContract::ValidColorFormats(input_color.format, dst.format, use_history) ||
        input_color.ImageHandle() == dst.ImageHandle() ||
        !VideoCommon::DlssContract::ValidGeometry(render_size,
                                                 {output_extent.width, output_extent.height},
                                                 jitter, motion_scale)) {
        return false;
    }
    // When the game renders only a region of the input (render_size smaller than the input), its
    // motion and depth targets may be of another size: they only have to hold that region.
    const bool whole_input = host_extent(input_color) == render_size;
    const auto same_size = [&](const ImageView& view) {
        return !whole_input ||
               (input_color.size.width == view.size.width && input_color.size.height == view.size.height);
    };
    if (use_history && (!plain(motion_vectors) || !fits(motion_vectors, render_size) ||
                        motion_vectors.format != PixelFormat::R16G16_FLOAT ||
                        !same_size(motion_vectors))) {
        return false;
    }
    if (use_history && depth &&
        (!VideoCommon::DlssContract::IsUpscalerDepthFormat(depth->format) || !plain(*depth) ||
         !fits(*depth, render_size) || !same_size(*depth))) {
        return false;
    }
    // bazzite: Fire Emblem through FSR 4 (reversed D32 depth, B10G11R11 colour); FSR 3.1 below
    // when it is off or can't run.
    if (use_history && depth && depth->format == PixelFormat::D32_FLOAT &&
        input_color.format == PixelFormat::B10G11R11_FLOAT &&
        WantsTemporalUpscaleDepth() && FireEmblemFsr4Requested() &&
        UpscaleWithFsr4(dst_framebuffer, input_color, motion_vectors, *depth, render_size, jitter,
                        motion_scale)) {
        report("FSR 4", "all inputs present");
        return true;
    }
    if (use_history && depth && UpscaleWithFsr3(dst_framebuffer, input_color, motion_vectors, *depth, render_size,
                                 jitter, motion_scale)) {
        report(UsesNvidiaDlss() ? "NVIDIA DLSS" : "FSR 3.1", "all inputs present");
        return true;
    }
    const VkFormat format =
        MaxwellToVK::SurfaceFormat(device, FormatType::Optimal, false, dst.format).format;
    // The framebuffer's area is the output's size on the host (scaled with resolution scaling).
    const VkExtent2D extent = dst_framebuffer->RenderArea();
    // The history is kept at half-float precision: in the output's format (B10G11R11 here, 5-6
    // mantissa bits) a frame's small share of the blend rounded away, so the history never
    // converged on the detail the jittered frames add.
    constexpr VkFormat history_format = VK_FORMAT_R16G16B16A16_SFLOAT;
    bool reset = false;
    if (!temporal_history.images[0] || temporal_history.format != format ||
        temporal_history.extent.width != extent.width ||
        temporal_history.extent.height != extent.height) {
        if (temporal_history.images[0]) {
            scheduler.Finish(); // the old history may still be in use
        }
        for (size_t i = 0; i < temporal_history.images.size(); ++i) {
            temporal_history.images[i] = memory_allocator.CreateImage(VkImageCreateInfo{
                .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .imageType = VK_IMAGE_TYPE_2D,
                .format = history_format,
                .extent = {extent.width, extent.height, 1},
                .mipLevels = 1,
                .arrayLayers = 1,
                .samples = VK_SAMPLE_COUNT_1_BIT,
                .tiling = VK_IMAGE_TILING_OPTIMAL,
                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
                .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                .queueFamilyIndexCount = 0,
                .pQueueFamilyIndices = nullptr,
                .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            });
            temporal_history.views[i] = device.GetLogical().CreateImageView(VkImageViewCreateInfo{
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .image = *temporal_history.images[i],
                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                .format = history_format,
                .components{},
                .subresourceRange{
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
            });
        }
        temporal_history.current = 0;
        temporal_history.format = format;
        temporal_history.extent = extent;
        reset = true;
        LOG_INFO(Render_Vulkan, "Temporal upscale into {}x{} (format {})", extent.width, extent.height,
                 static_cast<u32>(format));
    }

    // The shader reads the previous result from one history image and stores this one to the
    // other: the game may draw into its DLSS output afterwards (post-processing), which must not
    // feed back. Both stay in the GENERAL layout, which the blit helper's descriptors use.
    const size_t read_index = temporal_history.current;
    const size_t write_index = read_index ^ 1;
    const VkImage history = *temporal_history.images[read_index];
    const VkImage next_history = *temporal_history.images[write_index];
    const auto barrier = [](VkImage image, VkAccessFlags src_access, VkAccessFlags dst_access,
                            VkImageLayout old_layout) {
        return VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = src_access,
            .dstAccessMask = dst_access,
            .oldLayout = old_layout,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        };
    };
    if (reset) {
        // New history images have no contents yet; the first frame does not use what it reads.
        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Record([history, next_history, barrier](vk::CommandBuffer cmdbuf) {
            constexpr VkAccessFlags access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            const std::array barriers{
                barrier(history, 0, access, VK_IMAGE_LAYOUT_UNDEFINED),
                barrier(next_history, 0, access, VK_IMAGE_LAYOUT_UNDEFINED),
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, {}, {}, barriers);
        });
    }
    const Region2D dst_region{
        .start = {0, 0},
        .end = {static_cast<s32>(extent.width), static_cast<s32>(extent.height)},
    };
    // Each frame weighs at most 0.1 against the history (scaled by how close its samples land to
    // the pixel; the neighbourhood clip limits what older samples contribute). Still pixels use a
    // sample kernel a third as wide as for moving ones (the jittered frames fill in the detail) and
    // a clip of 1.5 deviations instead of 1.
    // EDEN_NX2_TEMPORAL_WEIGHT / _KERNEL / _CLIP / _CLIP_MOTION / _KERNEL_MOTION
    // override them (all 1 = the previous stand-in's filter).
    const auto tuned = [](const char* name, f32 fallback) {
        const char* value = std::getenv(name);
        return value ? static_cast<f32>(std::strtod(value, nullptr)) : fallback;
    };
    static const f32 current_weight = tuned("EDEN_NX2_TEMPORAL_WEIGHT", 0.1f);
    static const f32 kernel_scale = tuned("EDEN_NX2_TEMPORAL_KERNEL", 3.0f);
    static const f32 clip_width = tuned("EDEN_NX2_TEMPORAL_CLIP", 1.5f);
    static const f32 clip_motion = tuned("EDEN_NX2_TEMPORAL_CLIP_MOTION", 1.0f);
    static const f32 kernel_motion = tuned("EDEN_NX2_TEMPORAL_KERNEL_MOTION", 1.0f);
    blit_image_helper.TemporalUpscale(dst_framebuffer, input_color, motion_vectors,
                                      *temporal_history.views[read_index],
                                      *temporal_history.views[write_index], dst_region, jitter,
                                      motion_scale, !use_history ? -1.0f : reset ? 1.0f : current_weight, kernel_scale,
                                      clip_width, clip_motion, kernel_motion, render_size);
    // RCAS on the output, set by the FSR sharpness slider (stops as FSR takes them, 0% = stored 200
    // turns it off). It reads the unsharpened result just stored, which stays the history.
    // EDEN_NX2_TEMPORAL_SHARPEN=<stops>|off overrides the slider.
    static const char* const sharpen_override = std::getenv("EDEN_NX2_TEMPORAL_SHARPEN");
    const int slider = Settings::values.fsr_sharpening_slider.GetValue();
    bool sharpen = slider < 200;
    f32 sharpness = static_cast<f32>(slider) / 100.0f;
    if (sharpen_override) {
        sharpen = std::string_view{sharpen_override} != "off";
        sharpness = static_cast<f32>(std::strtod(sharpen_override, nullptr));
    }
    const VkImage output = dst.ImageHandle();
    const u32 output_level = static_cast<u32>(dst.range.base.level);
    const u32 output_layer = static_cast<u32>(dst.range.base.layer);
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([history, next_history, barrier, output, output_level, output_layer,
                      sharpen](vk::CommandBuffer cmdbuf) {
        // The next frame reads what was stored now and stores over what was read now; the
        // sharpening pass reads what was stored now and draws over the output again.
        const std::array barriers{
            barrier(next_history, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                    VK_IMAGE_LAYOUT_GENERAL),
            barrier(history, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                    VK_IMAGE_LAYOUT_GENERAL),
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = output,
                .subresourceRange{
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .baseMipLevel = output_level,
                    .levelCount = 1,
                    .baseArrayLayer = output_layer,
                    .layerCount = 1,
                },
            },
        };
        constexpr VkPipelineStageFlags stages =
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        cmdbuf.PipelineBarrier(stages, stages, 0, {}, {},
                               vk::Span<VkImageMemoryBarrier>(barriers.data(),
                                                              sharpen ? barriers.size() : 2));
    });
    if (sharpen) {
        blit_image_helper.TemporalSharpen(dst_framebuffer, *temporal_history.views[write_index],
                                          dst_region, sharpness);
    }
    temporal_history.current = write_index;
    report("the stand-in", !use_history                  ? "no history"
                           : fsr3_unsupported             ? "FSR 3.1 unsupported or failed"
                           : !WantsTemporalUpscaleDepth() ? "stand-in forced"
                           : !depth                       ? "no depth"
                                                          : "FSR 3.1 declined");
    return true;
}

void TextureCacheRuntime::BlitImage(Framebuffer* dst_framebuffer, ImageView& dst, ImageView& src,
                                    const Region2D& dst_region, const Region2D& src_region,
                                    Tegra::Engines::Fermi2D::Filter filter,
                                    Tegra::Engines::Fermi2D::Operation operation) {
    const VkImageAspectFlags aspect_mask = ImageAspectMask(src.format);
    const bool is_dst_msaa = dst.Samples() != VK_SAMPLE_COUNT_1_BIT;
    const bool is_src_msaa = src.Samples() != VK_SAMPLE_COUNT_1_BIT;
    if (aspect_mask != ImageAspectMask(dst.format)) {
        UNIMPLEMENTED_MSG("Incompatible blit from format {} to {}", src.format, dst.format);
        return;
    }
    if (aspect_mask == VK_IMAGE_ASPECT_COLOR_BIT && !is_src_msaa && !is_dst_msaa) {
        blit_image_helper.BlitColor(dst_framebuffer, src, dst_region, src_region, filter,
                                    operation);
        return;
    }
    ASSERT(src.format == dst.format);
    if (is_src_msaa && !is_dst_msaa &&
        (aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0) {
        if ((aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT) == 0) {
            UNIMPLEMENTED_MSG("Stencil-only MSAA resolve is not supported");
            return;
        }
        blit_image_helper.ResolveDepthStencil(dst_framebuffer, src, dst_region, src_region);
        return;
    }
    if (aspect_mask == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
        const auto format = src.format;
        const auto can_blit_depth_stencil = [this, format] {
            switch (format) {
            case VideoCore::Surface::PixelFormat::D24_UNORM_S8_UINT:
            case VideoCore::Surface::PixelFormat::S8_UINT_D24_UNORM:
                return device.IsBlitDepth24Stencil8Supported();
            case VideoCore::Surface::PixelFormat::D32_FLOAT_S8_UINT:
                return device.IsBlitDepth32Stencil8Supported();
            default:
                UNREACHABLE();
            }
        }();
        // Use shader-based depth/stencil blits if hardware doesn't support the format
        // Note: MSAA resolves (MSAA->single) use vkCmdResolveImage which works fine
        if (!can_blit_depth_stencil) {
            UNIMPLEMENTED_IF(is_src_msaa || is_dst_msaa);
            blit_image_helper.BlitDepthStencil(dst_framebuffer, src, dst_region, src_region,
                                               filter, operation);
            return;
        }
    }
    ASSERT(!(is_dst_msaa && !is_src_msaa));
    ASSERT(operation == Fermi2D::Operation::SrcCopy);

    const bool is_msaa_to_msaa = is_src_msaa && is_dst_msaa;
    if (is_msaa_to_msaa && aspect_mask == VK_IMAGE_ASPECT_COLOR_BIT) {
        blit_image_helper.BlitColorMSAA(dst_framebuffer, src, dst_region, src_region);
        return;
    }
    if (is_msaa_to_msaa) {
        blit_image_helper.BlitDepthStencilMSAA(dst_framebuffer, src, dst_region, src_region);
        return;
    }

    const bool is_resolve = is_src_msaa && !is_dst_msaa;
    if (is_resolve && !HaveSameExtent(dst_region, src_region)) {
        blit_image_helper.BlitColorMSAA(dst_framebuffer, src, dst_region, src_region);
        return;
    }

    const VkImage dst_image = dst.ImageHandle();
    const VkImage src_image = src.ImageHandle();
    const VkImageSubresourceLayers dst_layers = MakeSubresourceLayers(&dst);
    const VkImageSubresourceLayers src_layers = MakeSubresourceLayers(&src);
    // A blit inside one image (a mip chain, say) keeps it in GENERAL: moving the whole image to
    // TRANSFER_DST_OPTIMAL would leave the source levels in another layout than the blit reads.
    const VkImageLayout dst_layout =
        src_image == dst_image ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([filter, dst_region, src_region, dst_image, src_image, dst_layers, src_layers,
                      aspect_mask, is_resolve, dst_layout](vk::CommandBuffer cmdbuf) {
        const std::array read_barriers{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange{
                    .aspectMask = aspect_mask,
                    .baseMipLevel = 0,
                    .levelCount = VK_REMAINING_MIP_LEVELS,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            },
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = dst_layout,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange{
                    .aspectMask = aspect_mask,
                    .baseMipLevel = 0,
                    .levelCount = VK_REMAINING_MIP_LEVELS,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            },
        };
        VkImageMemoryBarrier write_barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                             VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                             VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = dst_layout,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = dst_image,
            .subresourceRange{
                .aspectMask = aspect_mask,
                .baseMipLevel = 0,
                .levelCount = VK_REMAINING_MIP_LEVELS,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        };
        cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       0, nullptr, nullptr, read_barriers);
        if (is_resolve) {
            cmdbuf.ResolveImage(src_image, VK_IMAGE_LAYOUT_GENERAL, dst_image, dst_layout,
                                MakeImageResolve(dst_region, src_region, dst_layers, src_layers));
        } else {
            const bool is_linear = filter == Fermi2D::Filter::Bilinear;
            const VkFilter vk_filter = is_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
            cmdbuf.BlitImage(
                src_image, VK_IMAGE_LAYOUT_GENERAL, dst_image, dst_layout,
                MakeImageBlit(dst_region, src_region, dst_layers, src_layers), vk_filter);
        }
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, vk::PIPELINE_STAGE_GRAPHICS_COMPUTE,
                       0, write_barrier);
    });
}

void TextureCacheRuntime::ConvertImage(Framebuffer* dst, ImageView& dst_view, ImageView& src_view) {
    if (!dst->RenderPass()) {
        return;
    }

    switch (dst_view.format) {
    case PixelFormat::R16_UNORM:
        if (src_view.format == PixelFormat::D16_UNORM) {
            return blit_image_helper.ConvertD16ToR16(dst, src_view);
        }
        break;
    case PixelFormat::A8B8G8R8_SRGB:
    case PixelFormat::B8G8R8A8_SRGB:
    case PixelFormat::B8G8R8A8_UNORM:
        if (src_view.format == PixelFormat::D32_FLOAT) {
            return blit_image_helper.ConvertD32FToABGR8(dst, src_view);
        }
        break;
    case PixelFormat::A8B8G8R8_UNORM:
        if (src_view.format == PixelFormat::X8_D24_UNORM) {
            return blit_image_helper.ConvertX8D24ToABGR8(dst, src_view);
        }
        if (src_view.format == PixelFormat::S8_UINT_D24_UNORM) {
            return blit_image_helper.ConvertD24S8ToABGR8(dst, src_view);
        }
        if (src_view.format == PixelFormat::D24_UNORM_S8_UINT) {
            return blit_image_helper.ConvertS8D24ToABGR8(dst, src_view);
        }
        if (src_view.format == PixelFormat::D32_FLOAT) {
            return blit_image_helper.ConvertD32FToABGR8(dst, src_view);
        }
        break;
    case PixelFormat::R32_FLOAT:
        if (src_view.format == PixelFormat::D32_FLOAT) {
            return blit_image_helper.ConvertD32ToR32(dst, src_view);
        }
        break;
    case PixelFormat::D16_UNORM:
        if (src_view.format == PixelFormat::R16_UNORM) {
            return blit_image_helper.ConvertR16ToD16(dst, src_view);
        }
        break;
    case PixelFormat::X8_D24_UNORM:
        if (src_view.format == PixelFormat::A8B8G8R8_UNORM) {
            return blit_image_helper.ConvertABGR8ToX8D24(dst, src_view);
        }
        break;
    case PixelFormat::S8_UINT_D24_UNORM:
        if (src_view.format == PixelFormat::A8B8G8R8_UNORM ||
            src_view.format == PixelFormat::B8G8R8A8_UNORM) {
            return blit_image_helper.ConvertABGR8ToD24S8(dst, src_view);
        }
        break;
    case PixelFormat::D32_FLOAT:
        if (src_view.format == PixelFormat::A8B8G8R8_UNORM ||
            src_view.format == PixelFormat::B8G8R8A8_UNORM ||
            src_view.format == PixelFormat::A8B8G8R8_SRGB ||
            src_view.format == PixelFormat::B8G8R8A8_SRGB) {
            return blit_image_helper.ConvertABGR8ToD32F(dst, src_view);
        }
        if (src_view.format == PixelFormat::R32_FLOAT) {
            return blit_image_helper.ConvertR32ToD32(dst, src_view);
        }
        break;
    case PixelFormat::D24_UNORM_S8_UINT:
        if (src_view.format == PixelFormat::A8B8G8R8_UNORM ||
            src_view.format == PixelFormat::B8G8R8A8_UNORM ||
            src_view.format == PixelFormat::A8B8G8R8_SRGB ||
            src_view.format == PixelFormat::B8G8R8A8_SRGB) {
            return blit_image_helper.ConvertABGR8ToD24S8(dst, src_view);
        }
        break;
    default:
        break;
    }

    if (src_view.format == PixelFormat::D32_FLOAT &&
        VideoCore::Surface::GetFormatType(dst_view.format) == SurfaceType::ColorTexture &&
        (dst_view.format == PixelFormat::B5G6R5_UNORM ||
         Settings::values.fix_bloom_effects.GetValue())) {
        const Region2D region{
            .start = {0, 0},
            .end = {static_cast<s32>(dst->RenderArea().width),
                    static_cast<s32>(dst->RenderArea().height)},
        };
        return blit_image_helper.BlitColor(dst, src_view, region, region,
                                        Tegra::Engines::Fermi2D::Filter::Point,
                                        Tegra::Engines::Fermi2D::Operation::SrcCopy);
    }

    LOG_DEBUG(Render_Vulkan, "Unimplemented texture conversion from {} to {} format type", src_view.format, dst_view.format);
}

VkFormat TextureCacheRuntime::GetSupportedFormat(VkFormat requested_format,
                                                VkFormatFeatureFlags required_features) const {
    if (requested_format == VK_FORMAT_A8B8G8R8_SRGB_PACK32 &&
        (required_features & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
        // Force valid depth format when sRGB requested in depth context
        return VK_FORMAT_D24_UNORM_S8_UINT;
    }
    return requested_format;
}

// Helper functions for format compatibility checks
bool TextureCacheRuntime::IsFormatDitherable(PixelFormat format) {
    switch (format) {
    case PixelFormat::B8G8R8A8_UNORM:
    case PixelFormat::A8B8G8R8_UNORM:
    case PixelFormat::B8G8R8A8_SRGB:
    case PixelFormat::A8B8G8R8_SRGB:
        return true;
    default:
        return false;
    }
}

bool TextureCacheRuntime::IsFormatScalable(PixelFormat format) {
    switch (format) {
    case PixelFormat::B8G8R8A8_UNORM:
    case PixelFormat::A8B8G8R8_UNORM:
    case PixelFormat::R16G16B16A16_FLOAT:
    case PixelFormat::R32G32B32A32_FLOAT:
        return true;
    default:
        return false;
    }
}

void TextureCacheRuntime::CopyImage(Image& dst, Image& src,
                                    std::span<const VideoCommon::ImageCopy> copies) {
    if (True((src.flags | dst.flags) & ImageFlagBits::CompactLayers) &&
        src.info.format != dst.info.format) {
        return;
    }
    boost::container::small_vector<VideoCommon::ImageCopy, 16> host_copies;
    copies = HostImageCopies(dst, src, copies, host_copies);
    if (copies.empty())
        return;

    if (ENABLE_MSAA_RESOLVE_CONSUME) {
        InvalidateResolveShadow(dst.Handle());
    }
    // As per the size-compatible formats section of vulkan, copy manually via ReinterpretImage
    // these images that aren't size-compatible
    if (BytesPerBlock(src.info.format) != BytesPerBlock(dst.info.format)) {
#ifdef _WIN32
        // On Windows, linear images cause device loss when used in image copies.
        // Tested with TitleID: 0x010067300059A00 (Mario + Rabbids Kingdom Battle)
        if (src.info.type == ImageType::Linear || dst.info.type == ImageType::Linear) {
            return;
        }
#endif
        auto oneCopy = VideoCommon::ImageCopy{
            .src_offset = VideoCommon::Offset3D(0, 0, 0),
            .dst_offset = VideoCommon::Offset3D(0, 0, 0),
            .extent = dst.info.size
        };
        return ReinterpretImage(dst, src, std::span{&oneCopy, 1});
    }
    boost::container::small_vector<VkImageCopy, 16> vk_copies(copies.size());
    const VkImageAspectFlags aspect_mask = dst.AspectMask();
    ASSERT(aspect_mask == src.AspectMask());

    std::ranges::transform(copies, vk_copies.begin(), [aspect_mask](const auto& copy) {
        return MakeImageCopy(copy, aspect_mask);
    });
    const VkImage dst_image = dst.Handle();
    const VkImage src_image = src.Handle();
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([dst_image, src_image, aspect_mask, vk_copies](vk::CommandBuffer cmdbuf) {
        RangedBarrierRange dst_range;
        RangedBarrierRange src_range;
        for (const VkImageCopy& copy : vk_copies) {
            dst_range.AddLayers(copy.dstSubresource);
            src_range.AddLayers(copy.srcSubresource);
        }
        const std::array pre_barriers{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange = src_range.SubresourceRange(aspect_mask),
            },
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange = dst_range.SubresourceRange(aspect_mask),
            },
        };
        const std::array post_barriers{
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = 0,
                .dstAccessMask = 0,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange = src_range.SubresourceRange(aspect_mask),
            },
            VkImageMemoryBarrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange = dst_range.SubresourceRange(aspect_mask),
            },
        };
        cmdbuf.PipelineBarrier(
                VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT,
                0, nullptr, nullptr, pre_barriers);
        cmdbuf.CopyImage(src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst_image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, vk_copies);
        cmdbuf.PipelineBarrier(
                VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                0, nullptr, nullptr, post_barriers);
    });
}

void TextureCacheRuntime::CopyImageMSAA(Image& dst, Image& src,
                                        std::span<const VideoCommon::ImageCopy> copies) {
    boost::container::small_vector<VideoCommon::ImageCopy, 16> host_copies;
    copies = HostImageCopies(dst, src, copies, host_copies);
    if (copies.empty())
        return;

    const bool msaa_to_non_msaa = src.info.num_samples > 1 && dst.info.num_samples == 1;
    const u32 num_samples = msaa_to_non_msaa ? src.info.num_samples : dst.info.num_samples;
    if (ENABLE_MSAA_RESOLVE_CONSUME && msaa_to_non_msaa && copies.size() == 1 &&
        src.info.format == dst.info.format) {
        const VideoCommon::ImageCopy& copy = copies.front();
        const ResolveShadow* const shadow = GetValidResolveShadow(src.Handle());
        if (shadow != nullptr && shadow->aspect_mask == dst.AspectMask() &&
            copy.src_offset.x == 0 && copy.src_offset.y == 0 &&
            copy.src_subresource.base_level == 0 &&
            static_cast<u32>(copy.extent.width) <= shadow->extent.width &&
            static_cast<u32>(copy.extent.height) <= shadow->extent.height &&
            static_cast<u32>(copy.src_subresource.base_layer + copy.src_subresource.num_layers) <=
                shadow->layers) {
            const VkImageAspectFlags aspect_mask = shadow->aspect_mask;
            VkPipelineStageFlags attachment_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            VkAccessFlags attachment_write = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            VkAccessFlags attachment_read_write =
                VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            if ((aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0) {
                attachment_stage = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                   VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                attachment_write = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                attachment_read_write = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            }
            const VkImage shadow_image = *shadow->image;
            const VkImage dst_image = dst.Handle();
            const VkImageCopy region{
                .srcSubresource{
                    .aspectMask = aspect_mask,
                    .mipLevel = 0,
                    .baseArrayLayer = static_cast<u32>(copy.src_subresource.base_layer),
                    .layerCount = static_cast<u32>(copy.src_subresource.num_layers),
                },
                .srcOffset = {0, 0, 0},
                .dstSubresource{
                    .aspectMask = aspect_mask,
                    .mipLevel = static_cast<u32>(copy.dst_subresource.base_level),
                    .baseArrayLayer = static_cast<u32>(copy.dst_subresource.base_layer),
                    .layerCount = static_cast<u32>(copy.dst_subresource.num_layers),
                },
                .dstOffset = {copy.dst_offset.x, copy.dst_offset.y, copy.dst_offset.z},
                .extent = {copy.extent.width, copy.extent.height, 1},
            };
            scheduler.RequestOutsideRenderPassOperationContext();
            scheduler.Record([shadow_image, dst_image, region, aspect_mask, attachment_stage,
                              attachment_write,
                              attachment_read_write](vk::CommandBuffer cmdbuf) {
                const std::array pre_barriers{
                    VkImageMemoryBarrier{
                        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                        .pNext = nullptr,
                        .srcAccessMask = attachment_write,
                        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .image = shadow_image,
                        .subresourceRange{aspect_mask, 0, VK_REMAINING_MIP_LEVELS, 0,
                                          VK_REMAINING_ARRAY_LAYERS},
                    },
                    VkImageMemoryBarrier{
                        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                        .pNext = nullptr,
                        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | attachment_write |
                                         VK_ACCESS_TRANSFER_WRITE_BIT,
                        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .image = dst_image,
                        .subresourceRange{aspect_mask, 0, VK_REMAINING_MIP_LEVELS, 0,
                                          VK_REMAINING_ARRAY_LAYERS},
                    },
                };
                const std::array post_barriers{
                    VkImageMemoryBarrier{
                        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                        .pNext = nullptr,
                        .srcAccessMask = 0,
                        .dstAccessMask = 0,
                        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .image = shadow_image,
                        .subresourceRange{aspect_mask, 0, VK_REMAINING_MIP_LEVELS, 0,
                                          VK_REMAINING_ARRAY_LAYERS},
                    },
                    VkImageMemoryBarrier{
                        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                        .pNext = nullptr,
                        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | attachment_read_write |
                                         VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .image = dst_image,
                        .subresourceRange{aspect_mask, 0, VK_REMAINING_MIP_LEVELS, 0,
                                          VK_REMAINING_ARRAY_LAYERS},
                    },
                };
                cmdbuf.PipelineBarrier(attachment_stage | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0, nullptr, nullptr,
                                       pre_barriers);
                cmdbuf.CopyImage(shadow_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst_image,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, region);
                cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, nullptr, nullptr,
                                       post_barriers);
            });
            return;
        }
    }
    const VkImageAspectFlags dst_aspect_mask = dst.AspectMask();
    if ((dst_aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0) {
        const bool copies_stencil = (dst_aspect_mask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0 &&
                                    device.IsExtShaderStencilExportSupported();
        blit_image_helper.CopyMSAADepth(render_pass_cache, dst.Handle(), dst.info.format,
                                        src.Handle(), src.info.format, num_samples, copies,
                                        copies_stencil, msaa_to_non_msaa);
        return;
    }
    if ((dst_aspect_mask & VK_IMAGE_ASPECT_COLOR_BIT) == 0) {
        UNIMPLEMENTED_MSG("Copying images with different samples is not supported.");
        return;
    }
    blit_image_helper.CopyMSAA(render_pass_cache, dst.Handle(), dst.info.format, src.Handle(),
                               src.info.format, num_samples, copies, msaa_to_non_msaa);
}

u64 TextureCacheRuntime::GetDeviceLocalMemory() const {
    return device.GetDeviceLocalMemory();
}

u64 TextureCacheRuntime::PooledImageBytes() const {
    ImagePool* const pool = ImagePoolEnabled() ? GetImagePool() : nullptr;
    if (pool == nullptr) {
        return 0;
    }
    std::scoped_lock lock{pool->mutex};
    return pool->RetainedBytes();
}

void TextureCacheRuntime::SetImagePoolCap(u64 cap_bytes) {
    if (ImagePool* const pool = ImagePoolEnabled() ? GetImagePool() : nullptr) {
        pool->SetCap(cap_bytes);
    }
}

void TextureCacheRuntime::TrimImagePool(u64 target_bytes) {
    if (ImagePool* const pool = ImagePoolEnabled() ? GetImagePool() : nullptr) {
        pool->Trim(target_bytes);
    }
}

u64 TextureCacheRuntime::GetDeviceMemoryUsage() const {
    return device.GetDeviceMemoryUsage();
}

u64 TextureCacheRuntime::CurrentTick() const noexcept {
    return scheduler.CurrentTick();
}

bool TextureCacheRuntime::IsFree(u64 tick) const noexcept {
    return scheduler.IsFree(tick);
}

u64 TextureCacheRuntime::GetDeviceMemoryBudget() const {
    return device.GetDeviceMemoryBudget();
}

u64 TextureCacheRuntime::GetDeviceHeapMemoryBudget() const {
    return device.GetDeviceHeapMemoryBudget();
}

u64 TextureCacheRuntime::GetDeviceMemorySlack() const {
    return device.GetDeviceMemorySlack();
}

u32 TextureCacheRuntime::GetMaxScaledExtent() const noexcept {
    return (std::min)({device.GetMaxImageDimension2D(), device.GetMaxFramebufferWidth(),
                       device.GetMaxFramebufferHeight()});
}

bool TextureCacheRuntime::CanDownloadMsaa(const VideoCommon::ImageInfo& info) const {
    const VkImageAspectFlags aspect_mask = ImageAspectMask(info.format);
    if ((aspect_mask & VK_IMAGE_ASPECT_COLOR_BIT) != 0) {
        return true;
    }
    if ((aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT) == 0) {
        return false;
    }
    if ((aspect_mask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0) {
        return device.IsExtShaderStencilExportSupported();
    }
    return true;
}

bool TextureCacheRuntime::CanReportMemoryUsage() const {
    return device.CanReportMemoryUsage();
}

void TextureCacheRuntime::LogMemoryStatistics() const {
    Vulkan::LogMemoryStatistics(device);
}

void TextureCacheRuntime::LogMemoryTrace() {
    LOG_INFO(Render_Vulkan, "Memory trace: staging upload {} MiB, download {} MiB, device {} MiB",
             staging_buffer_pool.CachedBytes(MemoryUsage::Upload) >> 20,
             staging_buffer_pool.CachedBytes(MemoryUsage::Download) >> 20,
             staging_buffer_pool.CachedBytes(MemoryUsage::DeviceLocal) >> 20);
    Vulkan::LogMemoryTrace(device);
}

bool TextureCacheRuntime::UseOpaqueAstcFormat() const {
    // EDEN_NX2_ASTC_BC1=0 keeps every re-compressed ASTC image in BC3.
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_ASTC_BC1");
        return value == nullptr || value[0] != '0';
    }();
    return enabled && !device.IsOptimalAstcSupported() &&
           Settings::GetAstcRecompression() == Settings::AstcRecompression::Bc3;
}

void TextureCacheRuntime::FlushDeferredClear() {
    scheduler.FlushDeferredClear();
}

VkImage TextureCacheRuntime::AcquireMsaaScratchImage(const VkImageCreateInfo& image_ci) {
    const MsaaScratchKey key{
        .format = image_ci.format,
        .type = image_ci.imageType,
        .width = image_ci.extent.width,
        .height = image_ci.extent.height,
        .depth = image_ci.extent.depth,
        .levels = image_ci.mipLevels,
        .layers = image_ci.arrayLayers,
        .usage = image_ci.usage,
        .flags = image_ci.flags,
    };
    for (MsaaScratchImage& scratch : msaa_scratch_images) {
        if (scratch.key != key || !scheduler.IsFree(scratch.tick)) {
            continue;
        }
        scratch.tick = (std::numeric_limits<u64>::max)();
        scratch.unused_frames = 0;
        return *scratch.image;
    }
    MsaaScratchImage scratch{
        .key = key,
        .image = memory_allocator.CreateImage(image_ci),
        .tick = (std::numeric_limits<u64>::max)(),
        .unused_frames = 0,
    };
    const VkImage handle = *scratch.image;
    msaa_scratch_images.push_back(std::move(scratch));
    return handle;
}

void TextureCacheRuntime::ReleaseMsaaScratchImage(VkImage image) {
    for (MsaaScratchImage& scratch : msaa_scratch_images) {
        if (*scratch.image == image) {
            scratch.tick = scheduler.CurrentTick();
            return;
        }
    }
}

bool TextureCacheRuntime::DepthImageReuseEnabled() const {
    return VideoCommon::AllowDepthImageReuse(Settings::GetCurrentProgramID(),
                                            device.GetDriverID() == VK_DRIVER_ID_MESA_RADV,
                                            CanReportMemoryUsage());
}

bool TextureCacheRuntime::PrepareDepthImageRetirement(bool under_pressure) {
    using namespace Common::Literals;
    const auto commit_room = Common::GetProcessCommitRoom();
    const bool clear_pool = under_pressure || (commit_room && *commit_room < 1_GiB);
    decltype(depth_image_pool->TakeEntries()) evicted;
    {
        std::scoped_lock lk{transient_pool_mutex};
        if (!depth_image_pool || !DepthImageReuseEnabled()) {
            return false;
        }
        if (clear_pool) {
            evicted = depth_image_pool->TakeEntries();
            return false;
        }
    }
    return true;
}

void TextureCacheRuntime::RetireDepthImage(Image& image) {
    std::scoped_lock lk{transient_pool_mutex};
    if (depth_image_pool) {
        image.RecycleDepthImage(*depth_image_pool);
    }
}

vk::Image TextureCacheRuntime::AcquireDepthImage(const ImageInfo& info) {
    if (!DepthImageReuseEnabled()) {
        return {};
    }
    if (const auto key = DepthImageKey(info)) {
        std::scoped_lock lk{transient_pool_mutex};
        if (depth_image_pool) {
            return depth_image_pool->Acquire(*key);
        }
    }
    return {};
}

bool TextureCacheRuntime::TransientImageReuseEnabled() const {
    if (ImagePoolEnabled()) {
        return false;
    }
    std::scoped_lock lk{transient_pool_mutex};
    return transient_image_pool.has_value();
}

u64 TextureCacheRuntime::TransientImagePoolBytes() const noexcept {
    std::scoped_lock lk{transient_pool_mutex};
    u64 bytes = 0;
    if (transient_image_pool) {
        bytes += transient_image_pool->Bytes();
    }
    if (depth_image_pool) {
        bytes += depth_image_pool->Bytes();
    }
    return bytes;
}

bool TextureCacheRuntime::ReclaimTransientImages() noexcept {
    decltype(transient_image_pool->TakeEntries()) evicted_transient;
    decltype(depth_image_pool->TakeEntries()) evicted_depth;
    bool freed = false;
    {
        std::scoped_lock lk{transient_pool_mutex};
        if (transient_image_pool && transient_image_pool->Bytes() != 0) {
            evicted_transient = transient_image_pool->TakeEntries();
            freed = true;
        }
        if (depth_image_pool && depth_image_pool->Bytes() != 0) {
            evicted_depth = depth_image_pool->TakeEntries();
            freed = true;
        }
    }
    return freed;
}

u8 TextureCacheRuntime::GetFormatViewCaps(VkFormat vk_format) {
    if (const auto it = format_view_caps.find(vk_format); it != format_view_caps.end()) {
        return it->second;
    }
    u8 caps = 0;
    if (device.ApiVersion() >= VK_API_VERSION_1_3) {
        const VkFormatProperties3 properties3 =
            device.GetPhysical().GetFormatProperties3(vk_format);
        if ((properties3.optimalTilingFeatures &
             VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_DEPTH_COMPARISON_BIT) != 0) {
            caps |= 1u;
        }
        if ((properties3.optimalTilingFeatures &
             VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_MINMAX_BIT) != 0) {
            caps |= 2u;
        }
    } else {
        caps |= 1u;
        if ((device.GetPhysical().GetFormatProperties(vk_format).optimalTilingFeatures &
             VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_MINMAX_BIT) != 0) {
            caps |= 2u;
        }
    }
    format_view_caps.emplace(vk_format, caps);
    return caps;
}

bool TextureCacheRuntime::PrepareTransientImageRetirement(bool hard_pressure, bool soft_pressure,
                                                          u64 headroom_bytes) {
    using namespace Common::Literals;
    decltype(transient_image_pool->TakeEntries()) evicted;
    {
        std::scoped_lock lk{transient_pool_mutex};
        if (!transient_image_pool) {
            return false;
        }
        if (hard_pressure || transient_image_commit_low) {
            evicted = transient_image_pool->TakeEntries();
            transient_pool_soft_capped = false;
            return false;
        }
        if (soft_pressure) {
            const u64 min_bytes = resolution.active ? 96_MiB : 64_MiB;
            const u64 target_bytes = (std::min)(transient_pool_normal_bytes,
                                                (std::max)(min_bytes, headroom_bytes / 2));
            const size_t target_images = resolution.active ? 192U : 128U;
            const u64 target_age = resolution.active ? 24U : 20U;
            if (!transient_pool_soft_capped || transient_pool_configured_bytes != target_bytes ||
                transient_pool_configured_images != target_images ||
                transient_pool_configured_age != target_age) {
                transient_pool_soft_capped = true;
                transient_pool_configured_bytes = target_bytes;
                transient_pool_configured_images = target_images;
                transient_pool_configured_age = target_age;
                transient_image_pool->Configure(target_bytes, target_images, target_age);
            }
            return true;
        }
        if (transient_pool_soft_capped ||
            transient_pool_configured_bytes != transient_pool_normal_bytes ||
            transient_pool_configured_images != transient_pool_normal_images ||
            transient_pool_configured_age != transient_pool_normal_age) {
            transient_pool_soft_capped = false;
            transient_pool_configured_bytes = transient_pool_normal_bytes;
            transient_pool_configured_images = transient_pool_normal_images;
            transient_pool_configured_age = transient_pool_normal_age;
            transient_image_pool->Configure(transient_pool_normal_bytes,
                                            transient_pool_normal_images,
                                            transient_pool_normal_age);
        }
    }
    return true;
}

void TextureCacheRuntime::RetireTransientImages(Image& image) {
    std::scoped_lock lk{transient_pool_mutex};
    if (transient_image_pool) {
        image.RecycleTransientImages(*transient_image_pool);
    }
}

vk::Image TextureCacheRuntime::AcquireTransientImage(
    const VideoCommon::TransientImageReuseKey& key) {
    if (!key.IsValid()) {
        return {};
    }
    std::scoped_lock lk{transient_pool_mutex};
    if (transient_image_pool) {
        return transient_image_pool->Acquire(key);
    }
    return {};
}

void TextureCacheRuntime::TickFrame() {
    if (ImagePoolEnabled()) {
        if (ImagePool* const pool = GetImagePool()) {
            pool->Maintain();
        } else if (!std::exchange(image_pool_absence_logged, true)) {
            LOG_WARNING(Render_Vulkan, "Image pool not made (no memory for it): images are made "
                                       "and destroyed as without EDEN_NX2_IMAGE_POOL");
        }
    }
    using namespace Common::Literals;
    {
        decltype(depth_image_pool->TakeEntries()) evicted_depth;
        decltype(transient_image_pool->TakeEntries()) evicted_transient;
        const bool depth_enabled = DepthImageReuseEnabled();
        const bool image_pool_enabled = ImagePoolEnabled();
        const bool check_transient =
            !transient_image_reuse_checked || transient_image_pool_frames % 60 == 0;
        const u64 budget = check_transient && CanReportMemoryUsage() ? GetDeviceMemoryBudget() : 0;
        const auto commit_room = check_transient ? Common::GetProcessCommitRoom() : std::nullopt;
        std::scoped_lock lk{transient_pool_mutex};
        if (depth_enabled) {
            if (!depth_image_pool) {
                depth_image_pool.emplace();
                depth_image_pool_frames = 0;
            }
            depth_image_pool->Tick();
            if (VideoCommon::StutterTrace::Enabled() && ++depth_image_pool_frames % 120 == 0) {
                LOG_INFO(Render_Vulkan,
                         "Depth image reuse: frame={} hits={} misses={} recycled={} held={} charged_mib={:.1f}",
                         depth_image_pool_frames, depth_image_pool->Hits(),
                         depth_image_pool->Misses(), depth_image_pool->Recycled(),
                         depth_image_pool->Size(),
                         static_cast<double>(depth_image_pool->Bytes()) / 1_MiB);
            }
        } else if (depth_image_pool) {
            evicted_depth = depth_image_pool->TakeEntries();
            depth_image_pool.reset();
        }
        if (check_transient) {
            transient_image_reuse_checked = true;
            transient_image_commit_low = commit_room && *commit_room < 1_GiB;
            transient_image_reuse_allowed = budget >= 5500_MiB && !image_pool_enabled;
            if (transient_image_reuse_allowed) {
                if (!transient_image_pool) {
                    transient_image_pool.emplace();
                    transient_image_pool_frames = 0;
                }
                if (budget >= 16000_MiB) {
                    transient_pool_normal_bytes = 1024_MiB;
                    transient_pool_normal_images = 512;
                    transient_pool_normal_age = 120;
                } else if (budget >= 9000_MiB) {
                    transient_pool_normal_bytes = 512_MiB;
                    transient_pool_normal_images = 384;
                    transient_pool_normal_age = 90;
                } else {
                    transient_pool_normal_bytes = resolution.active ? 320_MiB : 192_MiB;
                    transient_pool_normal_images = resolution.active ? 256U : 192U;
                    transient_pool_normal_age = 60;
                }
                if (!transient_pool_soft_capped &&
                    (transient_pool_configured_bytes != transient_pool_normal_bytes ||
                     transient_pool_configured_images != transient_pool_normal_images ||
                     transient_pool_configured_age != transient_pool_normal_age)) {
                    transient_pool_configured_bytes = transient_pool_normal_bytes;
                    transient_pool_configured_images = transient_pool_normal_images;
                    transient_pool_configured_age = transient_pool_normal_age;
                    transient_image_pool->Configure(transient_pool_normal_bytes,
                                                    transient_pool_normal_images,
                                                    transient_pool_normal_age);
                }
            }
        }
        if (transient_image_reuse_allowed) {
            if (!transient_image_pool) {
                transient_image_pool.emplace();
                transient_image_pool_frames = 0;
            }
            transient_image_pool->Tick();
            ++transient_image_pool_frames;
            if (VideoCommon::StutterTrace::Enabled() && transient_image_pool_frames % 120 == 0) {
                LOG_INFO(Render_Vulkan,
                         "Transient image reuse: frame={} hits={} misses={} recycled={} held={} charged_mib={:.1f}",
                         transient_image_pool_frames, transient_image_pool->Hits(),
                         transient_image_pool->Misses(), transient_image_pool->Recycled(),
                         transient_image_pool->Size(),
                         static_cast<double>(transient_image_pool->Bytes()) / 1_MiB);
            }
        } else {
            ++transient_image_pool_frames;
            if (transient_image_pool) {
                evicted_transient = transient_image_pool->TakeEntries();
                transient_image_pool.reset();
            }
        }
    }
    // Descriptor allocation/capture can submit between the copy and the draw. Retire at the
    // frame boundary, after all consuming draws, rather than using the copy's submission tick.
    for (auto& snapshot : color_feedback_snapshots) {
        if (std::exchange(snapshot.used_this_frame, false)) {
            snapshot.tick = scheduler.CurrentTick();
        }
    }
    std::erase_if(color_feedback_snapshots, [this](ColorFeedbackSnapshot& snapshot) {
        return scheduler.IsFree(snapshot.tick) && ++snapshot.unused_frames > 60;
    });
    while (!pending_byte_addressed_shadows.empty() &&
           scheduler.IsFree(pending_byte_addressed_shadows.front().tick)) {
        pending_byte_addressed_shadows.pop_front();
    }
    static constexpr u32 MAX_UNUSED_SCRATCH_FRAMES = 60;
    u64 free_bytes{};
    for (const PendingTranscode& t : free_transcodes) {
        free_bytes += t.DecodeBytes();
    }
    while (!pending_transcodes.empty() && scheduler.IsFree(pending_transcodes.front().tick)) {
        PendingTranscode& done = pending_transcodes.front();
        const u64 bytes = done.DecodeBytes();
        if (free_bytes + bytes <= MaxFreeTranscodeBytes) {
            done.unused_frames = 0;
            free_bytes += bytes;
            free_transcodes.push_back(std::move(done));
        }
        pending_transcodes.pop_front();
    }
    std::erase_if(free_transcodes, [](PendingTranscode& t) {
        return ++t.unused_frames > MAX_UNUSED_SCRATCH_FRAMES;
    });
    std::erase_if(msaa_scratch_images, [this](MsaaScratchImage& scratch) {
        if (!scheduler.IsFree(scratch.tick)) {
            scratch.unused_frames = 0;
            return false;
        }
        return ++scratch.unused_frames > MAX_UNUSED_SCRATCH_FRAMES;
    });
    std::erase_if(pending_resolve_shadows, [this](const auto& pending) {
        return scheduler.IsFree(pending.first);
    });
}

Image::Image(TextureCacheRuntime& runtime_, const ImageInfo& info_, GPUVAddr gpu_addr_,
             VAddr cpu_addr_)
    : VideoCommon::ImageBase(info_, gpu_addr_, cpu_addr_), scheduler{&runtime_.scheduler},
      runtime{&runtime_},
      aspect_mask(ImageAspectMask(info.format)) {
    const Device& device = runtime_.device;
    const bool layered = UsesSparseLayers(device, info, gpu_addr_);
    const bool sparse_tiles = UsesSparseTiles(device, info, gpu_addr_);
    const bool unwritten = !layered && !sparse_tiles && IsUnwrittenSparse(device, info, gpu_addr_);
    const auto view_formats = IsHugeAstcArray(device, info) || IsUnevenMipRgba8Astc(device, info)
                                  ? std::span<const VkFormat>{HugeAstcViewFormats}
                              : IsOpaqueBc1Astc(device, info)
                                  ? std::span<const VkFormat>{OpaqueAstcViewFormats}
                                  : runtime_.ViewFormats(info.format);
    const auto format_override = AstcHostFormat(device, info);
    const auto make = [&](const ImageInfo& host, bool sparse = false, bool aliased = false) {
        // Each call leaves pool_key describing the image it returns, or invalid for an unbacked
        // one, so the key always matches whichever of these ends up as original_image.
        // An image of 64 MiB or more in guest memory does not take from the pool (the pool's key
        // is the host shape alone, which a smaller image may share). It still gets its key, so
        // that the pool declines and counts it when it is destroyed.
        return MakeImage(device, runtime_.memory_allocator, host, view_formats, format_override,
                         sparse, aliased, true, &pool_key, &recycled,
                         ImagePool::KeepsGuestSize(guest_size_bytes));
    };
    const ImageInfo host = TrimmedHostInfo(device, info, host_level_offset);
    if (!layered && !sparse_tiles && !unwritten) {
        original_image = runtime_.AcquireDepthImage(host);
        if (!format_override && runtime_.TransientImageReuseEnabled()) {
            original_reuse_key = MakeTransientImageReuseKey(device, host, view_formats);
            if (!original_image && original_reuse_key.IsValid()) {
                original_image = runtime_.AcquireTransientImage(original_reuse_key);
            }
        }
        if (original_image) {
            recycled = true;
        }
    }
    if (!original_image) {
        original_image = make(host, layered || sparse_tiles || unwritten,
                              sparse_tiles && SparseTilesModeOf(device) == SparseTilesMode::Aliased);
    }
    if (original_image.IsUnbacked()) {
        if (layered && InitSparseLayers()) {
            flags |= ImageFlagBits::Unbacked | ImageFlagBits::SparseLayers;
        } else if (sparse_tiles && InitSparseTiles()) {
            flags |= ImageFlagBits::Unbacked | ImageFlagBits::SparseTiles;
        } else if (unwritten) {
            flags |= ImageFlagBits::Unbacked | ImageFlagBits::UnwrittenSparse;
        } else {
            original_image = {};
            sparse_layers.Release();
            original_image = make(host);
        }
    }
    if (OutOfMemory() && CanCompactLayers(device, info, gpu_addr_)) {
        const u32 host_levels = HostMipCount(info);
        const u32 first_level =
            CompactFirstMip(info.size.width, info.size.height, host_levels, info.resources.layers,
                            VideoCore::Surface::DefaultBlockWidth(info.format),
                            VideoCore::Surface::DefaultBlockHeight(info.format));
        for (u32 level = first_level; level < host_levels; ++level) {
            ImageInfo compact = host;
            compact.size.width = (std::max)(info.size.width >> level, 1U);
            compact.size.height = (std::max)(info.size.height >> level, 1U);
            compact.resources.levels = static_cast<s32>(host_levels - level);
            original_image = make(compact);
            if (original_image) {
                host_level_offset = level;
                flags |= ImageFlagBits::CompactLayers;
                LOG_WARNING(Render_Vulkan,
                            "{} array at {:#x}: keeping mips {}+ ({}x{}, {} layers) in backed "
                            "memory",
                            IsPixelFormatASTC(info.format) ? "ASTC" : "BC6H", gpu_addr_, level,
                            compact.size.width, compact.size.height, compact.resources.layers);
                break;
            }
        }
    }
    if (OutOfMemory()) {
        return;
    }
    if (host_level_offset != 0) {
        flags |= VideoCommon::ImageFlagBits::TrimmedLevels;
    }
    if (host_level_offset == 0 && info.type == ImageType::e2D && info.resources.layers > 1 &&
        u64{info.size.width} * info.size.height * info.size.depth * info.resources.layers >
            MaxBackedImageTexels) {
        // Backed densely only because the allocator admitted it (nothing sparse could hold it, and
        // a discrete card would have rejected it): stream its layers instead of re-uploading all of
        // it whenever the guest writes one.
        flags |= VideoCommon::ImageFlagBits::StreamedLayers;
    }
    if (IsHugeAstcArray(runtime->device, info)) {
        flags |= VideoCommon::ImageFlagBits::AcceleratedUpload;
        flags |= VideoCommon::ImageFlagBits::Converted;
        flags |= VideoCommon::ImageFlagBits::CostlyLoad;
    } else if (IsPixelFormatASTC(info.format) && !runtime->device.IsOptimalAstcSupported()) {
        switch (Settings::values.accelerate_astc.GetValue()) {
        case Settings::AstcDecodeMode::Gpu:
            if (WillUseAcceleratedAstcDecode(runtime->device, info) ||
                WillUseGpuBcnTranscode(runtime->device, info)) {
                flags |= VideoCommon::ImageFlagBits::AcceleratedUpload;
            }
            if (IsUnevenMipRgba8Astc(runtime->device, info)) {
                static std::atomic<u32> uneven_images{0};
                const u32 count = ++uneven_images;
                if (count <= 4 || (count & (count - 1)) == 0) {
                    LOG_INFO(Render_Vulkan,
                             "ASTC {}x{}x{} with {} levels kept as RGBA8 (uneven BC block mips), "
                             "{} images so far",
                             info.size.width, info.size.height, info.resources.layers,
                             info.resources.levels, count);
                }
            }
            break;
        case Settings::AstcDecodeMode::CpuAsynchronous:
            flags |= VideoCommon::ImageFlagBits::AsynchronousDecode;
            break;
        default:
            break;
        }
        flags |= VideoCommon::ImageFlagBits::Converted;
        flags |= VideoCommon::ImageFlagBits::CostlyLoad;
    }
    if (IsPixelFormatBCn(info.format) && !runtime->device.IsOptimalBcnSupported()) {
        flags |= VideoCommon::ImageFlagBits::Converted;
        flags |= VideoCommon::ImageFlagBits::CostlyLoad;
    }
    if (runtime->device.NamesObjects()) {
        original_image.SetObjectNameEXT(VideoCommon::Name(*this).c_str());
    }
    current_image = &Image::original_image;
    const s32 host_levels =
        static_cast<s32>(HostMipCount(info)) - static_cast<s32>(host_level_offset);
    storage_image_views.resize(host_levels);
    if (WillUseAcceleratedAstcDecode(runtime->device, info)) {
        const auto& logical = device.GetLogical();
        const VkFormat storage_format = VK_FORMAT_A8B8G8R8_UNORM_PACK32;
        for (s32 level = 0; level < host_levels; ++level) {
            storage_image_views[level] =
                MakeStorageView(logical, level, *original_image, storage_format);
        }
    }
}

Image::Image(const VideoCommon::NullImageParams& params) : VideoCommon::ImageBase{params} {}

Image::~Image() {
    if (ENABLE_MSAA_RESOLVE_CONSUME && runtime != nullptr) {
        if (original_image) {
            runtime->EraseResolveShadow(*original_image);
        }
        if (scaled_image) {
            runtime->EraseResolveShadow(*scaled_image);
        }
    }
    if (pool_allowed && pool_key.valid && original_image && !original_image.IsUnbacked() &&
        ImagePoolEnabled()) {
        // Put does not throw (an image it cannot keep is destroyed). The pool exists: the key is
        // valid only if it did when this image was made, and it is kept for good once made.
        const u64 size = original_image.GetMemoryBlock().size;
        if (ImagePool* const pool = GetImagePool()) {
            pool->Put(pool_key, std::move(original_image), size, guest_size_bytes);
        }
    }
}

void Image::RecycleDepthImage(VideoCommon::DepthImageReusePool<vk::Image>& pool) {
    const auto key = DepthImageKey(info);
    if (!key || host_level_offset != 0 ||
        True(flags & (VideoCommon::ImageFlagBits::Remapped | VideoCommon::ImageFlagBits::Sparse))) {
        return;
    }
    if (!original_image || original_image.IsUnbacked() || sparse_layers.allocator != nullptr ||
        scaled_image || compute_unswizzle_buffer || scale_framebuffer || normal_framebuffer ||
        scale_view || normal_view) {
        return;
    }
    const auto has_view = [](const vk::ImageView& view) { return static_cast<bool>(view); };
    if (std::ranges::any_of(storage_image_views, has_view) ||
        std::ranges::any_of(storage_layer_views, has_view)) {
        return;
    }
    const auto memory = original_image.GetMemoryBlock();
    const VkImage handle = *original_image;
    if (pool.Recycle(*key, original_image, (std::max)(memory.size, memory.block_size)) &&
        ENABLE_MSAA_RESOLVE_CONSUME) {
        runtime->EraseResolveShadow(handle);
    }
}

void Image::RecycleTransientImages(VideoCommon::TransientImageReusePool<vk::Image>& pool) {
    if (host_level_offset != 0 ||
        True(flags & (VideoCommon::ImageFlagBits::Remapped | VideoCommon::ImageFlagBits::Sparse |
                      VideoCommon::ImageFlagBits::Unbacked)) ||
        sparse_layers.allocator != nullptr || compute_unswizzle_buffer) {
        return;
    }
    const bool can_original =
        original_image && !original_image.IsUnbacked() && original_reuse_key.IsValid();
    const bool can_scaled =
        scaled_image && !scaled_image.IsUnbacked() && scaled_reuse_key.IsValid();
    if (!can_original && !can_scaled) {
        return;
    }
    // Destroy views and framebuffers attached to these images before pooling the VkImage handles.
    scale_framebuffer.reset();
    normal_framebuffer.reset();
    scale_view.reset();
    normal_view.reset();
    storage_image_views.clear();
    storage_layer_views.clear();

    if (can_original) {
        const auto memory = original_image.GetMemoryBlock();
        const VkImage handle = *original_image;
        if (pool.Recycle(original_reuse_key, original_image, memory.size) &&
            ENABLE_MSAA_RESOLVE_CONSUME && runtime != nullptr) {
            runtime->EraseResolveShadow(handle);
        }
    }
    if (can_scaled) {
        const auto memory = scaled_image.GetMemoryBlock();
        const VkImage handle = *scaled_image;
        if (pool.Recycle(scaled_reuse_key, scaled_image, memory.size) &&
            ENABLE_MSAA_RESOLVE_CONSUME && runtime != nullptr) {
            runtime->EraseResolveShadow(handle);
        }
    }
}

void Image::AllocateComputeUnswizzleBuffer(u32 max_slices) {
    using VideoCore::Surface::BytesPerBlock;

    const u32 block_bytes  = BytesPerBlock(info.format); // 8 for BC1, 16 for BC6H
    const u32 block_width  = 4;
    const u32 block_height = 4;

    // BCn is 4x4x1 blocks
    const u32 blocks_x = (info.size.width  + block_width  - 1) / block_width;
    const u32 blocks_y = (info.size.height + block_height - 1) / block_height;
    const u32 blocks_z = (std::min)(max_slices, info.size.depth);

    const u64 block_count =
        static_cast<u64>(blocks_x) *
        static_cast<u64>(blocks_y) *
        static_cast<u64>(blocks_z);

    const VkDeviceSize required_size = block_count * block_bytes;
    if (has_compute_unswizzle_buffer && required_size <= compute_unswizzle_buffer_size) {
        return;
    }

    compute_unswizzle_buffer_size = required_size;

    VkBufferCreateInfo ci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .size = compute_unswizzle_buffer_size,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };

    compute_unswizzle_buffer =
        runtime->memory_allocator.CreateBuffer(ci, MemoryUsage::DeviceLocal);

    has_compute_unswizzle_buffer = true;
}

void Image::UploadMemory(VkBuffer buffer, VkDeviceSize offset,
                         std::span<const VideoCommon::BufferImageCopy> copies) {
    boost::container::small_vector<VideoCommon::BufferImageCopy, 16> host_copies;
    if (HostMipLevels() < static_cast<u32>(info.resources.levels)) {
        VideoCommon::AppendHostMipEntries(
            copies, host_copies, HostMipLevels(),
            [](const auto& copy) { return copy.image_subresource.base_level; });
        copies = host_copies;
        if (copies.empty())
            return;
    }

    // TODO: Move this to another API
    if (ENABLE_MSAA_RESOLVE_CONSUME && runtime != nullptr) {
        runtime->InvalidateResolveShadow(Handle());
    }
    const bool is_rescaled = True(flags & ImageFlagBits::Rescaled);
    if (is_rescaled) {
        ScaleDown(true);
    }

    const bool msaa_upload_is_depth = (aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
    const bool wants_msaa_upload = info.num_samples > 1
        && ((aspect_mask & VK_IMAGE_ASPECT_COLOR_BIT) != 0 || msaa_upload_is_depth);

    if (wants_msaa_upload) {
        const bool msaa_upload_copies_stencil =
            msaa_upload_is_depth && (aspect_mask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0 &&
            runtime->device.IsExtShaderStencilExportSupported();
        VkImageAspectFlags upload_aspect_mask = aspect_mask;
        if (msaa_upload_is_depth) {
            upload_aspect_mask = VK_IMAGE_ASPECT_DEPTH_BIT;
            if (msaa_upload_copies_stencil) {
                upload_aspect_mask |= VK_IMAGE_ASPECT_STENCIL_BIT;
            }
        }
        const VkImageCreateInfo image_ci = MakeMsaaScratchImageCreateInfo(
            runtime->device, info, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        const VkImage temp_vk_image = runtime->AcquireMsaaScratchImage(image_ci);

        scheduler->RequestOutsideRenderPassOperationContext();
        auto vk_copies = TransformBufferImageCopies(copies, offset, upload_aspect_mask);
        const VkBuffer src_buffer = buffer;
        const VkImageAspectFlags vk_aspect_mask = upload_aspect_mask;

        scheduler->Record([src_buffer, temp_vk_image, vk_aspect_mask,
                           vk_copies](vk::CommandBuffer cmdbuf) {
            CopyBufferToImage(cmdbuf, src_buffer, temp_vk_image, vk_aspect_mask, false, vk_copies);
        });

        const auto [samples_x, samples_y] = VideoCommon::SamplesLog2(info.num_samples);
        boost::container::small_vector<VideoCommon::ImageCopy, 16> image_copies;
        image_copies.reserve(copies.size());
        for (const auto& copy : copies) {
            VideoCommon::ImageCopy image_copy{};
            image_copy.src_offset = {0, 0, 0};
            image_copy.dst_offset = {copy.image_offset.x >> samples_x,
                                     copy.image_offset.y >> samples_y, copy.image_offset.z};
            image_copy.src_subresource = copy.image_subresource;
            image_copy.dst_subresource = copy.image_subresource;
            image_copy.extent = {copy.image_extent.width >> samples_x,
                                 copy.image_extent.height >> samples_y, copy.image_extent.depth};
            image_copies.push_back(image_copy);
        }

        if (msaa_upload_is_depth) {
            runtime->blit_image_helper.CopyMSAADepth(runtime->render_pass_cache, Handle(),
                                                     info.format, temp_vk_image, info.format,
                                                     info.num_samples,
                                                     {image_copies.data(), image_copies.size()},
                                                     msaa_upload_copies_stencil, false);
        } else {
            runtime->blit_image_helper.CopyMSAA(runtime->render_pass_cache, Handle(), info.format,
                                                temp_vk_image, info.format, info.num_samples,
                                                {image_copies.data(), image_copies.size()}, false);
        }
        initialized = true;
        runtime->ReleaseMsaaScratchImage(temp_vk_image);

        if (is_rescaled) {
            ScaleUp();
        }
        return;
    }

    if (info.num_samples > 1) {
        if (is_rescaled) {
            ScaleUp();
        }
        return;
    }

    scheduler->RequestOutsideRenderPassOperationContext();
    auto vk_copies = TransformBufferImageCopies(copies, offset, aspect_mask);
    const VkBuffer src_buffer = buffer;
    const VkImage vk_image = *original_image;
    const VkImageAspectFlags vk_aspect_mask = aspect_mask;
    const bool compact = True(flags & ImageFlagBits::CompactLayers);
    if (compact) {
        runtime->TransitionImageLayout(*this);
    }
    const bool was_initialized = std::exchange(initialized, true);

    scheduler->Record([src_buffer, vk_image, vk_aspect_mask, was_initialized,
                       vk_copies](vk::CommandBuffer cmdbuf) {
        CopyBufferToImage(cmdbuf, src_buffer, vk_image, vk_aspect_mask, was_initialized, vk_copies);
    });

    if (is_rescaled) {
        ScaleUp();
    }
}

void Image::UploadMemory(const StagingBufferRef& map, std::span<const BufferImageCopy> copies) {
    UploadMemory(map.buffer, map.offset, copies);
}

VkFormat Image::PackedDepthStencilHostFormat() const {
    if (info.num_samples != 1 || (info.format != PixelFormat::S8_UINT_D24_UNORM &&
                                  info.format != PixelFormat::D24_UNORM_S8_UINT)) {
        return VK_FORMAT_UNDEFINED;
    }
    const auto format =
        MaxwellToVK::SurfaceFormat(runtime->device, FormatType::Optimal, false, info.format).format;
    return format == VK_FORMAT_D24_UNORM_S8_UINT || format == VK_FORMAT_D32_SFLOAT_S8_UINT
               ? format
               : VK_FORMAT_UNDEFINED;
}

bool Image::CanPackDepthStencil() const {
    return PackedDepthStencilHostFormat() != VK_FORMAT_UNDEFINED;
}

void Image::DownloadMemory(VkBuffer buffer, size_t offset,
                           std::span<const VideoCommon::BufferImageCopy> copies) {
    std::array buffer_handles{
        buffer,
    };
    std::array buffer_offsets{
        offset,
    };
    DownloadMemory(buffer_handles, buffer_offsets, copies);
}

void Image::DownloadMemory(std::span<VkBuffer> buffers_span, std::span<size_t> offsets_span,
                            std::span<const VideoCommon::BufferImageCopy> copies) {
    boost::container::small_vector<VideoCommon::BufferImageCopy, 16> host_copies;
    if (HostMipLevels() < static_cast<u32>(info.resources.levels)) {
        VideoCommon::AppendHostMipEntries(
            copies, host_copies, HostMipLevels(),
            [](const auto& copy) { return copy.image_subresource.base_level; });
        copies = host_copies;
    }
    if (copies.empty()) {
        return;
    }

    if (!original_image) {
        LOG_CRITICAL(Render_Vulkan, "Missing image at download: gpu={:#x}, cpu={:#x}, type={}, format={}, flags={:#x}, size={}, dimensions={}x{}",
                     gpu_addr, cpu_addr, static_cast<u32>(info.type), static_cast<u32>(info.format),
                     static_cast<u32>(flags), unswizzled_size_bytes, info.size.width, info.size.height);
    }
    const bool is_rescaled = True(flags & ImageFlagBits::Rescaled);
    if (is_rescaled) {
        ScaleDown();
    }

    if (info.num_samples > 1) {
        if (runtime->CanDownloadMsaa(info)) {
            const bool msaa_download_is_depth =
                (aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
            const bool msaa_download_copies_stencil =
                msaa_download_is_depth && (aspect_mask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0 &&
                runtime->device.IsExtShaderStencilExportSupported();
            VkImageUsageFlags scratch_usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            if (msaa_download_is_depth) {
                scratch_usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
            } else {
                scratch_usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            }
            const VkImageCreateInfo image_ci =
                MakeMsaaScratchImageCreateInfo(runtime->device, info, scratch_usage);
            const VkImage temp_vk_image = runtime->AcquireMsaaScratchImage(image_ci);

            const VkImageAspectFlags temp_aspect_mask = aspect_mask;
            const VkAccessFlags attachment_access =
                msaa_download_is_depth ? (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT)
                                       : (VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
            const VkPipelineStageFlags attachment_stage =
                msaa_download_is_depth ? (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                          VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT)
                                       : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;

            scheduler->RequestOutsideRenderPassOperationContext();
            scheduler->Record([temp_vk_image, temp_aspect_mask, attachment_access,
                               attachment_stage](vk::CommandBuffer cmdbuf) {
                const VkImageMemoryBarrier init_barrier{
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .pNext = nullptr,
                    .srcAccessMask = 0,
                    .dstAccessMask = attachment_access,
                    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = temp_vk_image,
                    .subresourceRange{
                        .aspectMask = temp_aspect_mask,
                        .baseMipLevel = 0,
                        .levelCount = VK_REMAINING_MIP_LEVELS,
                        .baseArrayLayer = 0,
                        .layerCount = VK_REMAINING_ARRAY_LAYERS,
                    },
                };
                cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, attachment_stage, 0,
                                       init_barrier);
            });

            boost::container::small_vector<VideoCommon::ImageCopy, 16> image_copies;
            image_copies.reserve(copies.size());
            for (const auto& copy : copies) {
                VideoCommon::ImageCopy image_copy;
                image_copy.src_offset = copy.image_offset;
                image_copy.dst_offset = copy.image_offset;
                image_copy.src_subresource = copy.image_subresource;
                image_copy.dst_subresource = copy.image_subresource;
                image_copy.extent = copy.image_extent;
                image_copies.push_back(image_copy);
            }

            if (msaa_download_is_depth) {
                runtime->blit_image_helper.CopyMSAADepth(
                    runtime->render_pass_cache, temp_vk_image, info.format, Handle(), info.format,
                    info.num_samples, {image_copies.data(), image_copies.size()},
                    msaa_download_copies_stencil, true);
            } else {
                runtime->blit_image_helper.CopyMSAA(runtime->render_pass_cache, temp_vk_image,
                                                    info.format, Handle(), info.format,
                                                    info.num_samples,
                                                    {image_copies.data(), image_copies.size()},
                                                    true);
            }

            boost::container::small_vector<VkBuffer, 8> buffers_vector{};
            boost::container::small_vector<boost::container::small_vector<VkBufferImageCopy, 16>, 8>
                vk_copies;
            for (size_t index = 0; index < buffers_span.size(); index++) {
                buffers_vector.emplace_back(buffers_span[index]);
                vk_copies.emplace_back(
                    TransformBufferImageCopies(copies, offsets_span[index], aspect_mask));
            }

            scheduler->RequestOutsideRenderPassOperationContext();
            scheduler->Record([buffers = std::move(buffers_vector), image = temp_vk_image,
                               aspect_mask_ = aspect_mask, vk_copies](vk::CommandBuffer cmdbuf) {
                const VkImageMemoryBarrier read_barrier{
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .pNext = nullptr,
                    .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                    .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = image,
                    .subresourceRange{
                        .aspectMask = aspect_mask_,
                        .baseMipLevel = 0,
                        .levelCount = VK_REMAINING_MIP_LEVELS,
                        .baseArrayLayer = 0,
                        .layerCount = VK_REMAINING_ARRAY_LAYERS,
                    },
                };
                cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                       0, read_barrier);

                for (size_t index = 0; index < buffers.size(); index++) {
                    cmdbuf.CopyImageToBuffer(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffers[index],
                                             vk_copies[index]);
                }

                const VkMemoryBarrier memory_write_barrier{
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .pNext = nullptr,
                    .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                };
                const VkImageMemoryBarrier image_write_barrier{
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .pNext = nullptr,
                    .srcAccessMask = 0,
                    .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                    .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = image,
                    .subresourceRange{
                        .aspectMask = aspect_mask_,
                        .baseMipLevel = 0,
                        .levelCount = VK_REMAINING_MIP_LEVELS,
                        .baseArrayLayer = 0,
                        .layerCount = VK_REMAINING_ARRAY_LAYERS,
                    },
                };
                cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, vk::PIPELINE_STAGE_GRAPHICS_COMPUTE,
                                       0, memory_write_barrier, nullptr, image_write_barrier);
            });
            runtime->ReleaseMsaaScratchImage(temp_vk_image);
        }
        if (is_rescaled) {
            ScaleUp(true);
        }
        return;
    } else {
        boost::container::small_vector<VkBuffer, 8> buffers_vector{};
        boost::container::small_vector<boost::container::small_vector<VkBufferImageCopy, 16>, 8>
            vk_copies;
        const VkFormat packed_format = PackedDepthStencilHostFormat();
        StagingBufferRef scratch{};
        boost::container::small_vector<D24S8DownloadPlanes, 8> planes;
        boost::container::small_vector<VkBufferImageCopy, 16> packed_copies;
        if (packed_format != VK_FORMAT_UNDEFINED) {
            packed_copies = TransformBufferImageCopies(copies, 0, VK_IMAGE_ASPECT_DEPTH_BIT);
            const auto alignment =
                (std::max)(runtime->device.GetStorageBufferAlignment(), VkDeviceSize{4});
            VkDeviceSize size = 0;
            for (const auto& copy : packed_copies) {
                planes.push_back(SplitD24S8Download(copy, size, alignment));
                size = planes.back().End();
            }
            scratch = runtime->staging_buffer_pool.Request(size, MemoryUsage::DeviceLocal);
            buffers_vector.push_back(scratch.buffer);
            auto& regions = vk_copies.emplace_back();
            for (const auto& plane : planes) {
                for (auto copy : plane.copies) {
                    copy.bufferOffset += scratch.offset;
                    regions.push_back(copy);
                }
            }
        } else {
            for (size_t index = 0; index < buffers_span.size(); index++) {
                buffers_vector.emplace_back(buffers_span[index]);
                vk_copies.emplace_back(
                    TransformBufferImageCopies(copies, offsets_span[index], aspect_mask));
            }
        }
        scheduler->RequestOutsideRenderPassOperationContext();
        scheduler->Record([buffers = std::move(buffers_vector), image = *original_image,
                               aspect_mask_ = aspect_mask,
                               vk_copies = std::move(vk_copies)](vk::CommandBuffer cmdbuf) {
            const VkImageMemoryBarrier read_barrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = image,
                .subresourceRange{
                    .aspectMask = aspect_mask_,
                    .baseMipLevel = 0,
                    .levelCount = VK_REMAINING_MIP_LEVELS,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            };
            cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   0, read_barrier);

            for (size_t index = 0; index < buffers.size(); index++) {
                cmdbuf.CopyImageToBuffer(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffers[index],
                                         vk_copies[index]);
            }

            const VkMemoryBarrier memory_write_barrier{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            };
            const VkImageMemoryBarrier image_write_barrier{
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = 0,
                .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = image,
                .subresourceRange{
                    .aspectMask = aspect_mask_,
                    .baseMipLevel = 0,
                    .levelCount = VK_REMAINING_MIP_LEVELS,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, vk::PIPELINE_STAGE_GRAPHICS_COMPUTE,
                                       0, memory_write_barrier, nullptr, image_write_barrier);
        });
        if (packed_format != VK_FORMAT_UNDEFINED) {
            auto& pack = runtime->depth_stencil_pack_pass;
            if (!pack) {
                pack.emplace(runtime->device, *scheduler, runtime->descriptor_pool,
                             runtime->compute_pass_descriptor_queue);
            }
            for (const auto& plane : planes) {
                pack->Pack(scratch.buffer, scratch.offset + plane.copies[0].bufferOffset,
                           scratch.offset + plane.copies[1].bufferOffset, plane.texels,
                           packed_format == VK_FORMAT_D32_SFLOAT_S8_UINT,
                           info.format == PixelFormat::S8_UINT_D24_UNORM);
            }
            struct Scatter {
                VkBuffer buffer;
                boost::container::small_vector<VkBufferCopy, 8> copies;
            };
            boost::container::small_vector<Scatter, 2> destinations;
            for (size_t i = 0; i < buffers_span.size(); ++i) {
                auto& dst = destinations.emplace_back(Scatter{buffers_span[i], {}});
                for (size_t j = 0; j < planes.size(); ++j) {
                    AppendD24S8DownloadScatter(packed_copies[j],
                                               scratch.offset + planes[j].copies[0].bufferOffset,
                                               offsets_span[i], dst.copies);
                }
            }
            scheduler->Record([src = scratch.buffer, destinations = std::move(destinations)](
                                  vk::CommandBuffer cmdbuf) {
                static constexpr VkMemoryBarrier to_copy{
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                };
                cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0, to_copy);
                for (const auto& dst : destinations) {
                    cmdbuf.CopyBuffer(src, dst.buffer, dst.copies);
                }
                static constexpr VkMemoryBarrier copied{
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT |
                                     VK_ACCESS_HOST_READ_BIT,
                };
                cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT |
                                           VK_PIPELINE_STAGE_HOST_BIT,
                                       0, copied);
            });
        }
    }

    if (is_rescaled) {
        ScaleUp(true);
    }
}

void Image::DownloadMemory(const StagingBufferRef& map, std::span<const BufferImageCopy> copies) {
    std::array buffers{
        map.buffer,
    };
    std::array offsets{
        static_cast<size_t>(map.offset),
    };
    DownloadMemory(buffers, offsets, copies);
}

u32 Image::HostMipLevels() const noexcept {
    return HostMipCount(info) - host_level_offset;
}

PixelFormat Image::HostFormat() const {
    if (False(flags & ImageFlagBits::Converted)) {
        return info.format;
    }
    const bool srgb = IsPixelFormatSRGB(info.format);
    switch (AstcHostFormat(runtime->device, info)
                .value_or(MaxwellToVK::SurfaceFormat(runtime->device, FormatType::Optimal, false,
                                                     info.format)
                              .format)) {
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
    case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
        return srgb ? PixelFormat::BC1_RGBA_SRGB : PixelFormat::BC1_RGBA_UNORM;
    case VK_FORMAT_BC3_UNORM_BLOCK:
    case VK_FORMAT_BC3_SRGB_BLOCK:
        return srgb ? PixelFormat::BC3_SRGB : PixelFormat::BC3_UNORM;
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
        return srgb ? PixelFormat::A8B8G8R8_SRGB : PixelFormat::A8B8G8R8_UNORM;
    case VK_FORMAT_R8_UNORM:
        return PixelFormat::R8_UNORM;
    case VK_FORMAT_R8_SNORM:
        return PixelFormat::R8_SNORM;
    case VK_FORMAT_R8G8_UNORM:
        return PixelFormat::R8G8_UNORM;
    case VK_FORMAT_R8G8_SNORM:
        return PixelFormat::R8G8_SNORM;
    case VK_FORMAT_R16G16B16A16_SFLOAT:
        return PixelFormat::R16G16B16A16_FLOAT;
    default:
        return PixelFormat::Invalid;
    }
}

VkImageView Image::StorageImageView(s32 level) noexcept {
    auto& view = storage_image_views[level];
    if (!view) {
        auto format_info =
            MaxwellToVK::SurfaceFormat(runtime->device, FormatType::Optimal, true, info.format);
        if (WillUseAcceleratedAstcDecode(runtime->device, info)) {
            format_info.format = VK_FORMAT_A8B8G8R8_UNORM_PACK32;
        }
        view = MakeStorageView(runtime->device.GetLogical(), level, *(this->*current_image),
                               format_info.format);
    }
    return *view;
}

bool Image::InitSparseLayers() {
    const Device& device = runtime->device;
    const VkImage handle = *original_image;
    const auto requirements = device.GetLogical().GetImageSparseMemoryRequirements(handle);
    const auto it = std::ranges::find_if(requirements, [](const auto& r) {
        return (r.formatProperties.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) != 0;
    });
    if (it == requirements.end()) {
        return false;
    }
    SparseLayerMemory& s = sparse_layers;
    s.allocator = &runtime->memory_allocator;
    s.requirements = device.GetLogical().GetImageMemoryRequirements(handle);
    s.sparse = *it;
    u32 offset = host_level_offset;
    const ImageInfo host = TrimmedHostInfo(device, info, offset);
    s.width = host.size.width;
    s.height = host.size.height;
    s.levels = HostMipCount(host);
    // Sparse block size in texels (drivers give it in texels or in compressed blocks).
    const bool huge_astc = IsHugeAstcArray(device, info);
    const u32 block_width = huge_astc ? 1 : VideoCore::Surface::DefaultBlockWidth(info.format);
    const u32 block_height = huge_astc ? 1 : VideoCore::Surface::DefaultBlockHeight(info.format);
    const u64 block_bytes = huge_astc ? 4 : VideoCore::Surface::BytesPerBlock(info.format);
    VkExtent3D granularity = it->formatProperties.imageGranularity;
    if (granularity.width == 0 || granularity.height == 0) {
        // Seen with AMD's driver: the sparse block size comes back as 0, and the size computation
        // below divided by it. Use the standard 2D block shape when the device promises it.
        if (!StandardSparseBlockShape(device, block_bytes, granularity)) {
            LOG_WARNING(Render_Vulkan,
                        "Sparse layered image {:#x}: the driver reports no sparse block size and "
                        "no standard block shape; not using sparse layers",
                        gpu_addr);
            return false;
        }
        granularity.width *= block_width;
        granularity.height *= block_height;
        LOG_INFO(Render_Vulkan,
                 "Sparse layered image {:#x}: no block size from the driver, using the standard "
                 "{}x{} texel block",
                 gpu_addr, granularity.width, granularity.height);
    }
    s.tile_width = granularity.width;
    s.tile_height = granularity.height;
    const u64 tile = s.requirements.alignment;
    if (u64{granularity.width / block_width} * (granularity.height / block_height) * block_bytes !=
            tile &&
        u64{granularity.width} * granularity.height * block_bytes == tile) {
        s.tile_width *= block_width;
        s.tile_height *= block_height;
    }
    // A block that is not one sparse page of the image can't be bound by (AMD reported 65549 x
    // 339860304 for Mario Kart World's RGBA8 terrain arrays on an RX 9070 XT).
    if (s.tile_width < block_width || s.tile_height < block_height ||
        u64{s.tile_width / block_width} * (s.tile_height / block_height) * block_bytes != tile) {
        LOG_WARNING(Render_Vulkan,
                    "Sparse layered image {:#x}: driver block {}x{} is not a {} byte page; not "
                    "using sparse layers",
                    gpu_addr, granularity.width, granularity.height, tile);
        return false;
    }
    const u32 tail_lod = (std::min)(it->imageMipTailFirstLod, s.levels);
    VkDeviceSize bytes = 0;
    for (u32 level = 0; level < tail_lod; ++level) {
        const u32 width = (std::max)(s.width >> level, 1U);
        const u32 height = (std::max)(s.height >> level, 1U);
        bytes += u64{Common::DivCeil(width, s.tile_width)} * Common::DivCeil(height, s.tile_height) *
                 tile;
    }
    if (tail_lod < s.levels &&
        (it->formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT) == 0) {
        bytes += it->imageMipTailSize;
    }
    s.layer_bytes = Common::AlignUp(bytes, tile);
    s.layer_memory.assign(static_cast<size_t>(info.resources.layers), VK_NULL_HANDLE);
    LOG_INFO(Render_Vulkan,
             "Sparse layered image {:#x}: {}x{} {} levels {} layers, {} KiB a layer, block {}x{}",
             gpu_addr, s.width, s.height, s.levels, info.resources.layers, s.layer_bytes >> 10,
             s.tile_width, s.tile_height);
    return true;
}

bool Image::InitSparseTiles() {
    const Device& device = runtime->device;
    const VkImage handle = *original_image;
    const auto requirements = device.GetLogical().GetImageSparseMemoryRequirements(handle);
    const auto it = std::ranges::find_if(requirements, [](const auto& r) {
        return (r.formatProperties.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) != 0;
    });
    if (it == requirements.end()) {
        return false;
    }
    SparseLayerMemory& s = sparse_layers;
    s.requirements = device.GetLogical().GetImageMemoryRequirements(handle);
    const VkExtent3D granularity = it->formatProperties.imageGranularity;
    const u32 bytes = VideoCore::Surface::BytesPerBlock(info.format);
    // Rectangles are uploaded by whole GOB columns (64 bytes across).
    if (granularity.width == 0 || granularity.height == 0 || (granularity.width * bytes) % 64 != 0 ||
        u64{granularity.width} * granularity.height * bytes != s.requirements.alignment) {
        return false;
    }
    s.allocator = &runtime->memory_allocator;
    s.sparse = *it;
    s.width = info.size.width;
    s.height = info.size.height;
    s.levels = static_cast<u32>(HostMipCount(info));
    s.tile_width = granularity.width;
    s.tile_height = granularity.height;
    s.tail_level = (std::min)(it->imageMipTailFirstLod, s.levels);
    s.level_tiles.resize(s.tail_level);
    for (u32 level = 0; level < s.tail_level; ++level) {
        const u32 width = (std::max)(s.width >> level, 1U);
        const u32 height = (std::max)(s.height >> level, 1U);
        s.level_tiles[level].assign(
            size_t{Common::DivCeil(width, s.tile_width)} * Common::DivCeil(height, s.tile_height),
            VK_NULL_HANDLE);
    }
    if (SparseTilesModeOf(device) == SparseTilesMode::Aliased && !BindZeroBlock()) {
        LOG_WARNING(Render_Vulkan, "Sparse tiled image {:#x}: no zeroed block to share", gpu_addr);
        s.Release();
        s.allocator = nullptr;
        s.bound_bytes = 0;
        return false;
    }
    LOG_INFO(Render_Vulkan, "Sparse tiled image {:#x}: {}x{} {} levels, block {}x{}, mip tail from {}{}",
             gpu_addr, s.width, s.height, s.levels, s.tile_width, s.tile_height, s.tail_level,
             s.zero_block != VK_NULL_HANDLE ? ", empty blocks share a zeroed one" : "");
    return true;
}

bool Image::BindZeroBlock() {
    SparseLayerMemory& s = sparse_layers;
    const Device& device = runtime->device;
    const u64 tile = s.requirements.alignment;
    VkDeviceMemory memory{};
    VkDeviceSize offset{};
    s.zero_block = s.allocator->AllocateSparseMemory(
        VkMemoryRequirements{
            .size = tile,
            .alignment = tile,
            .memoryTypeBits = s.requirements.memoryTypeBits,
        },
        memory, offset);
    if (s.zero_block == VK_NULL_HANDLE) {
        return false;
    }
    s.bound_bytes += tile;
    std::vector<VkSparseImageMemoryBind> image_binds;
    for (u32 level = 0; level < s.tail_level; ++level) {
        const u32 width = (std::max)(s.width >> level, 1U);
        const u32 height = (std::max)(s.height >> level, 1U);
        for (u32 y = 0; y < height; y += s.tile_height) {
            for (u32 x = 0; x < width; x += s.tile_width) {
                image_binds.push_back(VkSparseImageMemoryBind{
                    .subresource{
                        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                        .mipLevel = level,
                        .arrayLayer = 0,
                    },
                    .offset{static_cast<s32>(x), static_cast<s32>(y), 0},
                    .extent{(std::min)(s.tile_width, width - x), (std::min)(s.tile_height, height - y),
                            1},
                    .memory = memory,
                    .memoryOffset = offset,
                    .flags = 0,
                });
            }
        }
    }
    // The mip tail gets memory of its own: it is small, and the clear below zeroes it too.
    std::vector<VkSparseMemoryBind> opaque_binds;
    if (s.tail_level < s.levels) {
        const VkMemoryRequirements requirements{
            .size = Common::AlignUp(s.sparse.imageMipTailSize, tile),
            .alignment = tile,
            .memoryTypeBits = s.requirements.memoryTypeBits,
        };
        VkDeviceMemory tail_memory{};
        VkDeviceSize tail_offset{};
        s.tail_memory = s.allocator->AllocateSparseMemory(requirements, tail_memory, tail_offset);
        if (s.tail_memory == VK_NULL_HANDLE) {
            return false;
        }
        s.bound_bytes += requirements.size;
        opaque_binds.push_back(VkSparseMemoryBind{
            .resourceOffset = s.sparse.imageMipTailOffset,
            .size = s.sparse.imageMipTailSize,
            .memory = tail_memory,
            .memoryOffset = tail_offset,
            .flags = 0,
        });
    }
    const VkSparseImageMemoryBindInfo image_bind_info{
        .image = *original_image,
        .bindCount = static_cast<u32>(image_binds.size()),
        .pBinds = image_binds.data(),
    };
    const VkSparseImageOpaqueMemoryBindInfo opaque_bind_info{
        .image = *original_image,
        .bindCount = static_cast<u32>(opaque_binds.size()),
        .pBinds = opaque_binds.data(),
    };
    const VkBindSparseInfo bind_info{
        .sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .bufferBindCount = 0,
        .pBufferBinds = nullptr,
        .imageOpaqueBindCount = opaque_binds.empty() ? 0U : 1U,
        .pImageOpaqueBinds = opaque_binds.empty() ? nullptr : &opaque_bind_info,
        .imageBindCount = image_binds.empty() ? 0U : 1U,
        .pImageBinds = image_binds.empty() ? nullptr : &image_bind_info,
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };
    vk::Fence fence = device.GetLogical().CreateFence(VkFenceCreateInfo{
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
    });
    VkResult result;
    {
        std::scoped_lock lock{scheduler->submit_mutex};
        result = device.GetGraphicsQueue().BindSparse(bind_info, *fence);
    }
    if (result != VK_SUCCESS) {
        LOG_ERROR(Render_Vulkan, "Sparse tiled image {:#x}: binding the zeroed block failed ({})",
                  gpu_addr, static_cast<int>(result));
        return false;
    }
    fence.Wait();
    // Every block now reads the shared block (and the tail its own memory): zero them all.
    ClearTiles();
    return true;
}

void Image::ClearTiles() {
    scheduler->RequestOutsideRenderPassOperationContext();
    const VkImage vk_image = *original_image;
    const bool was_initialized = std::exchange(initialized, true);
    scheduler->Record([vk_image, was_initialized](vk::CommandBuffer cmdbuf) {
        static constexpr VkImageSubresourceRange range{
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 0,
            .levelCount = VK_REMAINING_MIP_LEVELS,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        };
        const VkImageMemoryBarrier to_transfer{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = was_initialized ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = vk_image,
            .subresourceRange = range,
        };
        const VkImageMemoryBarrier to_general{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                             VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                             VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT |
                             VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = vk_image,
            .subresourceRange = range,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                               to_transfer);
        cmdbuf.ClearColorImage(vk_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VkClearColorValue{},
                               range);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                               to_general);
    });
}

bool Image::BackTilesWhole() {
    SparseLayerMemory& s = sparse_layers;
    if (s.zero_block == VK_NULL_HANDLE) {
        return true;
    }
    std::vector<VideoCommon::LevelRect> rects;
    for (u32 level = 0; level < s.levels; ++level) {
        rects.push_back({static_cast<s32>(level), 0, 0, (std::max)(s.width >> level, 1U),
                         (std::max)(s.height >> level, 1U)});
    }
    if (!BindTiles(rects)) {
        return false;
    }
    // No block reads the shared one any more.
    s.allocator->FreeSparseMemory(s.zero_block);
    s.zero_block = VK_NULL_HANDLE;
    s.bound_bytes -= s.requirements.alignment;
    ClearTiles();
    return true;
}

bool Image::BindTiles(std::span<const VideoCommon::LevelRect> rects) {
    SparseLayerMemory& s = sparse_layers;
    if (s.allocator == nullptr) {
        return false;
    }
    const Device& device = runtime->device;
    const u64 tile = s.requirements.alignment;
    const VkMemoryRequirements tile_requirements{
        .size = tile,
        .alignment = tile,
        .memoryTypeBits = s.requirements.memoryTypeBits,
    };
    std::vector<VkSparseImageMemoryBind> image_binds;
    std::vector<VkSparseMemoryBind> opaque_binds;
    std::vector<VmaAllocation*> fresh; // Blocks given memory by this call
    bool fresh_tail = false;
    // A failed bind leaves the blocks as they were, so the next call tries them again.
    const auto roll_back = [&] {
        for (VmaAllocation* const allocation : fresh) {
            s.allocator->FreeSparseMemory(*allocation);
            *allocation = VK_NULL_HANDLE;
            s.bound_bytes -= tile;
        }
        if (fresh_tail) {
            s.allocator->FreeSparseMemory(s.tail_memory);
            s.tail_memory = VK_NULL_HANDLE;
            s.bound_bytes -= Common::AlignUp(s.sparse.imageMipTailSize, tile);
        }
    };
    bool needs_tail = false;
    for (const VideoCommon::LevelRect& rect : rects) {
        const u32 level = static_cast<u32>(rect.level);
        if (level >= s.tail_level) {
            needs_tail = true;
            continue;
        }
        const u32 width = (std::max)(s.width >> level, 1U);
        const u32 height = (std::max)(s.height >> level, 1U);
        const u32 tiles_x = Common::DivCeil(width, s.tile_width);
        for (u32 ty = rect.y / s.tile_height; ty <= (rect.y + rect.height - 1) / s.tile_height;
             ++ty) {
            for (u32 tx = rect.x / s.tile_width; tx <= (rect.x + rect.width - 1) / s.tile_width;
                 ++tx) {
                VmaAllocation& allocation = s.level_tiles[level][size_t{ty} * tiles_x + tx];
                if (allocation != VK_NULL_HANDLE) {
                    continue;
                }
                VkDeviceMemory memory{};
                VkDeviceSize offset{};
                allocation = s.allocator->AllocateSparseMemory(tile_requirements, memory, offset);
                if (allocation == VK_NULL_HANDLE) {
                    LOG_WARNING(Render_Vulkan, "Sparse tiled image {:#x}: out of device memory",
                                gpu_addr);
                    roll_back();
                    return false;
                }
                fresh.push_back(&allocation);
                s.bound_bytes += tile;
                const u32 x = tx * s.tile_width;
                const u32 y = ty * s.tile_height;
                image_binds.push_back(VkSparseImageMemoryBind{
                    .subresource{
                        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                        .mipLevel = level,
                        .arrayLayer = 0,
                    },
                    .offset{static_cast<s32>(x), static_cast<s32>(y), 0},
                    .extent{(std::min)(s.tile_width, width - x), (std::min)(s.tile_height, height - y),
                            1},
                    .memory = memory,
                    .memoryOffset = offset,
                    .flags = 0,
                });
            }
        }
    }
    if (needs_tail && s.tail_level < s.levels && s.tail_memory == VK_NULL_HANDLE) {
        const VkMemoryRequirements requirements{
            .size = Common::AlignUp(s.sparse.imageMipTailSize, tile),
            .alignment = tile,
            .memoryTypeBits = s.requirements.memoryTypeBits,
        };
        VkDeviceMemory memory{};
        VkDeviceSize offset{};
        s.tail_memory = s.allocator->AllocateSparseMemory(requirements, memory, offset);
        if (s.tail_memory == VK_NULL_HANDLE) {
            LOG_WARNING(Render_Vulkan, "Sparse tiled image {:#x}: out of device memory for the mip "
                                       "tail",
                        gpu_addr);
            roll_back();
            return false;
        }
        fresh_tail = true;
        s.bound_bytes += requirements.size;
        opaque_binds.push_back(VkSparseMemoryBind{
            .resourceOffset = s.sparse.imageMipTailOffset,
            .size = s.sparse.imageMipTailSize,
            .memory = memory,
            .memoryOffset = offset,
            .flags = 0,
        });
    }
    if (image_binds.empty() && opaque_binds.empty()) {
        return true;
    }
    const VkSparseImageMemoryBindInfo image_bind_info{
        .image = *original_image,
        .bindCount = static_cast<u32>(image_binds.size()),
        .pBinds = image_binds.data(),
    };
    const VkSparseImageOpaqueMemoryBindInfo opaque_bind_info{
        .image = *original_image,
        .bindCount = static_cast<u32>(opaque_binds.size()),
        .pBinds = opaque_binds.data(),
    };
    const VkBindSparseInfo bind_info{
        .sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .bufferBindCount = 0,
        .pBufferBinds = nullptr,
        .imageOpaqueBindCount = opaque_binds.empty() ? 0U : 1U,
        .pImageOpaqueBinds = opaque_binds.empty() ? nullptr : &opaque_bind_info,
        .imageBindCount = image_binds.empty() ? 0U : 1U,
        .pImageBinds = image_binds.empty() ? nullptr : &image_bind_info,
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };
    // Bound before the command buffer that uploads the blocks is submitted (as BindLayers).
    vk::Fence fence = device.GetLogical().CreateFence(VkFenceCreateInfo{
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
    });
    VkResult result;
    {
        std::scoped_lock lock{scheduler->submit_mutex};
        result = device.GetGraphicsQueue().BindSparse(bind_info, *fence);
    }
    if (result != VK_SUCCESS) {
        LOG_ERROR(Render_Vulkan, "Sparse tiled image {:#x}: binding failed ({})", gpu_addr,
                  static_cast<int>(result));
        roll_back();
        return false;
    }
    fence.Wait();
    return true;
}

std::vector<u32> Image::BindLayers(std::span<const u32> layers) {
    SparseLayerMemory& s = sparse_layers;
    std::vector<u32> bound;
    if (s.layer_memory.empty()) {
        return bound;
    }
    const Device& device = runtime->device;
    const u64 tile = s.requirements.alignment;
    const u32 tail_lod = (std::min)(s.sparse.imageMipTailFirstLod, s.levels);
    const bool has_tail = tail_lod < s.levels;
    const bool single_tail =
        (s.sparse.formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT) != 0;
    const VkDeviceSize cap = SparseLayersCap(device);
    std::vector<VkSparseImageMemoryBind> image_binds;
    std::vector<VkSparseMemoryBind> opaque_binds;
    const bool tail_was_bound = s.tail_memory != VK_NULL_HANDLE;
    std::vector<u32> fresh; // Layers given memory by this call
    // A failed bind leaves the layers as they were, so the next call tries them again.
    const auto roll_back = [&] {
        for (const u32 layer : fresh) {
            s.allocator->FreeSparseMemory(s.layer_memory[layer]);
            s.layer_memory[layer] = VK_NULL_HANDLE;
            s.bound_bytes -= s.layer_bytes;
        }
        if (s.tail_memory != VK_NULL_HANDLE && !tail_was_bound) {
            s.allocator->FreeSparseMemory(s.tail_memory);
            s.tail_memory = VK_NULL_HANDLE;
        }
    };
    for (const u32 layer : layers) {
        if (s.layer_memory[layer] != VK_NULL_HANDLE) {
            bound.push_back(layer);
            continue;
        }
        if (s.bound_bytes + s.layer_bytes > cap) {
            if (!std::exchange(s.warned, true)) {
                LOG_WARNING(Render_Vulkan, "Sparse layered image {:#x}: {} MiB bound, more layers "
                                           "stay without memory",
                            gpu_addr, s.bound_bytes >> 20);
            }
            continue;
        }
        const VkMemoryRequirements requirements{
            .size = s.layer_bytes,
            .alignment = tile,
            .memoryTypeBits = s.requirements.memoryTypeBits,
        };
        VkDeviceMemory memory{};
        VkDeviceSize offset{};
        const VmaAllocation allocation = s.allocator->AllocateSparseMemory(requirements, memory, offset);
        if (allocation == VK_NULL_HANDLE) {
            LOG_WARNING(Render_Vulkan, "Sparse layered image {:#x}: out of device memory", gpu_addr);
            break;
        }
        s.layer_memory[layer] = allocation;
        s.bound_bytes += s.layer_bytes;
        fresh.push_back(layer);
        for (u32 level = 0; level < tail_lod; ++level) {
            const u32 width = (std::max)(s.width >> level, 1U);
            const u32 height = (std::max)(s.height >> level, 1U);
            image_binds.push_back(VkSparseImageMemoryBind{
                .subresource{
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .mipLevel = level,
                    .arrayLayer = layer,
                },
                .offset{0, 0, 0},
                .extent{width, height, 1},
                .memory = memory,
                .memoryOffset = offset,
                .flags = 0,
            });
            offset += u64{Common::DivCeil(width, s.tile_width)} *
                      Common::DivCeil(height, s.tile_height) * tile;
        }
        if (has_tail && !single_tail) {
            opaque_binds.push_back(VkSparseMemoryBind{
                .resourceOffset = s.sparse.imageMipTailOffset + layer * s.sparse.imageMipTailStride,
                .size = s.sparse.imageMipTailSize,
                .memory = memory,
                .memoryOffset = offset,
                .flags = 0,
            });
        }
        bound.push_back(layer);
    }
    if (has_tail && single_tail && s.tail_memory == VK_NULL_HANDLE && !bound.empty()) {
        const VkMemoryRequirements requirements{
            .size = Common::AlignUp(s.sparse.imageMipTailSize, tile),
            .alignment = tile,
            .memoryTypeBits = s.requirements.memoryTypeBits,
        };
        VkDeviceMemory memory{};
        VkDeviceSize offset{};
        s.tail_memory = s.allocator->AllocateSparseMemory(requirements, memory, offset);
        if (s.tail_memory != VK_NULL_HANDLE) {
            opaque_binds.push_back(VkSparseMemoryBind{
                .resourceOffset = s.sparse.imageMipTailOffset,
                .size = s.sparse.imageMipTailSize,
                .memory = memory,
                .memoryOffset = offset,
                .flags = 0,
            });
        } else {
            LOG_WARNING(Render_Vulkan, "Sparse layered image {:#x}: out of device memory for the "
                                       "mip tail",
                        gpu_addr);
            roll_back();
            return {};
        }
    }
    if (image_binds.empty() && opaque_binds.empty()) {
        return bound;
    }
    const VkSparseImageMemoryBindInfo image_bind_info{
        .image = *original_image,
        .bindCount = static_cast<u32>(image_binds.size()),
        .pBinds = image_binds.data(),
    };
    const VkSparseImageOpaqueMemoryBindInfo opaque_bind_info{
        .image = *original_image,
        .bindCount = static_cast<u32>(opaque_binds.size()),
        .pBinds = opaque_binds.data(),
    };
    const VkBindSparseInfo bind_info{
        .sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .bufferBindCount = 0,
        .pBufferBinds = nullptr,
        .imageOpaqueBindCount = opaque_binds.empty() ? 0U : 1U,
        .pImageOpaqueBinds = opaque_binds.empty() ? nullptr : &opaque_bind_info,
        .imageBindCount = image_binds.empty() ? 0U : 1U,
        .pImageBinds = image_binds.empty() ? nullptr : &image_bind_info,
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };
    // Bound before the command buffer that uploads the layers is submitted (as the multi-range
    // buffer cache does).
    vk::Fence fence = device.GetLogical().CreateFence(VkFenceCreateInfo{
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
    });
    VkResult result;
    {
        std::scoped_lock lock{scheduler->submit_mutex};
        result = device.GetGraphicsQueue().BindSparse(bind_info, *fence);
    }
    if (result != VK_SUCCESS) {
        LOG_ERROR(Render_Vulkan, "Sparse layered image {:#x}: binding failed ({})", gpu_addr,
                  static_cast<int>(result));
        roll_back();
        return {};
    }
    fence.Wait();
    return bound;
}

VkImageView Image::StorageImageLayerView(s32 level, u32 layer) {
    const u32 layers = static_cast<u32>(info.resources.layers);
    if (storage_layer_views.empty()) {
        storage_layer_views.resize(storage_image_views.size() * layers);
    }
    auto& view = storage_layer_views[static_cast<size_t>(level) * layers + layer];
    if (!view) {
        view = MakeStorageView(runtime->device.GetLogical(), level, *(this->*current_image),
                               VK_FORMAT_A8B8G8R8_UNORM_PACK32, layer, 1);
    }
    return *view;
}

bool Image::IsRescaled() const noexcept {
    return True(flags & ImageFlagBits::Rescaled);
}

bool Image::ScaleUp(bool ignore) {
    const auto& resolution = runtime->resolution;
    if (!resolution.active || True(flags & ImageFlagBits::CompactLayers)) {
        return false;
    }
    if (True(flags & ImageFlagBits::Rescaled)) {
        return false;
    }
    ASSERT(info.type != ImageType::Linear);
    const bool host_is_2d = info.type == ImageType::e2D;
    const u32 host_scaled_width = resolution.ScaleUp(info.size.width);
    const u32 host_scaled_height =
        host_is_2d ? resolution.ScaleUp(info.size.height) : info.size.height;
    if (VideoCommon::HostMipLevelCount(host_scaled_width, host_scaled_height, info.size.depth,
                                       HostMipCount(info)) < HostMipCount(info)) {
        // Keep both images on the same mip chain; downscaling can otherwise lose its tail.
        return false;
    }

    flags |= ImageFlagBits::Rescaled;
    has_scaled = true;
    if (!scaled_image) {
        const bool is_2d = info.type == ImageType::e2D;
        const u32 scaled_width = resolution.ScaleUp(info.size.width);
        const u32 scaled_height = is_2d ? resolution.ScaleUp(info.size.height) : info.size.height;
        auto scaled_info = info;
        scaled_info.size.width = scaled_width;
        scaled_info.size.height = scaled_height;
        const auto view_formats = runtime->ViewFormats(info.format);
        if (runtime->TransientImageReuseEnabled()) {
            scaled_reuse_key = MakeTransientImageReuseKey(runtime->device, scaled_info, view_formats);
            if (scaled_reuse_key.IsValid()) {
                scaled_image = runtime->AcquireTransientImage(scaled_reuse_key);
            }
        }
        if (!scaled_image) {
            scaled_image = MakeImage(runtime->device, runtime->memory_allocator, scaled_info,
                                     view_formats);
        }
        ignore = false;
    }
    current_image = &Image::scaled_image;
    if (ignore) {
        return true;
    }
    if (aspect_mask == 0) {
        aspect_mask = ImageAspectMask(info.format);
    }
    if (NeedsScaleHelper()) {
        if (!BlitScaleHelper(true)) {
            current_image = &Image::original_image;
            return false;
        }
    } else {
        BlitScale(*scheduler, *original_image, *scaled_image, info, aspect_mask, resolution);
    }
    return true;
}

bool Image::ScaleDown(bool ignore) {
    const auto& resolution = runtime->resolution;
    if (!resolution.active) {
        return false;
    }
    if (False(flags & ImageFlagBits::Rescaled)) {
        return false;
    }
    ASSERT(info.type != ImageType::Linear);
    flags &= ~ImageFlagBits::Rescaled;
    current_image = &Image::original_image;
    if (ignore) {
        return true;
    }
    if (aspect_mask == 0) {
        aspect_mask = ImageAspectMask(info.format);
    }
    if (NeedsScaleHelper()) {
        if (!BlitScaleHelper(false)) {
            current_image = &Image::scaled_image;
            flags |= ImageFlagBits::Rescaled;
            return false;
        }
    } else {
        BlitScale(*scheduler, *scaled_image, *original_image, info, aspect_mask, resolution, false);
    }
    return true;
}

bool Image::BlitScaleHelper(bool scale_up) {
    using namespace VideoCommon;
    static constexpr auto BLIT_OPERATION = Tegra::Engines::Fermi2D::Operation::SrcCopy;
    const bool is_color{aspect_mask == VK_IMAGE_ASPECT_COLOR_BIT};
    const bool is_bilinear{is_color && !IsPixelFormatInteger(info.format)};
    const auto operation = is_bilinear ? Tegra::Engines::Fermi2D::Filter::Bilinear
                                       : Tegra::Engines::Fermi2D::Filter::Point;

    const bool is_2d = info.type == ImageType::e2D;
    const auto& resolution = runtime->resolution;
    const u32 scaled_width = resolution.ScaleUp(info.size.width);
    const u32 scaled_height = is_2d ? resolution.ScaleUp(info.size.height) : info.size.height;
    std::unique_ptr<ImageView>& blit_view = scale_up ? scale_view : normal_view;
    std::optional<Framebuffer>& blit_framebuffer = scale_up ? scale_framebuffer : normal_framebuffer;
    if (!blit_view) {
        const auto view_info = ImageViewInfo(ImageViewType::e2D, info.format);
        blit_view = std::make_unique<ImageView>(*runtime, view_info, NULL_IMAGE_ID, *this);
    }

    const auto [samples_x, samples_y] = VideoCommon::SamplesLog2(info.num_samples);
    const u32 src_width = (scale_up ? info.size.width : scaled_width) >> samples_x;
    const u32 src_height = (scale_up ? info.size.height : scaled_height) >> samples_y;
    const u32 dst_width = (scale_up ? scaled_width : info.size.width) >> samples_x;
    const u32 dst_height = (scale_up ? scaled_height : info.size.height) >> samples_y;
    const Region2D src_region{
        .start = {0, 0},
        .end = {s32(src_width), s32(src_height)},
    };
    const Region2D dst_region{
        .start = {0, 0},
        .end = {s32(dst_width), s32(dst_height)},
    };
    const VkExtent2D extent{
        .width = (std::max)(scaled_width, info.size.width) >> samples_x,
        .height = (std::max)(scaled_height, info.size.height) >> samples_y,
    };

    auto* view_ptr = blit_view.get();
    if (aspect_mask == VK_IMAGE_ASPECT_COLOR_BIT) {
        if (!blit_framebuffer)
            blit_framebuffer.emplace(*runtime, view_ptr, nullptr, extent, scale_up);
        if (info.num_samples > 1) {
            runtime->blit_image_helper.BlitColorMSAA(&*blit_framebuffer, *blit_view,
                dst_region, src_region);
        } else {
            runtime->blit_image_helper.BlitColor(&*blit_framebuffer, *blit_view,
                dst_region, src_region, operation, BLIT_OPERATION);
        }
    } else if ((aspect_mask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0) {
        if (!blit_framebuffer)
            blit_framebuffer.emplace(*runtime, nullptr, view_ptr, extent, scale_up);
        const bool has_stencil = (aspect_mask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
        const bool can_blit_stencil =
            has_stencil && runtime->device.IsExtShaderStencilExportSupported();
        if (info.num_samples > 1) {
            runtime->blit_image_helper.BlitDepthStencilMSAA(&*blit_framebuffer, *blit_view,
                dst_region, src_region);
        } else if (can_blit_stencil) {
            runtime->blit_image_helper.BlitDepthStencil(&*blit_framebuffer, *blit_view,
                dst_region, src_region, operation, BLIT_OPERATION);
        } else {
            runtime->blit_image_helper.BlitDepth(&*blit_framebuffer, *blit_view, dst_region,
                                                 src_region);
        }
    } else {
        // TODO: Use helper blits where applicable
        flags &= ~ImageFlagBits::Rescaled;
        LOG_ERROR(Render_Vulkan, "Device does not support scaling format {}", info.format);
        return false;
    }
    return true;
}

bool Image::NeedsScaleHelper() const {
    const auto& device = runtime->device;
    if (info.num_samples > 1) {
        return true;
    }
    static constexpr auto OPTIMAL_FORMAT = FormatType::Optimal;
    const auto vk_format =
        MaxwellToVK::SurfaceFormat(device, OPTIMAL_FORMAT, false, info.format).format;
    const auto blit_usage = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    const bool needs_blit_helper = !device.IsFormatSupported(vk_format, blit_usage, OPTIMAL_FORMAT);
    return needs_blit_helper;
}

ImageView::ImageView(TextureCacheRuntime& runtime, const VideoCommon::ImageViewInfo& info,
                     ImageId image_id_, Image& image)
    : VideoCommon::ImageViewBase{info, image.info, image_id_, image.gpu_addr},
      device{&runtime.device}, image_handle{image.Handle()},
      samples(ConvertSampleCount(image.info.num_samples)) {
    using Shader::TextureType;
    if (image.host_level_offset == 0) {
        range = HostRange(image, range);
    } else if (True(image.flags & ImageFlagBits::CompactLayers)) {
        compact_view_range = HostRange(image, range);
    }

    const VkImageAspectFlags aspect_mask = ImageViewAspectMask(info);
    std::array<SwizzleSource, 4> swizzle{
        SwizzleSource::R,
        SwizzleSource::G,
        SwizzleSource::B,
        SwizzleSource::A,
    };
    if (!info.IsRenderTarget()) {
        swizzle = info.Swizzle();
        TryTransformSwizzleIfNeeded(format, swizzle,
                        device->MustEmulateBGR565(),
                        !device->IsExt4444FormatsSupported());
        if ((aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0) {
            std::ranges::transform(swizzle, swizzle.begin(), ConvertGreenRed);
            SanitizeDepthStencilSwizzle(swizzle, device->SupportsDepthStencilSwizzleOne());
        }
    }
    auto format_info = MaxwellToVK::SurfaceFormat(*device, FormatType::Optimal, true, format);
    if (IsHugeAstcArray(*device, image.info) || IsUnevenMipRgba8Astc(*device, image.info)) {
        format_info.format = VideoCore::Surface::IsPixelFormatSRGB(format)
                                 ? VK_FORMAT_A8B8G8R8_SRGB_PACK32
                                 : VK_FORMAT_A8B8G8R8_UNORM_PACK32;
    } else if (IsOpaqueBc1Astc(*device, image.info) && IsPixelFormatASTC(format)) {
        format_info.format = VideoCore::Surface::IsPixelFormatSRGB(format)
                                 ? VK_FORMAT_BC1_RGBA_SRGB_BLOCK
                                 : VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    }
    const u8 view_caps = runtime.GetFormatViewCaps(format_info.format);
    supports_depth_comparison = (view_caps & 1u) != 0;
    supports_minmax_filter = (view_caps & 2u) != 0;
    if (VideoCommon::RenderTrace::Enabled() &&
        (aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0) {
        LOG_DEBUG(Render_Vulkan,
                  "Render trace depth view: docked={} address={:#x} guest_format={} vk_format={} "
                  "image={}x{} layers={} view={}x{} base_level={} base_layer={} layers={} "
                  "aspects={:#x} compare_supported={} render_target={}",
                  Settings::IsDockedMode(), image.gpu_addr, info.format,
                  static_cast<u32>(format_info.format), image.info.size.width, image.info.size.height,
                  image.info.resources.layers, size.width, size.height, range.base.level,
                  range.base.layer, range.extent.layers, aspect_mask, supports_depth_comparison,
                  info.IsRenderTarget());
    }
    requires_border_color_format = NeedsExplicitBorderColorFormat(format_info.format);
    swizzle_mapping = VkComponentMapping{
        .r = ComponentSwizzle(swizzle[0]),
        .g = ComponentSwizzle(swizzle[1]),
        .b = ComponentSwizzle(swizzle[2]),
        .a = ComponentSwizzle(swizzle[3]),
    };
    has_identity_swizzle = swizzle[0] == SwizzleSource::R && swizzle[1] == SwizzleSource::G &&
                           swizzle[2] == SwizzleSource::B && swizzle[3] == SwizzleSource::A;
    InitSamplerVariantMask();
    const VkImageUsageFlags requested_view_usage = ImageUsageFlags(format_info, format);
    const VkImageUsageFlags image_usage = image.UsageFlags();
    view_vk_format = format_info.format;
    view_clamped_usage = requested_view_usage & image_usage;
    view_subresource_range = MakeSubresourceRange(aspect_mask, HostRange(image, info.range));
    view_astc_decode_mode =
        device->IsExtAstcDecodeModeSupported() && IsLdrAstcFormat(format_info.format);
    is_rescaled_cached = image.IsRescaled();
    const auto allow = [&](TextureType tex_type) {
        allowed_view_types_mask |= static_cast<u8>(1u << static_cast<size_t>(tex_type));
    };
    switch (info.type) {
    case VideoCommon::ImageViewType::e1D:
    case VideoCommon::ImageViewType::e1DArray:
        allow(TextureType::Color1D);
        allow(TextureType::ColorArray1D);
        rt_texture_type = static_cast<u8>(TextureType::ColorArray1D);
        break;
    case VideoCommon::ImageViewType::e2D:
    case VideoCommon::ImageViewType::e2DArray:
    case VideoCommon::ImageViewType::Rect:
        allow(TextureType::Color2D);
        allow(TextureType::ColorArray2D);
        rt_texture_type = static_cast<u8>(TextureType::ColorArray2D);
        // Native shaders can sample six layers of a 2D array as a cube (point-light shadows).
        // Adapted from Duck912/eden-fefw a1b23ac3.
        if (info.type == VideoCommon::ImageViewType::e2DArray && info.range.extent.layers >= 6 &&
            image.info.num_samples == 1 && IsCubeCompatible(*device, image.info)) {
            allow(TextureType::ColorCube);
            if (info.range.extent.layers % 6 == 0) {
                allow(TextureType::ColorArrayCube);
            }
        }
        break;
    case VideoCommon::ImageViewType::e3D:
        allow(TextureType::Color3D);
        rt_texture_type = static_cast<u8>(TextureType::Color3D);
        break;
    case VideoCommon::ImageViewType::Cube:
    case VideoCommon::ImageViewType::CubeArray:
        allow(TextureType::ColorCube);
        allow(TextureType::ColorArrayCube);
        break;
    case VideoCommon::ImageViewType::Buffer:
        ASSERT(false);
        break;
    }
    if (info.IsRenderTarget() && rt_texture_type != Shader::NUM_TEXTURE_TYPES) {
        render_target = CreateLazyView(static_cast<TextureType>(rt_texture_type));
    }
}

VkImageView ImageView::CreateLazyView(Shader::TextureType tex_type) const noexcept {
    if (!device || image_handle == VK_NULL_HANDLE) {
        return VK_NULL_HANDLE;
    }
    const size_t idx = static_cast<size_t>(tex_type);
    const VkImageViewUsageCreateInfo image_view_usage{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
        .pNext = nullptr,
        .usage = view_clamped_usage,
    };
    const VkImageViewASTCDecodeModeEXT astc_decode_mode{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_ASTC_DECODE_MODE_EXT,
        .pNext = &image_view_usage,
        .decodeMode = VK_FORMAT_R8G8B8A8_UNORM,
    };
    const void* view_next = view_astc_decode_mode ? static_cast<const void*>(&astc_decode_mode)
                                                  : static_cast<const void*>(&image_view_usage);
    VkImageViewCreateInfo ci{
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = view_next,
        .flags = 0,
        .image = image_handle,
        .viewType = ImageViewType(tex_type),
        .format = view_vk_format,
        .components = swizzle_mapping,
        .subresourceRange = view_subresource_range,
    };
    switch (tex_type) {
    case Shader::TextureType::Color1D:
    case Shader::TextureType::Color2D:
        ci.subresourceRange.layerCount = 1;
        break;
    case Shader::TextureType::ColorCube:
        ci.subresourceRange.layerCount = 6;
        break;
    default:
        break;
    }
    vk::ImageView handle;
    try {
        handle = device->GetLogical().CreateImageView(ci);
    } catch (const vk::Exception& exception) {
        static std::atomic<u32> logged{};
        const VkResult result = exception.GetResult();
        if (logged.fetch_add(1, std::memory_order_relaxed) < 32 ||
            result == VK_ERROR_DEVICE_LOST) {
            LOG_ERROR(Render_Vulkan,
                      "vkCreateImageView failed: VkResult={} image={:#x} format={} type={} "
                      "size={}x{}x{} levels={}+{} layers={}+{}",
                      static_cast<s32>(result), gpu_addr, static_cast<s32>(ci.format),
                      static_cast<s32>(ci.viewType), size.width, size.height, size.depth,
                      ci.subresourceRange.baseMipLevel, ci.subresourceRange.levelCount,
                      ci.subresourceRange.baseArrayLayer, ci.subresourceRange.layerCount);
        }
        if (result == VK_ERROR_DEVICE_LOST) {
            device->ReportLoss();
        }
        const_cast<ImageView*>(this)->flags |= VideoCommon::ImageViewFlagBits::CreationFailed;
        return VK_NULL_HANDLE;
    }
    if (device->HasDebuggingToolAttached()) {
        handle.SetObjectNameEXT(VideoCommon::Name(*this, gpu_addr).c_str());
    }
    image_views[idx] = std::move(handle);
    return *image_views[idx];
}

ImageView::ImageView(TextureCacheRuntime& runtime, const VideoCommon::ImageViewInfo& info, ImageId image_id_, Image& image, const SlotVector<Image>& slot_imgs)
    : ImageView{runtime, info, image_id_, image}
{
    slot_images = &slot_imgs;
}

ImageView::ImageView(TextureCacheRuntime& runtime, const VideoCommon::ImageInfo& info,
                     const VideoCommon::ImageViewInfo& view_info, GPUVAddr gpu_addr_)
    : VideoCommon::ImageViewBase{info, view_info, gpu_addr_},
      buffer_size{static_cast<u32>(VideoCommon::CalculateGuestSizeInBytes(info))} {
    InitSamplerVariantMask();
}

ImageView::ImageView(TextureCacheRuntime& runtime, const VideoCommon::NullImageViewParams& params)
    : VideoCommon::ImageViewBase{params}, device{&runtime.device} {
    InitSamplerVariantMask();
    if (device->HasNullDescriptor()) {
        return;
    }

    // Handle fallback for devices without nullDescriptor
    ImageInfo info{};
    info.format = PixelFormat::A8B8G8R8_UNORM;

    null_images = std::make_unique<NullImages>();
    null_images->one_dimensional = MakeImage(*device, runtime.memory_allocator, info, {});
    image_handle = *null_images->one_dimensional;
    for (u32 i = 0; i < Shader::NUM_TEXTURE_TYPES; i++) {
        image_views[i] = MakeView(VK_FORMAT_A8B8G8R8_UNORM_PACK32, VK_IMAGE_ASPECT_COLOR_BIT);
    }

    info.type = ImageType::e2D;
    null_images->two_dimensional = MakeImage(*device, runtime.memory_allocator, info, {});
    const VkImage array_handle = *null_images->two_dimensional;
    static constexpr VkImageSubresourceRange array_range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    image_views[static_cast<size_t>(Shader::TextureType::ColorArray2D)] =
        device->GetLogical().CreateImageView(VkImageViewCreateInfo{
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = array_handle,
            .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY,
            .format = VK_FORMAT_A8B8G8R8_UNORM_PACK32,
            .subresourceRange = array_range,
        });
    runtime.scheduler.Record([array_handle](vk::CommandBuffer cmdbuf) {
        VkImageMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = array_handle,
            .subresourceRange = array_range,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, barrier);
        cmdbuf.ClearColorImage(array_handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               VkClearColorValue{}, array_range);
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, barrier);
    });
}

ImageView::~ImageView() = default;

VkImageView ImageView::DepthView() {
    if (!image_handle) {
        return VK_NULL_HANDLE;
    }
    if (depth_view) {
        return *depth_view;
    }
    const auto& info = MaxwellToVK::SurfaceFormat(*device, FormatType::Optimal, true, format);
    depth_view = MakeView(info.format, VK_IMAGE_ASPECT_DEPTH_BIT);
    return *depth_view;
}

VkImageView ImageView::StencilView() {
    if (!image_handle) {
        return VK_NULL_HANDLE;
    }
    if (stencil_view) {
        return *stencil_view;
    }
    const auto& info = MaxwellToVK::SurfaceFormat(*device, FormatType::Optimal, true, format);
    stencil_view = MakeView(info.format, VK_IMAGE_ASPECT_STENCIL_BIT);
    return *stencil_view;
}

VkImageView ImageView::ColorView() {
    if (!image_handle) {
        return VK_NULL_HANDLE;
    }
    if (color_view) {
        return *color_view;
    }
    color_view = MakeView(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT);
    return *color_view;
}

VkImageView ImageView::StorageView(Shader::TextureType texture_type,
                                   Shader::ImageFormat image_format, bool is_byte_addressed,
                                   std::optional<Shader::TexturePixelFormat> read_format) {
    if (is_byte_addressed &&
        (texture_type != Shader::TextureType::Color2D ||
         image_format != Shader::ImageFormat::R32_UINT ||
         !Shader::IsByteAddressed32BitColorFormat(static_cast<Shader::TexturePixelFormat>(format)) ||
         (type != VideoCommon::ImageViewType::e2D && type != VideoCommon::ImageViewType::Rect) ||
         samples != VK_SAMPLE_COUNT_1_BIT || range.extent.layers != 1 || range.extent.levels != 1 ||
         size.depth != 1 || size.width == 0 || size.height == 0 || !image_handle)) {
        throw Shader::RuntimeError("Unsupported byte-addressed B32 image binding: format {} type {} "
                                   "samples {} layers {} levels {} size {}x{}x{}",
                                   format, type, samples, range.extent.layers,
                                   range.extent.levels, size.width, size.height, size.depth);
    }
    if (image_handle) {
        if (image_format == Shader::ImageFormat::Typeless) {
            if (read_format) {
                if (const VkImageView view = TypelessReadView(texture_type, *read_format)) {
                    return view;
                }
            }
            if (!storage_views)
                storage_views.emplace();
            auto& view{storage_views->typeless[size_t(texture_type)]};
            if (!view) {
                auto info = MaxwellToVK::SurfaceFormat(*device, FormatType::Optimal, true, format);
                view = MakeView(info.format, VK_IMAGE_ASPECT_COLOR_BIT, texture_type);
            }
            return *view;
        }
        if (!storage_views)
            storage_views.emplace();
        auto& views{storage_views->formats[static_cast<size_t>(image_format)]};
        auto& view{views[size_t(texture_type)]};
        if (!view)
            view = MakeView(Format(image_format), VK_IMAGE_ASPECT_COLOR_BIT, texture_type);
        return *view;
    }
    return VK_NULL_HANDLE;
}

VkImageView ImageView::TypelessReadView(Shader::TextureType texture_type,
                                        Shader::TexturePixelFormat read_format) {
    const auto read_pixel_format{static_cast<PixelFormat>(read_format)};
    for (const ReadFormatView& view : typeless_read_views) {
        if (view.format == read_pixel_format && view.texture_type == texture_type) {
            return *view.handle;
        }
    }
    const VkFormat host_format{
        MaxwellToVK::SurfaceFormat(*device, FormatType::Optimal, false, read_pixel_format).format};
    // Without format lists images aren't mutable: keep the layout-identical A8B8G8R8 format.
    const auto rgba_format{device->IsKhrImageFormatListSupported()
                               ? TypelessReadViewFormat(host_format)
                               : std::nullopt};
    const VkFormat vk_format{rgba_format.value_or(host_format)};
    const bool view_compatible{
        VideoCore::Surface::IsViewCompatible(format, read_pixel_format, false, true)};
    const bool same_host_format{
        !rgba_format &&
        host_format == MaxwellToVK::SurfaceFormat(*device, FormatType::Optimal, true, format).format};
    if (!view_compatible && !same_host_format) {
        static std::atomic_bool logged{};
        if (!logged.exchange(true)) {
            LOG_WARNING(Render_Vulkan,
                        "Typeless image read declared format {} but the bound image at 0x{:x} is "
                        "{}, which it can't view as; reading it in its own format",
                        read_pixel_format, gpu_addr, format);
        }
        return VK_NULL_HANDLE;
    }
    if (Shader::TypelessReadFormat(static_cast<Shader::TexturePixelFormat>(format), true) !=
        read_format) {
        static std::atomic_bool logged{};
        if (!logged.exchange(true)) {
            LOG_WARNING(Render_Vulkan,
                        "Typeless image read translated for a {} image now binds a {} image at "
                        "0x{:x}, whose texels it reads as {}",
                        read_pixel_format, format, gpu_addr, read_pixel_format);
        }
    }
    return *typeless_read_views
                .emplace_back(ReadFormatView{
                    .format = read_pixel_format,
                    .texture_type = texture_type,
                    .handle = MakeView(vk_format, VK_IMAGE_ASPECT_COLOR_BIT, texture_type),
                })
                .handle;
}

bool ImageView::IsRescaled() const noexcept {
    return is_rescaled_cached;
}

vk::ImageView ImageView::MakeView(VkFormat vk_format, VkImageAspectFlags aspect_mask,
                                  std::optional<Shader::TextureType> texture_type) {
    VkImageViewType view_type = ImageViewType(type);
    VkImageSubresourceRange subresource_range =
        MakeSubresourceRange(aspect_mask, compact_view_range.value_or(range));
    const auto is_3d = [](VkImageViewType t) { return t == VK_IMAGE_VIEW_TYPE_3D; };
    if (texture_type && is_3d(ImageViewType(*texture_type)) != is_3d(view_type)) {
        // A 3D view of a 2D image (or the reverse) is invalid in Vulkan and aborts on Metal; keep
        // the image's own type when the shader's declared dimension disagrees with it.
        LOG_WARNING(Render_Vulkan,
                    "Shader image type {} does not match view type {} at 0x{:x} (format={} "
                    "size={}x{}x{}), using the view type",
                    *texture_type, type, gpu_addr, format, size.width, size.height, size.depth);
        texture_type.reset();
    }
    if (texture_type) {
        view_type = ImageViewType(*texture_type);
        switch (view_type) {
        case VK_IMAGE_VIEW_TYPE_1D_ARRAY:
        case VK_IMAGE_VIEW_TYPE_2D_ARRAY:
        case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY:
            break;
        default:
            subresource_range.layerCount = 1;
            break;
        }
    }
    return device->GetLogical().CreateImageView({
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .image = image_handle,
        .viewType = view_type,
        .format = vk_format,
        .components{
            .r = VK_COMPONENT_SWIZZLE_IDENTITY,
            .g = VK_COMPONENT_SWIZZLE_IDENTITY,
            .b = VK_COMPONENT_SWIZZLE_IDENTITY,
            .a = VK_COMPONENT_SWIZZLE_IDENTITY,
        },
        .subresourceRange = subresource_range,
    });
}

CustomBorderColorBudget::~CustomBorderColorBudget() {
    Release();
}

CustomBorderColorBudget::CustomBorderColorBudget(CustomBorderColorBudget&& rhs) noexcept
    : device_ptr{std::exchange(rhs.device_ptr, nullptr)}, held{std::exchange(rhs.held, 0)} {}

CustomBorderColorBudget& CustomBorderColorBudget::operator=(
    CustomBorderColorBudget&& rhs) noexcept {
    if (this != &rhs) {
        Release();
        device_ptr = std::exchange(rhs.device_ptr, nullptr);
        held = std::exchange(rhs.held, 0);
    }
    return *this;
}

bool CustomBorderColorBudget::TryAcquire(const Device& device, size_t count) {
    if (!device.TryReserveCustomBorderColorSamplers(count)) {
        return false;
    }
    device_ptr = &device;
    held += count;
    return true;
}

void CustomBorderColorBudget::Release(size_t count) noexcept {
    device_ptr->ReleaseCustomBorderColorSamplers(count);
    held -= count;
}

void CustomBorderColorBudget::Release() noexcept {
    if (device_ptr != nullptr) {
        Release(held);
    }
    device_ptr = nullptr;
}

f32 TextureCacheRuntime::OcarinaFsrLodBias() {
    if (!ocarina_fsr_lod_bias) {
        const bool ocarina = Settings::GetCurrentProgramID() == 0x0400486024DEC000ULL;
        ocarina_fsr_lod_bias =
            ocarina ? VideoCommon::OcarinaFsrLodBias(ResolveOcarinaUpscaler(device)) : 0.0f;
    }
    return *ocarina_fsr_lod_bias;
}

Sampler::Sampler(TextureCacheRuntime& runtime, const Tegra::Texture::TSCEntry& tsc) {
    const auto& device = runtime.device;
    device_ptr = &device;
    descriptor = tsc;
    border_color = tsc.BorderColor();
    srgb_border_color = tsc.SrgbBorderColor();

    const f32 max_anisotropy = std::clamp(tsc.MaxAnisotropy(), 1.0f, 16.0f);
    default_anisotropy = static_cast<f32>(1U << tsc.max_anisotropy);

    const VkFilter mag_filter{MaxwellToVK::Sampler::Filter(tsc.mag_filter)};
    const VkFilter min_filter{MaxwellToVK::Sampler::Filter(tsc.min_filter)};
    const VkSamplerMipmapMode mipmap_mode{MaxwellToVK::Sampler::MipmapMode(tsc.mipmap_filter)};

    const VkSamplerAddressMode wrap_u{
        MaxwellToVK::Sampler::WrapMode(device, tsc.wrap_u, tsc.mag_filter)};
    const VkSamplerAddressMode wrap_v{
        MaxwellToVK::Sampler::WrapMode(device, tsc.wrap_v, tsc.mag_filter)};
    const VkSamplerAddressMode wrap_p{
        MaxwellToVK::Sampler::WrapMode(device, tsc.wrap_p, tsc.mag_filter)};
    const bool samples_border = wrap_u == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
                                wrap_v == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
                                wrap_p == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;

    reduction_mode = MaxwellToVK::SamplerReduction(tsc.reduction_filter);

    has_added_anisotropy = max_anisotropy > default_anisotropy;
    has_linear_filtering = mag_filter == VK_FILTER_LINEAR || min_filter == VK_FILTER_LINEAR ||
                           mipmap_mode == VK_SAMPLER_MIPMAP_MODE_LINEAR;
    has_depth_comparison = tsc.depth_compare_enabled != 0;
    has_minmax_reduction = reduction_mode != VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE_EXT;
    has_srgb_border_color = tsc.srgb_conversion != 0 && srgb_border_color != border_color;
    if (has_minmax_reduction && !device.IsExtSamplerFilterMinmaxSupported()) {
        LOG_WARNING(Render_Vulkan, "VK_EXT_sampler_filter_minmax is required");
        has_minmax_reduction = false;
    }
    has_custom_border_colors = samples_border && device.IsCustomBorderColorUsable();
    needs_swizzle_mapping = has_custom_border_colors && device.NeedsBorderColorSwizzleMapping();

    if (has_custom_border_colors && GPU::Logging::IsActive()) {
        GPU::Logging::GPULogger::GetInstance().LogExtensionUsage(
            "VK_EXT_custom_border_color", "Sampler::Sampler");
    }
    if (device.IsExtBorderColorSwizzleSupported() && GPU::Logging::IsActive()) {
        GPU::Logging::GPULogger::GetInstance().LogExtensionUsage(
            "VK_EXT_border_color_swizzle", "Sampler::Sampler");
    }

    f32 min_lod = 0.0f;
    f32 max_lod = 0.25f;
    // The Duskbloods: a sampler without mipmap filtering still reads the level an explicit LOD
    // selects, as on the console. Its bloom blurs level 1 of its mip chain with
    // textureLod(..., 1.0) through such a sampler; clamped to level 0 it read a level nothing
    // wrote (zeros, or stale NaNs that spread into black and purple blocks). Its LOD clamps then
    // apply with nearest level selection, to implicit LODs too.
    constexpr u64 DuskbloodsNetworkTestProgramId = 0x0400D1D02399A000ULL;
    const bool mip_none_lods = tsc.mipmap_filter == TextureMipmapFilter::None &&
                               Settings::GetCurrentProgramID() == DuskbloodsNetworkTestProgramId;
    if (tsc.mipmap_filter != TextureMipmapFilter::None || mip_none_lods) {
        min_lod = tsc.MinLod();
        max_lod = tsc.MaxLod();
        // EDEN_NX2_FORCE_LOD0: sample only the top mip level (debug aid for mip layout problems).
        if (static const bool force_lod0 = std::getenv("EDEN_NX2_FORCE_LOD0") != nullptr; force_lod0) {
            min_lod = 0.0f;
            max_lod = 0.25f;
        }
    }
    // Ocarina with FSR: FSR renders below the output size, so textures would pick the render
    // size's mips; the bias keeps the output's detail (VideoCommon::OcarinaFsrLodBias).
    f32 lod_bias = tsc.LodBias();
    ocarina_fsr_failed = &runtime.ocarina_fsr_failed;
    if (const f32 fsr_lod_bias = runtime.OcarinaFsrLodBias();
        fsr_lod_bias != 0.0f && tsc.mipmap_filter != TextureMipmapFilter::None) {
        const f32 biased = std::clamp(lod_bias + fsr_lod_bias, -15.0f, 15.0f);
        added_lod_bias = biased - lod_bias;
        lod_bias = biased;
    }
    if (!device.SupportsSamplerMipLodBias()) {
        lod_bias = 0.0f;
        added_lod_bias = 0.0f;
    }
    base_ci = VkSamplerCreateInfo{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .magFilter = mag_filter,
        .minFilter = min_filter,
        .mipmapMode = mipmap_mode,
        .addressModeU = wrap_u,
        .addressModeV = wrap_v,
        .addressModeW = wrap_p,
        .mipLodBias = lod_bias,
        .anisotropyEnable = static_cast<VkBool32>(max_anisotropy > 1.0f),
        .maxAnisotropy = max_anisotropy,
        .compareEnable = static_cast<VkBool32>(tsc.depth_compare_enabled),
        .compareOp = MaxwellToVK::Sampler::DepthCompareFunction(tsc.depth_compare_func),
        .minLod = min_lod,
        .maxLod = max_lod,
        .borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT,
        .unnormalizedCoordinates = VK_FALSE,
    };
    variants.reserve(1);
    Emplace(VariantKey{}, &runtime.fallback_sampler);
    default_handle = variants.front().binding.handle;
    variant_check_mask = static_cast<u8>(
        (has_added_anisotropy ? 0x01u : 0u) | (has_linear_filtering ? 0x02u : 0u) |
        (has_minmax_reduction ? 0x04u : 0u) | (has_custom_border_colors ? 0x08u : 0u) |
        (has_srgb_border_color ? 0x10u : 0u) | (needs_swizzle_mapping ? 0x20u : 0u) |
        (has_depth_comparison ? 0x40u : 0u) | (added_lod_bias != 0.0f ? 0x80u : 0u));
    if (!runtime.fallback_sampler.handle) {
        runtime.fallback_sampler = variants.front().binding;
    }
}

void ImageView::InitSamplerVariantMask() noexcept {
    sampler_variant_mask = static_cast<u8>(
        (!SupportsAnisotropy() ? 0x01u : 0u) |
        (IsPixelFormatInteger(format) ? 0x02u : 0u) |
        (!supports_minmax_filter ? 0x04u : 0u) |
        (requires_border_color_format ? 0x08u : 0u) |
        (IsPixelFormatSRGB(format) ? 0x10u : 0u) |
        (!has_identity_swizzle ? 0x20u : 0u));
}

Sampler::VariantKey Sampler::MakeKey(const ImageView& image_view, bool is_depth) const noexcept {
    VariantKey key{};
    key.reduce_anisotropy = has_added_anisotropy && !image_view.SupportsAnisotropy();
    key.force_nearest = has_linear_filtering && IsPixelFormatInteger(image_view.format);
    key.drop_reduction = has_minmax_reduction && !image_view.SupportsMinmaxFilter();
    key.drop_custom_border = has_custom_border_colors && image_view.RequiresBorderColorFormat();
    key.srgb_border = has_srgb_border_color && IsPixelFormatSRGB(image_view.format);
    // A compare-enabled TSC read by a plain (non-Dref) sample: Maxwell ignores the comparison,
    // Vulkan leaves it undefined and AMD returns the 0/1 compare result (Ocarina forest fog
    // composite read alpha 0 -> black screen). Use a variant without comparison.
    key.drop_compare = has_depth_comparison && !is_depth;
    // The FSR bias is for the game's textures. Images the GPU wrote (render targets: bloom and
    // blur chains, reflections, fog) keep the game's own bias, or they'd read a mip too sharp.
    // So does every image in handheld mode (the console mode can change in-session), and after
    // the upscaler failed this session (the game's pass runs again).
    if (added_lod_bias != 0.0f) {
        const Image* const image = image_view.BackingImage();
        key.drop_lod_bias = !VideoCommon::KeepOcarinaFsrLodBias(
            Settings::IsDockedMode(), *ocarina_fsr_failed,
            image != nullptr && True(image->flags & ImageFlagBits::GpuModified));
    }
    if (needs_swizzle_mapping && !key.drop_custom_border && !image_view.HasIdentitySwizzle()) {
        const VkComponentMapping& mapping = image_view.Swizzle();
        key.swizzle = {mapping.r, mapping.g, mapping.b, mapping.a};
    }
    return key;
}

VkSampler Sampler::Find(const VariantKey& key) const noexcept {
    const auto it = std::ranges::find(variants, key, &Variant::key);
    if (it == variants.end()) {
        return VK_NULL_HANDLE;
    }
    return it->binding.handle;
}

VkSampler Sampler::Emplace(VariantKey key, const SamplerBinding* fallback) {
    bool custom_border = has_custom_border_colors && !key.drop_custom_border;
    if (custom_border && !custom_border_color_budget.TryAcquire(*device_ptr, 1)) {
        static bool warned_budget = false;
        if (!warned_budget) {
            warned_budget = true;
        }
        custom_border = false;
        key.drop_custom_border = true;
        key.swizzle = {};
        if (const VkSampler existing = Find(key); existing != VK_NULL_HANDLE) {
            return existing;
        }
    }

    std::array<float, 4> color = border_color;
    if (key.srgb_border) {
        color = srgb_border_color;
    }
    const VkSamplerCustomBorderColorCreateInfoEXT border_ci{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT,
        .pNext = nullptr,
        .customBorderColor = std::bit_cast<VkClearColorValue>(color),
        .format = VK_FORMAT_UNDEFINED,
    };
    const VkSamplerBorderColorComponentMappingCreateInfoEXT mapping_ci{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_BORDER_COLOR_COMPONENT_MAPPING_CREATE_INFO_EXT,
        .pNext = &border_ci,
        .components{key.swizzle[0], key.swizzle[1], key.swizzle[2], key.swizzle[3]},
        .srgb = VK_FALSE,
    };
    const void* chain = nullptr;
    if (custom_border) {
        chain = &border_ci;
        if (key.HasSwizzle()) {
            chain = &mapping_ci;
        }
    }
    const VkSamplerReductionModeCreateInfoEXT reduction_ci{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO_EXT,
        .pNext = chain,
        .reductionMode = reduction_mode,
    };
    if (has_minmax_reduction && !key.drop_reduction) {
        chain = &reduction_ci;
    }

    VkSamplerCreateInfo create_info = base_ci;
    if (key.drop_lod_bias) {
        create_info.mipLodBias -= added_lod_bias;
    }
    if (key.drop_compare) {
        create_info.compareEnable = VK_FALSE;
    }
    create_info.pNext = chain;
    if (key.force_nearest) {
        create_info.magFilter = VK_FILTER_NEAREST;
        create_info.minFilter = VK_FILTER_NEAREST;
        create_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        create_info.anisotropyEnable = VK_FALSE;
        create_info.maxAnisotropy = 1.0f;
    } else if (key.reduce_anisotropy) {
        create_info.anisotropyEnable = static_cast<VkBool32>(default_anisotropy > 1.0f);
        create_info.maxAnisotropy = default_anisotropy;
    }
    if (!custom_border) {
        create_info.borderColor = ConvertBorderColor(color);
    }
    Variant variant{
        .key = key,
        .sampler = {},
        .binding = {.compatibility = {
                        .mag_linear = create_info.magFilter == VK_FILTER_LINEAR,
                        .min_linear = create_info.minFilter == VK_FILTER_LINEAR,
                        .mipmap_linear = create_info.mipmapMode == VK_SAMPLER_MIPMAP_MODE_LINEAR,
                        .anisotropy = create_info.anisotropyEnable != VK_FALSE,
                        .compare = create_info.compareEnable != VK_FALSE,
                        .minmax = has_minmax_reduction && !key.drop_reduction,
                        .clamp_to_border =
                            create_info.addressModeU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
                            create_info.addressModeV == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
                            create_info.addressModeW == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
                        .custom_border = custom_border,
                    }},
    };
    try {
        variant.sampler = device_ptr->GetLogical().CreateSampler(create_info);
        variant.binding.handle = *variant.sampler;
    } catch (const vk::Exception& exception) {
        if (custom_border) {
            custom_border_color_budget.Release(1);
        }
        const VkResult result = exception.GetResult();
        if (result != VK_ERROR_TOO_MANY_OBJECTS && result != VK_ERROR_OUT_OF_HOST_MEMORY &&
            result != VK_ERROR_OUT_OF_DEVICE_MEMORY) {
            throw;
        }
        const auto compatible = std::ranges::find_if(variants, [&](const Variant& existing) {
            return existing.binding.compatibility == variant.binding.compatibility &&
                   (!custom_border || existing.key.swizzle == key.swizzle);
        });
        if (compatible != variants.end()) {
            variant.binding.handle = compatible->binding.handle;
        } else if (fallback && fallback->compatibility == variant.binding.compatibility &&
                   !custom_border) {
            variant.binding.handle = fallback->handle;
        }
        if (!variant.binding.handle) {
            throw;
        }
        static std::atomic<u32> warnings{0};
        if (warnings.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_ERROR(Render_Vulkan,
                      "The driver refused a sampler ({}, its limit is {}): using another one",
                      exception.what(), device_ptr->GetMaxSamplerAllocationCount());
        }
    }
    variants.push_back(std::move(variant));
    return variants.back().binding.handle;
}

VkSampler Sampler::HandleForSlow(const ImageView& image_view, bool is_depth) {
    VariantKey key = MakeKey(image_view, is_depth);
    if (variants.size() >= MAX_VARIANTS) {
        key.srgb_border = false;
        key.swizzle = {};
    }
    VkSampler handle = key == VariantKey{} ? default_handle : Find(key);
    if (handle == VK_NULL_HANDLE) {
        handle = Emplace(key);
    }
    if (key.drop_lod_bias && drop_lod_bias_handle == VK_NULL_HANDLE &&
        key == VariantKey{.drop_lod_bias = true}) {
        drop_lod_bias_handle = handle;
    }
    if (VideoCommon::RenderTrace::Enabled() && (is_depth || has_depth_comparison)) {
        static thread_local std::set<std::tuple<VkSampler, VkImage, s32, s32, s32, bool, bool>> seen;
        if (seen.size() < 4096 &&
            seen.emplace(handle, image_view.ImageHandle(), image_view.range.base.level,
                         image_view.range.base.layer, image_view.range.extent.layers,
                         is_depth, Settings::IsDockedMode()).second) {
            LOG_DEBUG(Render_Vulkan,
                      "Render trace depth sampler: docked={} address={:#x} format={} {}x{} "
                      "base_level={} base_layer={} layers={} shader_depth={} compare_enable={} compare_op={} "
                      "compare_supported={} min_filter={} mag_filter={} border={} address_modes={}/{}/{}",
                      Settings::IsDockedMode(), image_view.GpuAddr(), image_view.format,
                      image_view.size.width, image_view.size.height, image_view.range.base.level,
                      image_view.range.base.layer,
                      image_view.range.extent.layers, is_depth, base_ci.compareEnable,
                      static_cast<u32>(base_ci.compareOp), image_view.SupportsDepthComparison(),
                      static_cast<u32>(key.force_nearest ? VK_FILTER_NEAREST : base_ci.minFilter),
                      static_cast<u32>(key.force_nearest ? VK_FILTER_NEAREST : base_ci.magFilter),
                      static_cast<u32>(base_ci.borderColor), static_cast<u32>(base_ci.addressModeU),
                      static_cast<u32>(base_ci.addressModeV), static_cast<u32>(base_ci.addressModeW));
        }
    }
    return handle;
}

Framebuffer::Framebuffer(TextureCacheRuntime& runtime, std::span<ImageView*, NUM_RT> color_buffers,
                         ImageView* depth_buffer, const VideoCommon::RenderTargets& key)
    : render_area{VkExtent2D{
          .width = key.size.width,
          .height = key.size.height,
      }} {
    CreateFramebuffer(runtime, color_buffers, depth_buffer, key.is_rescaled);
    if (runtime.device.HasDebuggingToolAttached()) {
        framebuffer.SetObjectNameEXT(VideoCommon::Name(key).c_str());
    }
}

Framebuffer::Framebuffer(TextureCacheRuntime& runtime, ImageView* color_buffer,
                         ImageView* depth_buffer, VkExtent2D extent, bool is_rescaled_)
    : render_area{extent} {
    std::array<ImageView*, NUM_RT> color_buffers{color_buffer};
    CreateFramebuffer(runtime, color_buffers, depth_buffer, is_rescaled_);
}

Framebuffer::~Framebuffer() = default;

void Framebuffer::CreateFramebuffer(TextureCacheRuntime& runtime,
                                    std::span<ImageView*, NUM_RT> color_buffers,
                                    ImageView* depth_buffer, bool is_rescaled_) {
    // A slot left out below must not read as attachment 0.
    rt_map.fill(NO_ATTACHMENT);
    boost::container::small_vector<VkImageView, NUM_RT * 2 + 2> attachments;
    RenderPassKey renderpass_key{};
    // A framebuffer can't have more layers than any of its attachments: one with more layers
    // than a color target makes the driver write the extra layers past that image's memory.
    s32 num_layers = (std::numeric_limits<s32>::max)();

    is_rescaled = is_rescaled_;
    misses_attachment = false;
    const auto& resolution = runtime.resolution;

    u32 width = (std::numeric_limits<u32>::max)();
    u32 height = (std::numeric_limits<u32>::max)();
    for (size_t index = 0; index < NUM_RT; ++index) {
        const ImageView* const color_buffer = color_buffers[index];
        if (!color_buffer || !color_buffer->RenderTarget()) {
            misses_attachment |= color_buffer != nullptr;
            renderpass_key.color_formats[index] = PixelFormat::Invalid;
            continue;
        }
        width = (std::min)(width, is_rescaled ? resolution.ScaleUp(color_buffer->size.width)
                                            : color_buffer->size.width);
        height = (std::min)(height, is_rescaled ? resolution.ScaleUp(color_buffer->size.height)
                                              : color_buffer->size.height);
        attachments.push_back(color_buffer->RenderTarget());
        color_views[index] = color_buffer->RenderTarget();
        num_color_slots = static_cast<u32>(index + 1);
        renderpass_key.color_formats[index] = color_buffer->format;
        num_layers = (std::min)(num_layers, color_buffer->range.extent.layers);
        images[num_images] = color_buffer->ImageHandle();
        image_ranges[num_images] = MakeSubresourceRange(color_buffer);
        rt_map[index] = num_images;
        samples = color_buffer->Samples();
        ++num_images;
    }
    const size_t num_colors = attachments.size();
    VkImage depth_image = VK_NULL_HANDLE;
    VkImageAspectFlags depth_aspect_mask = 0;
    if (depth_buffer && depth_buffer->RenderTarget()) {
        width = (std::min)(width, is_rescaled ? resolution.ScaleUp(depth_buffer->size.width)
                                            : depth_buffer->size.width);
        height = (std::min)(height, is_rescaled ? resolution.ScaleUp(depth_buffer->size.height)
                                              : depth_buffer->size.height);
        attachments.push_back(depth_buffer->RenderTarget());
        depth_view = depth_buffer->RenderTarget();
        renderpass_key.depth_format = depth_buffer->format;
        {
            const auto type = VideoCore::Surface::GetFormatType(depth_buffer->format);
            format_has_depth = type == VideoCore::Surface::SurfaceType::Depth ||
                               type == VideoCore::Surface::SurfaceType::DepthStencil;
            format_has_stencil = type == VideoCore::Surface::SurfaceType::Stencil ||
                                 type == VideoCore::Surface::SurfaceType::DepthStencil;
        }
        num_layers = (std::min)(num_layers, depth_buffer->range.extent.layers);
        images[num_images] = depth_buffer->ImageHandle();
        const VkImageSubresourceRange subresource_range = MakeSubresourceRange(depth_buffer);
        image_ranges[num_images] = subresource_range;
        samples = depth_buffer->Samples();
        ++num_images;
        has_depth = (subresource_range.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
        has_stencil = (subresource_range.aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
        depth_image = depth_buffer->ImageHandle();
        depth_aspect_mask = subresource_range.aspectMask;
    } else {
        misses_attachment |= depth_buffer != nullptr;
        renderpass_key.depth_format = PixelFormat::Invalid;
    }
    if (num_layers == (std::numeric_limits<s32>::max)()) {
        num_layers = 1;
    }
    layers = static_cast<u32>((std::max)(num_layers, 1));
    LOG_DEBUG(Render_Vulkan,
              "Framebuffer layers: layers={}, color0_layers={}, depth_layers={}, attachments={}",
              layers, color_buffers[0] ? color_buffers[0]->range.extent.layers : 0,
              depth_buffer ? depth_buffer->range.extent.layers : 0, attachments.size());
    renderpass_key.samples = samples;
    const bool do_resolve_color = ENABLE_MSAA_TILER_RESOLVE &&
        samples != VK_SAMPLE_COUNT_1_BIT && num_colors > 0 && runtime.device.IsTiler();
    renderpass_key.resolve_color = do_resolve_color;

    const bool do_resolve_depth_stencil = ENABLE_MSAA_TILER_RESOLVE &&
        samples != VK_SAMPLE_COUNT_1_BIT && depth_image != VK_NULL_HANDLE &&
        runtime.device.IsTiler() &&
        SupportsDepthStencilResolve(runtime.device, renderpass_key.depth_format);
    renderpass_key.resolve_depth_stencil = do_resolve_depth_stencil;

    discard_msaa_color =
        ENABLE_MSAA_RESOLVE_CONSUME && ENABLE_MSAA_COLOR_DISCARD && do_resolve_color;
    discard_msaa_depth_stencil = ENABLE_MSAA_RESOLVE_CONSUME &&
                                 ENABLE_MSAA_DEPTH_STENCIL_DISCARD && do_resolve_depth_stencil;

    renderpass = runtime.render_pass_cache.Get(renderpass_key);
    render_pass_key = renderpass_key;
    render_pass_cache = &runtime.render_pass_cache;
    runtime_ptr = &runtime;
    render_area.width = (std::min)(render_area.width, width);
    render_area.height = (std::min)(render_area.height, height);
    const FramebufferSize size = ClampFramebufferSize(
        {render_area.width, render_area.height, layers},
        {runtime.device.GetMaxFramebufferWidth(), runtime.device.GetMaxFramebufferHeight(),
         runtime.device.GetMaxFramebufferLayers()});
    render_area = VkExtent2D{.width = size.width, .height = size.height};
    layers = size.layers;

    if (do_resolve_color) {
        for (size_t index = 0; index < NUM_RT; ++index) {
            const PixelFormat format = renderpass_key.color_formats[index];
            if (format == PixelFormat::Invalid) {
                continue;
            }
            const VkFormat vk_format =
                MaxwellToVK::SurfaceFormat(runtime.device, FormatType::Optimal, true, format).format;
            const VkImage msaa_image = images[rt_map[index]];
            attachments.push_back(runtime.GetOrCreateResolveShadow(
                msaa_image, vk_format, render_area, layers, VK_IMAGE_ASPECT_COLOR_BIT));
            resolve_shadow_images[num_resolve_shadows++] = msaa_image;
        }
    }

    if (do_resolve_depth_stencil) {
        const VkFormat vk_format =
            MaxwellToVK::SurfaceFormat(runtime.device, FormatType::Optimal, true,
                                       renderpass_key.depth_format)
                .format;
        attachments.push_back(runtime.GetOrCreateResolveShadow(depth_image, vk_format, render_area,
                                                               layers, depth_aspect_mask));
        resolve_shadow_images[num_resolve_shadows++] = depth_image;
    }

    num_color_buffers = static_cast<u32>(num_colors);
    framebuffer = runtime.device.GetLogical().CreateFramebuffer({
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .renderPass = renderpass,
        .attachmentCount = static_cast<u32>(attachments.size()),
        .pAttachments = attachments.data(),
        .width = render_area.width,
        .height = render_area.height,
        .layers = layers,
    });
}

void Framebuffer::MarkResolveShadowsUpToDate() const {
    if (runtime_ptr == nullptr) {
        return;
    }
    for (u32 index = 0; index < num_resolve_shadows; ++index) {
        runtime_ptr->MarkResolveShadowUpToDate(resolve_shadow_images[index]);
    }
}

VkRenderPass Framebuffer::RenderPassVariant(u32 color_clear_mask, bool depth_stencil_clear,
                                            u32 color_discard_mask,
                                            bool depth_stencil_discard) const {
    if (color_clear_mask == 0 && !depth_stencil_clear && color_discard_mask == 0 &&
        !depth_stencil_discard) {
        return renderpass;
    }
    static_assert(NUM_RT <= 8);
    const u32 variant_key = color_clear_mask | (color_discard_mask << 8) |
                            (static_cast<u32>(depth_stencil_clear) << 16) |
                            (static_cast<u32>(depth_stencil_discard) << 17);
    for (u32 index = 0; index < num_memoized_variants; ++index) {
        if (variant_keys[index] == variant_key) {
            return variant_render_passes[index];
        }
    }
    RenderPassKey key = render_pass_key;
    key.color_clear_mask = color_clear_mask;
    key.depth_stencil_clear = depth_stencil_clear;
    key.color_discard_mask = color_discard_mask;
    key.depth_stencil_discard = depth_stencil_discard;
    const VkRenderPass variant = render_pass_cache->Get(key);
    if (num_memoized_variants < variant_keys.size()) {
        variant_keys[num_memoized_variants] = variant_key;
        variant_render_passes[num_memoized_variants] = variant;
        ++num_memoized_variants;
    }
    return variant;
}

void TextureCacheRuntime::AccelerateImageUpload(
    Image& image, const StagingBufferRef& map,
    std::span<const VideoCommon::SwizzleParameters> swizzles,
    u32 z_start, u32 z_count) {

    if (IsPixelFormatASTC(image.info.format)) {
        if (bc_encoder_pass && WillUseGpuBcnTranscode(device, image.info)) {
            return TranscodeAstcToBcn(image, map, swizzles);
        }
        return astc_decoder_pass->Assemble(image, map, swizzles);
    }

    if (!Settings::values.gpu_unswizzle_enabled.GetValue() || !bl3d_unswizzle_pass) {
        if (IsPixelFormatBCn(image.info.format) && image.info.type == ImageType::e3D) {
            ASSERT(false && "GPU unswizzle is disabled for BCn 3D texture");
        }
        ASSERT(false);
        return;
    }

    if (bl3d_unswizzle_pass && IsPixelFormatBCn(image.info.format) && image.info.type == ImageType::e3D && image.info.resources.levels == 1 && image.info.resources.layers == 1) {
        return bl3d_unswizzle_pass->Unswizzle(image, map, swizzles, z_start, z_count);
    }

    ASSERT(false);
}

void TextureCacheRuntime::AccelerateImageUploadLayers(
    Image& image, const StagingBufferRef& map,
    std::span<const VideoCommon::SwizzleParameters> swizzles, std::span<const u32> layers) {
    astc_decoder_pass->AssembleLayers(image, map, swizzles, layers);
}

u64 TextureCacheRuntime::PendingTranscode::DecodeBytes() const {
    u64 bytes{};
    for (u32 level = 0; level < levels; ++level) {
        bytes += u64{(std::max)(width >> level, 1U)} * (std::max)(height >> level, 1U) * 4;
    }
    return bytes * layers;
}

void TextureCacheRuntime::NoteAstcTranscode(bool fused, u64 output_bytes, u64 rgba8_bytes,
                                           bool chunked) {
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_TRANSCODE_LOG");
        return value != nullptr && std::string_view{value} == "1";
    }();
    if (!enabled) {
        return;
    }
    auto& meter = astc_transcode_meter;
    const auto now = std::chrono::steady_clock::now();
    if (meter.fused == 0 && meter.two_pass == 0) {
        meter.window_start = now;
    }
    ++(fused ? meter.fused : meter.two_pass);
    meter.chunked += chunked ? 1U : 0U;
    meter.rgba8_bytes += rgba8_bytes;
    meter.bc_bytes += output_bytes;
    u64 in_flight{};
    u64 resident{};
    for (const auto& pending : pending_transcodes) {
        const u64 bytes = pending.DecodeBytes();
        resident += bytes;
        if (!scheduler.IsFree(pending.tick)) {
            in_flight += bytes;
        }
    }
    for (const auto& free : free_transcodes) {
        resident += free.DecodeBytes();
    }
    meter.peak_in_flight = (std::max)(meter.peak_in_flight, in_flight);
    meter.peak_resident = (std::max)(meter.peak_resident, resident);
    const auto elapsed = now - meter.window_start;
    if (elapsed >= std::chrono::seconds{5}) {
        constexpr double mib = 1.0 / (1024 * 1024);
        LOG_INFO(Render_Vulkan,
                 "ASTC BC transcode: {} fused, {} two-pass in {} ms ({} chunked); "
                 "RGBA8 payload {:.1f} MiB, BC output {:.1f} MiB; peak decode images "
                 "{:.1f} MiB in flight, {:.1f} MiB resident",
                 meter.fused, meter.two_pass,
                 std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(),
                 meter.chunked, static_cast<double>(meter.rgba8_bytes) * mib,
                 static_cast<double>(meter.bc_bytes) * mib,
                 static_cast<double>(meter.peak_in_flight) * mib,
                 static_cast<double>(meter.peak_resident) * mib);
        meter = {};
    }
}

void TextureCacheRuntime::TranscodeAstcToBcn(
    Image& image, const StagingBufferRef& map,
    std::span<const VideoCommon::SwizzleParameters> swizzles) {
    const ImageInfo& info = image.info;
    const u32 width = info.size.width;
    const u32 height = info.size.height;
    const u32 levels = static_cast<u32>(HostMipCount(info));
    const u32 layers = static_cast<u32>(info.resources.layers);
    const bool bc3 = !IsOpaqueBc1Astc(device, info) &&
                     Settings::GetAstcRecompression() != Settings::AstcRecompression::Bc1;
    const u64 block_bytes = bc3 ? 16 : 8;
    boost::container::small_vector<VideoCommon::BufferImageCopy, 16> copies;
    u64 total = 0;
    for (u32 level = 0; level < levels; ++level) {
        const u32 level_width = (std::max)(width >> level, 1U);
        const u32 level_height = (std::max)(height >> level, 1U);
        const u32 blocks_x = Common::DivCeil(level_width, 4U);
        const u32 blocks_y = Common::DivCeil(level_height, 4U);
        const u64 size = u64{blocks_x} * blocks_y * block_bytes * layers;
        copies.push_back({
            .buffer_offset = total,
            .buffer_size = size,
            .buffer_row_length = blocks_x * 4,
            .buffer_image_height = blocks_y * 4,
            .image_subresource{
                .base_level = static_cast<s32>(level),
                .base_layer = 0,
                .num_layers = static_cast<s32>(layers),
            },
            .image_offset{0, 0, 0},
            .image_extent{level_width, level_height, 1},
        });
        total += size;
    }
    const auto copy_output = [&](StagingBufferRef& output) {
        scheduler.Record([](vk::CommandBuffer cmdbuf) {
            const VkMemoryBarrier barrier{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                   VK_PIPELINE_STAGE_TRANSFER_BIT, 0, barrier);
        });
        image.UploadMemory(output, copies);
        staging_buffer_pool.FreeDeferred(output);
    };

    constexpr u32 max_reciprocal_extent = 32768;
    const auto max_storage = device.GetMaxStorageBufferRange();
    if (astc_bc_pass && image.guest_size_bytes <= max_storage && total <= max_storage &&
        width <= max_reciprocal_extent && height <= max_reciprocal_extent &&
        layers <= device.GetMaxComputeWorkGroupCount()[2]) {
        auto output = staging_buffer_pool.Request(total, MemoryUsage::DeviceLocal, true);
        astc_bc_pass->Transcode(info, image.guest_size_bytes, map, output, total, swizzles, copies,
                               bc3);
        copy_output(output);
        NoteAstcTranscode(true, total, 0, false);
        return;
    }

    // The BC encoder declares layout(rgba8). Identical byte layout is not enough:
    // its storage image view must have the matching R8G8B8A8_UNORM format.
    constexpr VkFormat DecodeFormat = VK_FORMAT_R8G8B8A8_UNORM;
    // Decode images are made a size class larger than the texture and reused by any later
    // texture that fits, even while the GPU still works on their last decode: commands run in
    // submission order and a reused image's decode starts with a barrier after the encoder's
    // reads (initialized below). Exact shapes only matched a few textures: a zone change in
    // title 1 made ~430 decode images (1.7 GB of dedicated allocations, ~220 ms) in a second.
    const auto size_class = [](u32 size) {
        return size <= 512 ? std::bit_ceil((std::max)(size, 4U)) : Common::AlignUp(size, 512U);
    };
    const u32 decode_width = size_class(width);
    const u32 decode_height = size_class(height);
    // A decode of more than 128 MiB goes a batch of layers at a time through a smaller image:
    // title 1's terrain material arrays (1365x1365x90, 11 levels) took an ~890 MiB decode image
    // each, which stalled 80-230 ms with VRAM full and once landed in host memory. On a full card
    // the whole-array allocation failed on every use of the texture (#1035), and on an integrated
    // GPU it came out of host RAM (#1756); 128 MiB stays under the free pool's 256 MiB there too.
    constexpr u64 MaxDecodeBytes = u64{128} << 20;
    const auto decode_chain_bytes = [&](u32 mip_levels) {
        u64 bytes = 0;
        for (u32 level = 0; level < mip_levels; ++level) {
            bytes += u64{(std::max)(decode_width >> level, 1U)} *
                     (std::max)(decode_height >> level, 1U) * 4;
        }
        return bytes;
    };
    // The full mip chain lets later textures with more levels reuse the image, but only when one
    // layer of it fits the budget: batching cannot go below a layer, so an 8192x4096 single-level
    // texture would otherwise decode through ~171 MiB instead of its exact 128 MiB.
    const u32 capacity_levels =
        static_cast<u32>(std::bit_width((std::max)(decode_width, decode_height)));
    const u32 decode_levels = decode_chain_bytes(capacity_levels) <= MaxDecodeBytes
                                  ? (std::max)(levels, capacity_levels)
                                  : levels;
    const u64 decode_layer_bytes = decode_chain_bytes(decode_levels);
    u32 batch = layers;
    if (decode_layer_bytes * layers > MaxDecodeBytes && info.layer_stride != 0) {
        batch = static_cast<u32>(std::clamp<u64>(MaxDecodeBytes / decode_layer_bytes, 1, layers));
    }
    const auto fits = [&](const PendingTranscode& t, u32 batch_layers) {
        return t.width >= width && t.height >= height && t.levels >= levels &&
               t.layers >= batch_layers;
    };
    const auto smaller = [](const PendingTranscode& a, const PendingTranscode& b) {
        return u64{a.width} * a.height * a.layers < u64{b.width} * b.height * b.layers;
    };
    // The smallest image that fits: one the GPU is done with first, else one in flight.
    const auto take = [&](u32 batch_layers, PendingTranscode& out) {
        auto best_free = free_transcodes.end();
        for (auto it = free_transcodes.begin(); it != free_transcodes.end(); ++it) {
            if (fits(*it, batch_layers) && (best_free == free_transcodes.end() || smaller(*it, *best_free))) {
                best_free = it;
            }
        }
        if (best_free != free_transcodes.end()) {
            out = std::move(*best_free);
            free_transcodes.erase(best_free);
            return true;
        }
        auto best_busy = pending_transcodes.end();
        for (auto it = pending_transcodes.begin(); it != pending_transcodes.end(); ++it) {
            if (fits(*it, batch_layers) && (best_busy == pending_transcodes.end() || smaller(*it, *best_busy))) {
                best_busy = it;
            }
        }
        if (best_busy != pending_transcodes.end()) {
            out = std::move(*best_busy);
            pending_transcodes.erase(best_busy);
            return true;
        }
        return false;
    };
    const auto make_decode = [&](u32 batch_layers) {
        const VkImageCreateInfo decode_ci{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = DecodeFormat,
            .extent = {decode_width, decode_height, 1},
            .mipLevels = decode_levels,
            .arrayLayers = batch_layers,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_STORAGE_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        return memory_allocator.TryCreateImage(decode_ci, true);
    };
    const u32 planned_batch = batch;
    PendingTranscode pending;
    bool reused = take(batch, pending);
    if (!reused) {
        vk::Image decode = make_decode(batch);
        // It does not fit (#1035). An image for fewer layers comes first, then the free images'
        // memory goes back to the driver, then fewer layers a batch.
        for (u32 fewer = batch; !decode && !reused && fewer > 1;) {
            fewer = Common::DivCeil(fewer, 2U);
            if (take(fewer, pending)) {
                batch = fewer;
                reused = true;
            }
        }
        if (!decode && !reused && !free_transcodes.empty()) {
            // The GPU is done with these: their memory goes back to the driver now.
            free_transcodes.clear();
            decode = make_decode(batch);
        }
        while (!decode && !reused && batch > 1) {
            batch = Common::DivCeil(batch, 2U);
            decode = make_decode(batch);
        }
        if (!decode && !reused) {
            static u32 logged{};
            if (logged++ < 32) {
                LOG_ERROR(Render_Vulkan,
                          "No memory to decode ASTC image {:#x} ({}x{}, {} levels); uploading it "
                          "again when it is next used",
                          image.gpu_addr, width, height, levels);
            }
            image.flags |= VideoCommon::ImageFlagBits::CpuModified;
            VideoCommon::NoteSamplingChange();
            TransitionImageLayout(image);
            return;
        }
        if (batch != planned_batch) {
            static u32 batch_logged{};
            if (batch_logged++ < 32) {
                LOG_WARNING(Render_Vulkan,
                            "ASTC image {:#x} ({}x{}, {} levels, {} layers) decoded {} layers at a "
                            "time: not enough device memory for {}",
                            image.gpu_addr, width, height, levels, layers, batch, planned_batch);
            }
        }
        if (!reused) {
            pending = PendingTranscode{
                .tick = 0,
                .image = std::move(decode),
                .views = {},
                .width = decode_width,
                .height = decode_height,
                .levels = decode_levels,
                .layers = batch,
                .unused_frames = 0,
            };
            for (u32 level = 0; level < decode_levels; ++level) {
                pending.views.push_back(
                    MakeStorageView(device.GetLogical(), level, *pending.image, DecodeFormat));
            }
        }
    }

    // Deferred, and stamped once the copy below is recorded. The decode submits (wait), so a
    // buffer stamped now carried the tick before that submit while the encode and the copy ran
    // in the next one: the pool could hand it to the next transcode, or free it, once the GPU
    // was past the decode, and two textures' blocks met in one buffer.
    auto output = staging_buffer_pool.Request(total, MemoryUsage::DeviceLocal, true);

    boost::container::small_vector<u64, 16> level_offsets;
    boost::container::small_vector<u64, 16> layer_bytes;
    for (const auto& copy : copies) {
        level_offsets.push_back(copy.buffer_offset);
        layer_bytes.push_back(copy.buffer_size / layers);
    }
    // A reused image may have more levels than this texture (and still be read by an encode in
    // flight): only this texture's levels are decoded and encoded.
    TranscodeAstcBatches(*astc_decoder_pass, *bc_encoder_pass, info, image.guest_size_bytes, map,
                         swizzles, *pending.image, std::span(pending.views).first(levels), batch,
                         bc3, output.buffer, output.offset, total, level_offsets, layer_bytes,
                         reused);
    copy_output(output);
    pending.tick = scheduler.CurrentTick();
    pending_transcodes.push_back(std::move(pending));
    NoteAstcTranscode(false, total, decode_layer_bytes * layers, batch < layers);
}

VideoCommon::RecycledFill TextureCacheRuntime::DefineRecycledContents(Image& image, bool) {
    using VideoCommon::RecycledFill;
    const PixelFormat host_format = image.HostFormat();
    if (host_format == PixelFormat::Invalid ||
        VideoCore::Surface::DefaultBlockWidth(host_format) != 1 ||
        VideoCore::Surface::DefaultBlockHeight(host_format) != 1) {
        TransitionImageLayout(image);
        return RecycledFill::Left;
    }
    // One already initialized has contents of its own.
    if (image.IsInitialized()) {
        return RecycledFill::HadContents;
    }
    const VkImageSubresourceRange range{
        .aspectMask = image.AspectMask(),
        .baseMipLevel = 0,
        .levelCount = VK_REMAINING_MIP_LEVELS,
        .baseArrayLayer = 0,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };
    const auto barrier = [&](VkAccessFlags src, VkAccessFlags dst, VkImageLayout from,
                             VkImageLayout to) {
        return VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = src,
            .dstAccessMask = dst,
            .oldLayout = from,
            .newLayout = to,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image.Handle(),
            .subresourceRange = range,
        };
    };
    const bool depth_stencil =
        (range.aspectMask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0;
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record(
        [to_clear = barrier(VK_ACCESS_NONE, VK_ACCESS_TRANSFER_WRITE_BIT,
                            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL),
         to_general = barrier(VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL),
         handle = image.Handle(), range, depth_stencil](vk::CommandBuffer cmdbuf) {
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                   VK_PIPELINE_STAGE_TRANSFER_BIT, 0, to_clear);
            if (depth_stencil) {
                static constexpr VkClearDepthStencilValue zero{.depth = 0.0f, .stencil = 0};
                cmdbuf.ClearDepthStencilImage(handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                              zero, range);
            } else {
                static constexpr VkClearColorValue zero{.uint32 = {0, 0, 0, 0}};
                cmdbuf.ClearColorImage(handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, zero, range);
            }
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   vk::PIPELINE_STAGE_GRAPHICS_COMPUTE, 0, to_general);
        });
    // Only once the clear is recorded: if recording throws, the image is left unmarked, so a
    // later definition still gives it its zeros and its layout.
    void(image.ExchangeInitialization());
    return RecycledFill::Zeroed;
}

void TextureCacheRuntime::TransitionImageLayout(Image& image) {
    if (!image.ExchangeInitialization()) {
        VkImageMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_NONE,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image.Handle(),
            .subresourceRange{
                .aspectMask = image.AspectMask(),
                .baseMipLevel = 0,
                .levelCount = VK_REMAINING_MIP_LEVELS,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        };
        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Record([barrier](vk::CommandBuffer cmdbuf) {
            cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE,
                                   vk::PIPELINE_STAGE_GRAPHICS_COMPUTE, 0, barrier);
        });
    }
}

bool TextureCacheRuntime::CanClearZeroImage(const Image& image) const noexcept {
    if (image.info.type == ImageType::Buffer || image.info.num_samples != 1 ||
        image.Handle() == VK_NULL_HANDLE) {
        return false;
    }
    constexpr ImageFlagBits excluded = ImageFlagBits::Converted | ImageFlagBits::Rescaled |
                                       ImageFlagBits::SparseTiles | ImageFlagBits::SparseLayers |
                                       ImageFlagBits::CompactLayers | ImageFlagBits::Unbacked |
                                       ImageFlagBits::TrimmedLevels;
    if (True(image.flags & excluded)) {
        return false;
    }
    const PixelFormat format = image.info.format;
    if (IsPixelFormatASTC(format) || VideoCore::Surface::IsPixelFormatBCn(format) ||
        VideoCore::Surface::IsPixelFormatETC2(format) ||
        VideoCore::Surface::DefaultBlockWidth(format) != 1 ||
        VideoCore::Surface::DefaultBlockHeight(format) != 1) {
        return false;
    }
    return image.AspectMask() != 0;
}

void TextureCacheRuntime::ClearZeroImage(Image& image) {
    if (ENABLE_MSAA_RESOLVE_CONSUME) {
        InvalidateResolveShadow(image.Handle());
    }
    const bool initialized = image.ExchangeInitialization();
    const VkImage vk_image = image.Handle();
    const VkImageAspectFlags aspect_mask = image.AspectMask();
    const VkImageSubresourceRange range{
        .aspectMask = aspect_mask,
        .baseMipLevel = 0,
        .levelCount = VK_REMAINING_MIP_LEVELS,
        .baseArrayLayer = 0,
        .layerCount = VK_REMAINING_ARRAY_LAYERS,
    };
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([vk_image, aspect_mask, range, initialized](vk::CommandBuffer cmdbuf) {
        const VkImageMemoryBarrier pre_barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask =
                initialized ? VkAccessFlags(VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT)
                            : VkAccessFlags(VK_ACCESS_NONE),
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = initialized ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = vk_image,
            .subresourceRange = range,
        };
        cmdbuf.PipelineBarrier(initialized ? vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER
                                           : VkPipelineStageFlags(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT),
                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0, pre_barrier);
        if ((aspect_mask & VK_IMAGE_ASPECT_COLOR_BIT) != 0) {
            constexpr VkClearColorValue zero_color{};
            cmdbuf.ClearColorImage(vk_image, VK_IMAGE_LAYOUT_GENERAL, zero_color, range);
        } else {
            constexpr VkClearDepthStencilValue zero_ds{
                .depth = 0.0f,
                .stencil = 0,
            };
            cmdbuf.ClearDepthStencilImage(vk_image, VK_IMAGE_LAYOUT_GENERAL, zero_ds, range);
        }
        const VkImageMemoryBarrier post_barrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = vk_image,
            .subresourceRange = range,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                               vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, 0, post_barrier);
    });
}

} // namespace Vulkan
