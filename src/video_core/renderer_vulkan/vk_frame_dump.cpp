// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <ranges>
#include <string>
#include <string_view>

#include <fmt/format.h>
#include <fmt/ranges.h>

#include "common/cityhash.h"
#include "common/fs/fs_util.h"
#include "common/logging.h"
#include "common/settings.h"
#include "common/stb.h"
#include "common/zstd_compression.h"
#include "video_core/nx2_debug_control.h"
#include "video_core/renderer_vulkan/maxwell_to_vk.h"
#include "video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "video_core/renderer_vulkan/vk_frame_dump.h"
#include "video_core/renderer_vulkan/vk_frame_dump_readback.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/texture_cache/decode_bc.h"
#include "video_core/texture_cache/formatter.h"
#include "video_core/textures/astc.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace Vulkan {
namespace {

using VideoCore::Surface::PixelFormat;

constexpr size_t SIZE_CAP = size_t{2} << 30;
/// RecordingSampledTextures: a sampled capture is running.
std::atomic<bool> recording_sampled{};
constexpr size_t STAGING_BUDGET = size_t{256} << 20;

template <typename T>
T Load(const u8* pixel, int index) {
    T value;
    std::memcpy(&value, pixel + index * sizeof(T), sizeof(T));
    return value;
}

template <typename T, typename Convert>
int Channels(const u8* pixel, int count, std::array<float, 4>& out, Convert&& convert) {
    for (int channel = 0; channel < count; ++channel) {
        out[channel] = convert(Load<T>(pixel, channel));
    }
    return count;
}

/// Unsigned float with a 5-bit exponent, as in half, B10G11R11 and friends.
float PackedFloat(u32 bits, int mantissa_bits) {
    const u32 exponent = bits >> mantissa_bits;
    const u32 mantissa = bits & ((1U << mantissa_bits) - 1);
    if (exponent == 0) {
        return std::ldexp(static_cast<float>(mantissa), -14 - mantissa_bits);
    }
    if (exponent == 31) {
        return mantissa != 0 ? std::numeric_limits<float>::quiet_NaN()
                             : std::numeric_limits<float>::infinity();
    }
    return std::ldexp(static_cast<float>(mantissa | (1U << mantissa_bits)),
                      static_cast<int>(exponent) - 15 - mantissa_bits);
}

float Half(u16 bits) {
    const float magnitude = PackedFloat(bits & 0x7fff, 10);
    return (bits & 0x8000) != 0 ? -magnitude : magnitude;
}

float Unorm8(u8 value) {
    return value / 255.0f;
}

float Unorm16(u16 value) {
    return value / 65535.0f;
}

float Snorm8(s8 value) {
    return std::max(value / 127.0f, -1.0f);
}

float Identity(float value) {
    return value;
}

/// Returns the number of channels, or 0 when the format has no preview.
int DecodePixel(PixelFormat format, const u8* pixel, std::array<float, 4>& out) {
    out = {0.0f, 0.0f, 0.0f, 1.0f};
    switch (format) {
    case PixelFormat::A8B8G8R8_UNORM:
    case PixelFormat::A8B8G8R8_SRGB:
        return Channels<u8>(pixel, 4, out, Unorm8);
    case PixelFormat::B8G8R8A8_UNORM:
    case PixelFormat::B8G8R8A8_SRGB:
        out = {Unorm8(pixel[2]), Unorm8(pixel[1]), Unorm8(pixel[0]), Unorm8(pixel[3])};
        return 4;
    case PixelFormat::R8_UNORM:
        return Channels<u8>(pixel, 1, out, Unorm8);
    case PixelFormat::R8G8_UNORM:
        return Channels<u8>(pixel, 2, out, Unorm8);
    case PixelFormat::R8_SNORM:
        return Channels<s8>(pixel, 1, out, Snorm8);
    case PixelFormat::R8G8_SNORM:
        return Channels<s8>(pixel, 2, out, Snorm8);
    case PixelFormat::R16_UNORM:
        return Channels<u16>(pixel, 1, out, Unorm16);
    case PixelFormat::R16G16_UNORM:
        return Channels<u16>(pixel, 2, out, Unorm16);
    case PixelFormat::R16G16B16A16_UNORM:
        return Channels<u16>(pixel, 4, out, Unorm16);
    case PixelFormat::R16_FLOAT:
        return Channels<u16>(pixel, 1, out, Half);
    case PixelFormat::R16G16_FLOAT:
        return Channels<u16>(pixel, 2, out, Half);
    case PixelFormat::R16G16B16A16_FLOAT:
        return Channels<u16>(pixel, 4, out, Half);
    case PixelFormat::R32_FLOAT:
        return Channels<float>(pixel, 1, out, Identity);
    case PixelFormat::R32G32_FLOAT:
        return Channels<float>(pixel, 2, out, Identity);
    case PixelFormat::R32G32B32A32_FLOAT:
        return Channels<float>(pixel, 4, out, Identity);
    case PixelFormat::B10G11R11_FLOAT: {
        const u32 value = Load<u32>(pixel, 0);
        out = {PackedFloat(value & 0x7ff, 6), PackedFloat((value >> 11) & 0x7ff, 6),
               PackedFloat(value >> 22, 5), 1.0f};
        return 3;
    }
    case PixelFormat::A2B10G10R10_UNORM: {
        const u32 value = Load<u32>(pixel, 0);
        out = {(value & 0x3ff) / 1023.0f, ((value >> 10) & 0x3ff) / 1023.0f,
               ((value >> 20) & 0x3ff) / 1023.0f, (value >> 30) / 3.0f};
        return 4;
    }
    default:
        return 0;
    }
}

bool IsFloat(PixelFormat format) {
    switch (format) {
    case PixelFormat::R16_FLOAT:
    case PixelFormat::R16G16_FLOAT:
    case PixelFormat::R16G16B16A16_FLOAT:
    case PixelFormat::R32_FLOAT:
    case PixelFormat::R32G32_FLOAT:
    case PixelFormat::R32G32B32A32_FLOAT:
    case PixelFormat::B10G11R11_FLOAT:
        return true;
    default:
        return false;
    }
}

/// Float targets hold linear values, so the preview encodes them to sRGB; UNORM bytes are kept.
u8 PreviewByte(float value, bool encode) {
    if (!(value > 0.0f)) {
        return 0;
    }
    if (value >= 1.0f) {
        return 255;
    }
    if (encode) {
        value = value <= 0.0031308f ? value * 12.92f
                                    : 1.055f * std::pow(value, 1.0f / 2.4f) - 0.055f;
    }
    return static_cast<u8>(value * 255.0f + 0.5f);
}

std::string JsonNumber(double value) {
    return std::isfinite(value) ? fmt::format("{:.6g}", value) : "null";
}

template <typename T>
std::string JsonArray(std::span<T> values) {
    std::string out{"["};
    for (size_t i = 0; i < values.size(); ++i) {
        if (i != 0) {
            out += ',';
        }
        if constexpr (std::is_floating_point_v<T>) {
            out += JsonNumber(values[i]);
        } else {
            out += fmt::format("{}", values[i]);
        }
    }
    return out + "]";
}

std::string_view FilterName(VkFilter filter) {
    return filter == VK_FILTER_NEAREST ? "nearest" : filter == VK_FILTER_LINEAR ? "linear" : "other";
}

std::string_view WrapName(VkSamplerAddressMode mode) {
    switch (mode) {
    case VK_SAMPLER_ADDRESS_MODE_REPEAT:
        return "repeat";
    case VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT:
        return "mirrored_repeat";
    case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE:
        return "clamp_to_edge";
    case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER:
        return "clamp_to_border";
    case VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE:
        return "mirror_clamp_to_edge";
    default:
        return "other";
    }
}

/// The host sampler state and the raw guest TSC words it came from.
std::string SamplerJson(const Sampler* sampler) {
    if (!sampler) {
        return {};
    }
    const VkSamplerCreateInfo& ci = sampler->CreateInfo();
    std::array<u32, 8> words;
    static_assert(sizeof(words) == sizeof(Tegra::Texture::TSCEntry));
    std::memcpy(words.data(), &sampler->Descriptor(), sizeof(words));
    std::string tsc;
    for (const u32 word : words) {
        tsc += fmt::format("{}\"{:08x}\"", tsc.empty() ? "" : ",", word);
    }
    return fmt::format(
        R"(,"sampler":{{"mag":"{}","min":"{}","mip":"{}","wrap":["{}","{}","{}"],"unnormalized":{},"compare":{},"compare_op":{},"lod_bias":{},"min_lod":{},"max_lod":{},"anisotropy":{},"tsc":[{}]}})",
        FilterName(ci.magFilter), FilterName(ci.minFilter),
        ci.mipmapMode == VK_SAMPLER_MIPMAP_MODE_LINEAR ? "linear" : "nearest",
        WrapName(ci.addressModeU), WrapName(ci.addressModeV), WrapName(ci.addressModeW),
        ci.unnormalizedCoordinates != VK_FALSE, ci.compareEnable != VK_FALSE,
        static_cast<u32>(ci.compareOp), JsonNumber(ci.mipLodBias), JsonNumber(ci.minLod),
        JsonNumber(ci.maxLod), ci.anisotropyEnable != VK_FALSE ? JsonNumber(ci.maxAnisotropy) : "1",
        tsc);
}

} // Anonymous namespace

std::optional<PixelFormat> DecodedFormat(PixelFormat format) {
    const bool srgb = VideoCore::Surface::IsPixelFormatSRGB(format);
    if (VideoCore::Surface::IsPixelFormatASTC(format)) {
        return srgb ? PixelFormat::A8B8G8R8_SRGB : PixelFormat::A8B8G8R8_UNORM;
    }
    switch (format) {
    case PixelFormat::BC1_RGBA_UNORM:
    case PixelFormat::BC1_RGBA_SRGB:
    case PixelFormat::BC2_UNORM:
    case PixelFormat::BC2_SRGB:
    case PixelFormat::BC3_UNORM:
    case PixelFormat::BC3_SRGB:
    case PixelFormat::BC7_UNORM:
    case PixelFormat::BC7_SRGB:
        return srgb ? PixelFormat::A8B8G8R8_SRGB : PixelFormat::A8B8G8R8_UNORM;
    case PixelFormat::BC4_UNORM:
        return PixelFormat::R8_UNORM;
    case PixelFormat::BC4_SNORM:
        return PixelFormat::R8_SNORM;
    case PixelFormat::BC5_UNORM:
        return PixelFormat::R8G8_UNORM;
    case PixelFormat::BC5_SNORM:
        return PixelFormat::R8G8_SNORM;
    case PixelFormat::BC6H_UFLOAT:
    case PixelFormat::BC6H_SFLOAT:
        return PixelFormat::R16G16B16A16_FLOAT;
    default:
        return std::nullopt;
    }
}

std::vector<u8> DecodeBlocks(PixelFormat format, std::span<const u8> blocks, u32 width, u32 height,
                             u32 depth) {
    using namespace VideoCore::Surface;
    std::vector<u8> out(size_t{width} * height * depth * BytesPerBlock(*DecodedFormat(format)));
    if (IsPixelFormatASTC(format)) {
        Tegra::Texture::ASTC::Decompress(blocks, width, height, depth, DefaultBlockWidth(format),
                                         DefaultBlockHeight(format), out);
        return out;
    }
    // Rows of blocks are tightly packed: DecompressBCn steps a row by buffer_row_length texels.
    // Slices are decoded one by one, as it steps a slice by whole block rows of output.
    const size_t slice_blocks =
        size_t{(width + 3) / 4} * ((height + 3) / 4) * BytesPerBlock(format);
    const size_t slice_texels = out.size() / depth;
    for (u32 slice = 0; slice < depth; ++slice) {
        VideoCommon::BufferImageCopy copy{
            .buffer_offset = 0,
            .buffer_size = slice_blocks,
            .buffer_row_length = width < 4 ? width : (width + 3) & ~3U,
            .buffer_image_height = height,
            .image_subresource{},
            .image_offset{},
            .image_extent{width, height, 1},
        };
        VideoCommon::DecompressBCn(blocks.subspan(slice * slice_blocks, slice_blocks),
                                   std::span(out).subspan(slice * slice_texels, slice_texels), copy,
                                   format);
    }
    return out;
}

size_t FirstSampledLevel(std::span<const size_t> level_bytes, size_t limit) {
    size_t total = 0;
    for (size_t level = level_bytes.size(); level > 0; --level) {
        total += level_bytes[level - 1];
        if (total > limit) {
            return level;
        }
    }
    return 0;
}

std::optional<u32> ParseFrameDumpFirstPass(std::string_view value) {
    if (value.empty()) {
        return std::nullopt;
    }
    u32 pass{};
    const auto end = value.data() + value.size();
    const auto [ptr, ec] = std::from_chars(value.data(), end, pass);
    return ec == std::errc{} && ptr == end ? std::optional{pass} : std::nullopt;
}

FrameDump::FrameDump(const Device& device_, MemoryAllocator& memory_allocator_,
                     Scheduler& scheduler_)
    : device{device_}, memory_allocator{memory_allocator_}, scheduler{scheduler_},
      size_cap{SIZE_CAP} {
    if (const char* const value = std::getenv("EDEN_NX2_FRAME_DUMP_FIRST_PASS")) {
        if (const auto pass = ParseFrameDumpFirstPass(value)) {
            first_pass = *pass;
        } else {
            LOG_WARNING(Render_Vulkan, "Ignoring invalid EDEN_NX2_FRAME_DUMP_FIRST_PASS");
        }
    }
    const char* const dir = std::getenv("EDEN_NX2_FRAME_DUMP");
    if (!dir || *dir == '\0') {
        return;
    }
    const char* const sampled_value = std::getenv("EDEN_NX2_FRAME_DUMP_SAMPLED");
    directory = dir;
    start = std::chrono::steady_clock::now();
    const char* const at = std::getenv("EDEN_NX2_FRAME_DUMP_AT");
    const std::string_view value = at ? at : "60";
    // "file" captures once <dir>/capture.now exists, so a frame can be picked while playing.
    schedule.Configure(value, directory / "capture.now",
                       sampled_value && *sampled_value != '\0' && *sampled_value != '0');
    LOG_INFO(Render_Vulkan, "Frame dump armed: dir={} at={}",
             Common::FS::PathToUTF8String(directory), value);
}

FrameDump::~FrameDump() {
    StopWriter();
}

void FrameDump::StopWriter() {
    if (!writer.joinable()) {
        return;
    }
    {
        std::scoped_lock lock{queue_mutex};
        stop_writer = true;
    }
    queue_ready.notify_one();
    writer.join();
    stop_writer = false;
}

void FrameDump::Arm(VideoCore::Nx2Debug::CaptureRequest request) {
    if (!schedule.Arm(request.sampled, request.buffers, request.id, request.shaders)) {
        VideoCore::Nx2Debug::FinishCapture(request.id, {.error = "another capture is in progress"});
        return;
    }
    StopWriter();
    directory = std::move(request.directory);
    write_raw = request.raw;
    size_cap = request.size_cap != 0 ? request.size_cap : SIZE_CAP;
    preview_max = request.preview_max;
    preview_jpeg = request.preview_jpeg;
    truncated = false;
    recorded_bytes = 0;
    sampled_bytes = 0;
    written_bytes = 0;
    sequence = 0;
    images = 0;
    pass_framebuffer = nullptr;
    dispatch_sampled.clear();
    seen_buffers.clear();
    written_buffers.clear();
    shader_pipelines.clear();
    shader_programs.clear();
    pass_index = 0;
    draws = 0;
    dispatches = 0;
    if (start == std::chrono::steady_clock::time_point{}) {
        start = std::chrono::steady_clock::now();
    }
}

std::optional<FrameDump::Target> FrameDump::MakeTarget(ImageView& view, u32 slot,
                                                       std::optional<s32> level_) const {
    using namespace VideoCore::Surface;
    const Image* const image = view.BackingImage();
    if (!image) {
        return std::nullopt;
    }
    const auto& info = image->info;
    const PixelFormat host_format = image->HostFormat();
    if (info.type == VideoCommon::ImageType::Buffer || host_format == PixelFormat::Invalid) {
        return std::nullopt;
    }
    const SurfaceType type = GetFormatType(info.format);
    const bool blocks = DefaultBlockWidth(host_format) != 1 || DefaultBlockHeight(host_format) != 1;
    if ((type != SurfaceType::ColorTexture && type != SurfaceType::Depth &&
         type != SurfaceType::DepthStencil) ||
        (blocks && !DecodedFormat(host_format))) {
        return std::nullopt;
    }
    DepthEncoding depth_encoding = DepthEncoding::None;
    if (type != SurfaceType::ColorTexture) {
        // The depth aspect copies in the host format's layout, which may differ from the guest's.
        switch (MaxwellToVK::SurfaceFormat(device, FormatType::Optimal, false, info.format).format) {
        case VK_FORMAT_D16_UNORM:
        case VK_FORMAT_D16_UNORM_S8_UINT:
            depth_encoding = DepthEncoding::Unorm16;
            break;
        case VK_FORMAT_X8_D24_UNORM_PACK32:
        case VK_FORMAT_D24_UNORM_S8_UINT:
            depth_encoding = DepthEncoding::Unorm24;
            break;
        case VK_FORMAT_D32_SFLOAT:
        case VK_FORMAT_D32_SFLOAT_S8_UINT:
            depth_encoding = DepthEncoding::Float32;
            break;
        default:
            return std::nullopt;
        }
    }
    const bool rescaled = image->IsRescaled();
    const auto& resolution = Settings::values.resolution_info;
    const u32 width = rescaled ? resolution.ScaleUp(info.size.width) : info.size.width;
    const u32 height = rescaled ? resolution.ScaleUp(info.size.height) : info.size.height;
    const s32 level = level_.value_or(view.range.base.level);
    return Target{
        .slot = slot,
        .image = image->Handle(),
        .format = host_format != info.format ? host_format
                  : BytesPerBlock(view.format) == BytesPerBlock(info.format) ? view.format
                                                                             : info.format,
        .width = std::max(1U, width >> level),
        .height = std::max(1U, height >> level),
        .depth = info.type == VideoCommon::ImageType::e3D ? std::max(1U, info.size.depth >> level)
                                                          : 1U,
        .level = level,
        .host_level = level - static_cast<s32>(image->host_level_offset),
        .layer = info.type == VideoCommon::ImageType::e3D ? 0 : view.range.base.layer,
        .gpu_addr = image->gpu_addr,
        .rescaled = rescaled,
        .msaa = info.num_samples > 1,
        .depth_encoding = depth_encoding,
    };
}

u32 FrameDump::TexelBytes(const Target& target) {
    switch (target.depth_encoding) {
    case DepthEncoding::None:
        return VideoCore::Surface::BytesPerBlock(target.format);
    case DepthEncoding::Unorm16:
        return 2;
    default:
        return 4;
    }
}

size_t FrameDump::ReadbackBytes(const Target& target) {
    using namespace VideoCore::Surface;
    const u32 block_width = DefaultBlockWidth(target.format);
    const u32 block_height = DefaultBlockHeight(target.format);
    return size_t{(target.width + block_width - 1) / block_width} *
           ((target.height + block_height - 1) / block_height) * target.depth *
           TexelBytes(target);
}

int FrameDump::Decode(const Target& target, const u8* pixel, std::array<float, 4>& out) {
    switch (target.depth_encoding) {
    case DepthEncoding::None:
        return DecodePixel(target.format, pixel, out);
    case DepthEncoding::Unorm16:
        out = {Unorm16(Load<u16>(pixel, 0)), 0.0f, 0.0f, 1.0f};
        return 1;
    case DepthEncoding::Unorm24:
        out = {static_cast<float>(Load<u32>(pixel, 0) & 0xffffff) / 16777215.0f, 0.0f, 0.0f, 1.0f};
        return 1;
    case DepthEncoding::Float32:
        out = {Load<float>(pixel, 0), 0.0f, 0.0f, 1.0f};
        return 1;
    }
    return 0;
}

bool FrameDump::BeginPass(const void* framebuffer, std::span<ImageView* const> colors) {
    if (framebuffer == pass_framebuffer) {
        return false;
    }
    const bool recorded = EndPass();
    pass_framebuffer = framebuffer;
    pass_targets.clear();
    for (u32 slot = 0; slot < colors.size(); ++slot) {
        if (!colors[slot]) {
            continue;
        }
        if (const auto target = MakeTarget(*colors[slot], slot)) {
            pass_targets.push_back(*target);
        }
    }
    pass_hashes.clear();
    pass_sampled.clear();
    pass_first_draw = draws;
    return recorded;
}

namespace {
std::optional<std::pair<GPUVAddr, u32>> SampledKey(const FrameDump::Sampled& texture) {
    const Image* const image = texture.view ? texture.view->BackingImage() : nullptr;
    if (!image) {
        return std::nullopt;
    }
    return std::pair{image->gpu_addr, (static_cast<u32>(texture.view->format) << 16) |
                                          (static_cast<u32>(texture.view->range.base.level) << 8) |
                                          static_cast<u32>(texture.view->range.base.layer)};
}
} // Anonymous namespace

bool FrameDump::RecordSampled(const Sampled& texture, u32 index, std::string name,
                              std::string tags) {
    tags += SamplerJson(texture.sampler);
    const Image& image = *texture.view->BackingImage();
    if (texture.tic_raw) {
        const auto& raw = *texture.tic_raw;
        tags += fmt::format(
            R"(,"tic_raw":["{:016x}","{:016x}","{:016x}","{:016x}"],"guest_format":"{}","native_tiling":{})",
            raw[0], raw[1], raw[2], raw[3], image.info.format, image.info.native_tiling);
    }
    const auto skip = [&](std::string_view reason) {
        const auto& info = image.info;
        Enqueue({.tags = fmt::format(
                     R"({{"name":"{}",{},"format":"{}","width":{},"height":{},"depth":{},"type":{},"gpu_addr":"{:#x}","skipped":"{}"}})",
                     name, tags, info.format, info.size.width, info.size.height, info.size.depth,
                     static_cast<u32>(info.type), image.gpu_addr, reason)});
        return false;
    };
    const ImageView& view = *texture.view;
    const s32 end = std::min(view.range.base.level + view.range.extent.levels,
                             static_cast<s32>(image.HostMipLevels() + image.host_level_offset));
    std::vector<Target> levels;
    std::vector<size_t> level_bytes;
    for (s32 level = std::max(view.range.base.level, static_cast<s32>(image.host_level_offset));
         level < end; ++level) {
        const auto target = MakeTarget(*texture.view, index, level);
        if (!target) {
            return skip("format");
        }
        levels.push_back(*target);
        level_bytes.push_back(ReadbackBytes(*target));
    }
    if (levels.empty()) {
        return skip("format");
    }
    // Sampled textures get at most half the cap, and none more than a sixteenth of it, so the
    // pass targets after them still fit. Mario Kart World's first compute dispatches sample four
    // terrain textures of 896 MiB together, which filled a bug bundle's 1 GiB before any view was
    // drawn. A mip chain that does not fit loses its finest levels first.
    const size_t limit =
        std::min(size_cap / 16, size_cap / 2 - std::min(sampled_bytes, size_cap / 2));
    const size_t first = FirstSampledLevel(level_bytes, limit);
    if (first == levels.size()) {
        return skip("size");
    }
    if (first != 0) {
        tags += fmt::format(R"(,"levels_skipped_for_size":{})", first);
    }
    bool recorded = false;
    for (size_t i = first; i < levels.size(); ++i) {
        if (!Record(levels[i], fmt::format("{}_l{}", name, levels[i].level), tags)) {
            break;
        }
        sampled_bytes += level_bytes[i];
        recorded = true;
    }
    return recorded;
}

bool FrameDump::NoteSampled(std::span<const Sampled> textures) {
    bool recorded = false;
    for (const Sampled& texture : textures) {
        const auto key = SampledKey(texture);
        if (!key || std::ranges::find(pass_sampled, *key) != pass_sampled.end()) {
            continue;
        }
        const u32 index = static_cast<u32>(pass_sampled.size());
        pass_sampled.push_back(*key);
        recorded |= RecordSampled(
            texture, index,
            fmt::format("{:04}_pass{:03}_tex{:02}_s{}_tic{}", sequence++, pass_index, index,
                        texture.stage, texture.tic),
            fmt::format(R"("kind":"sampled","pass":{},"draw":{},"stage":{},"tic":{},"index":{})",
                        pass_index, draws - 1, texture.stage, texture.tic, index));
    }
    return recorded;
}

void FrameDump::NoteDispatchSampled(u64 shader_hash, std::span<const Sampled> textures) {
    for (u32 index = 0; index < textures.size(); ++index) {
        const Sampled& texture = textures[index];
        const auto key = SampledKey(texture);
        if (!key) {
            continue;
        }
        const std::tuple<u64, GPUVAddr, u32> seen{shader_hash, key->first, key->second};
        if (std::ranges::find(dispatch_sampled, seen) != dispatch_sampled.end()) {
            continue;
        }
        dispatch_sampled.push_back(seen);
        RecordSampled(
            texture, index,
            fmt::format("{:04}_dispatch{:04}_{:016x}_tex{:02}_tic{}", sequence++, dispatches,
                        shader_hash, index, texture.tic),
            fmt::format(
                R"("kind":"sampled","dispatch":{},"after_draws":{},"stage":{},"tic":{},"index":{},"shaders":["{:016x}"])",
                dispatches, draws, texture.stage, texture.tic, index, shader_hash));
    }
}

bool FrameDump::NoteBuffers(bool compute, std::span<const u64> shader_hashes,
                            std::span<BoundBuffer> buffers) {
    bool recorded = false;
    for (BoundBuffer& buffer : buffers) {
        const size_t program = compute ? 0 : buffer.stage + 1;
        const u64 shader = program < shader_hashes.size() ? shader_hashes[program] : 0;
        const std::tuple<u64, bool, u32, u64, u32> key{shader, buffer.storage, buffer.index,
                                                       buffer.device_addr, buffer.size};
        if (std::ranges::find(seen_buffers, key) != seen_buffers.end()) {
            continue;
        }
        seen_buffers.push_back(key);
        const std::string owner =
            compute ? fmt::format(R"("dispatch":{},"after_draws":{})", dispatches, draws)
                    : fmt::format(R"("pass":{},"draw":{})", pass_index, draws - 1);
        const bool from_host = buffer.guest.empty();
        std::string tags = fmt::format(
            R"("kind":"buffer",{},"stage":{},"shader":"{:016x}","type":"{}","index":{},"written":{},"gpu_addr":"{:#x}","device_addr":"{:#x}","bound_size":{},"size":{},"gpu_modified":{},"source":"{}")",
            owner, buffer.stage, shader, buffer.storage ? "storage" : "uniform", buffer.index,
            buffer.written, buffer.gpu_addr, buffer.device_addr, buffer.bound_size, buffer.size,
            buffer.gpu_modified, from_host ? "host" : "guest");
        if (!from_host) {
            Enqueue({.tags = std::move(tags), .data = std::move(buffer.guest), .raw = true});
            continue;
        }
        recorded |= RecordBuffer(buffer.host, buffer.host_offset, buffer.size, std::move(tags));
    }
    return recorded;
}

void FrameDump::NoteLaunch(u64 shader_hash, const std::array<u32, 3>& grid,
                           const std::array<u32, 3>& block, std::optional<GPUVAddr> indirect,
                           std::optional<std::array<u32, 3>> indirect_grid) {
    std::string tags = fmt::format(
        R"({{"kind":"launch","dispatch":{},"after_draws":{},"shaders":["{:016x}"],"grid":[{},{},{}],"block":[{},{},{}])",
        dispatches, draws, shader_hash, grid[0], grid[1], grid[2], block[0], block[1], block[2]);
    if (indirect) {
        tags += fmt::format(R"(,"indirect":"{:#x}")", *indirect);
    }
    if (indirect_grid) {
        tags += fmt::format(R"(,"indirect_grid_guest":[{},{},{}])", (*indirect_grid)[0],
                            (*indirect_grid)[1], (*indirect_grid)[2]);
    }
    Enqueue({.tags = tags + "}"});
}

void FrameDump::NoteDraw(std::span<const u64> shader_hashes) {
    ++draws;
    for (const u64 hash : shader_hashes) {
        if (hash != 0 && pass_hashes.size() < 32 &&
            std::ranges::find(pass_hashes, hash) == pass_hashes.end()) {
            pass_hashes.push_back(hash);
        }
    }
}

bool FrameDump::EndPass() {
    if (!pass_framebuffer) {
        return false;
    }
    pass_framebuffer = nullptr;
    if (!IncludesGraphicsPass()) {
        ++pass_index;
        return false;
    }
    std::string shaders;
    for (const u64 hash : pass_hashes) {
        shaders += fmt::format("{}\"{:016x}\"", shaders.empty() ? "" : ",", hash);
    }
    bool recorded = false;
    for (const Target& target : pass_targets) {
        recorded |= Record(
            target,
            fmt::format("{:04}_pass{:03}_d{}-{}_rt{}", sequence++, pass_index, pass_first_draw,
                        draws, target.slot),
            fmt::format(R"("kind":"pass","pass":{},"first_draw":{},"draw_count":{},"slot":{},"shaders":[{}])",
                        pass_index, pass_first_draw, draws - pass_first_draw, target.slot,
                        shaders));
    }
    ++pass_index;
    return recorded;
}

void FrameDump::CaptureDispatch(u64 shader_hash, std::span<ImageView* const> written) {
    const u32 dispatch = dispatches++;
    if (Focused()) {
        return;
    }
    for (u32 slot = 0; slot < written.size(); ++slot) {
        const auto target = written[slot] ? MakeTarget(*written[slot], slot) : std::nullopt;
        if (!target) {
            continue;
        }
        Record(*target,
               fmt::format("{:04}_dispatch{:04}_{:016x}_img{}", sequence++, dispatch, shader_hash,
                           slot),
               fmt::format(R"("kind":"dispatch","dispatch":{},"after_draws":{},"slot":{},"shaders":["{:016x}"])",
                           dispatch, draws, slot, shader_hash));
    }
}

void FrameDump::CapturePresent(ImageView& view) {
    if (const auto target = MakeTarget(view, 0)) {
        Record(*target, fmt::format("{:04}_present", sequence++),
               fmt::format(R"("kind":"present","after_draws":{})", draws));
    }
}

bool FrameDump::Record(const Target& target, std::string name, std::string tags) {
    name += target.depth > 1 ? fmt::format("_{}_{}x{}x{}_{:x}", target.format, target.width,
                                           target.height, target.depth, target.gpu_addr)
                             : fmt::format("_{}_{}x{}_{:x}", target.format, target.width,
                                           target.height, target.gpu_addr);
    if (target.msaa) {
        Enqueue({.tags = fmt::format(R"({{"name":"{}",{},"skipped":"msaa"}})", name, tags)});
        return false;
    }
    const size_t size = ReadbackBytes(target);
    if (recorded_bytes + size > size_cap) {
        truncated = true;
        return false;
    }
    vk::Buffer buffer = memory_allocator.CreateBuffer(
        VkBufferCreateInfo{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = size,
            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        },
        MemoryUsage::Download);
    const VkBufferImageCopy copy{
        .bufferOffset = 0,
        .bufferRowLength = 0,
        .bufferImageHeight = 0,
        .imageSubresource{
            .aspectMask = target.depth_encoding == DepthEncoding::None
                              ? VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT}
                              : VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT},
            .mipLevel = static_cast<u32>(target.host_level),
            .baseArrayLayer = static_cast<u32>(target.layer),
            .layerCount = 1,
        },
        .imageOffset{0, 0, 0},
        .imageExtent{target.width, target.height, target.depth},
    };
    auto copy_image = [image = target.image, destination = *buffer, copy](vk::CommandBuffer cmdbuf) {
        const VkMemoryBarrier before{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, before);
        cmdbuf.CopyImageToBuffer(image, VK_IMAGE_LAYOUT_GENERAL, destination, copy);
        const VkMemoryBarrier after{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_READ_BIT |
                             VK_ACCESS_MEMORY_WRITE_BIT,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0,
                               after);
    };
    return RecordFrameDumpReadback(
        readbacks, Readback{std::move(buffer), target, std::move(name), std::move(tags)}, [&] {
            scheduler.RequestOutsideRenderPassOperationContext();
            scheduler.Record(std::move(copy_image));
            pending_bytes += size;
            recorded_bytes += size;
        });
}

bool FrameDump::RecordBuffer(VkBuffer source, u32 offset, u32 size, std::string tags) {
    if (recorded_bytes + size > size_cap) {
        truncated = true;
        return false;
    }
    vk::Buffer buffer = memory_allocator.CreateBuffer(
        VkBufferCreateInfo{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = size,
            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        },
        MemoryUsage::Download);
    const VkBufferCopy copy{.srcOffset = offset, .dstOffset = 0, .size = size};
    auto copy_buffer = [source, destination = *buffer, copy](vk::CommandBuffer cmdbuf) {
        const VkMemoryBarrier before{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, before);
        cmdbuf.CopyBuffer(source, destination, copy);
        const VkMemoryBarrier after{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_READ_BIT |
                             VK_ACCESS_MEMORY_WRITE_BIT,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0,
                               after);
    };
    return RecordFrameDumpReadback(
        readbacks,
        Readback{.buffer = std::move(buffer),
                 .target = {},
                 .name = {},
                 .tags = std::move(tags),
                 .raw = true,
                 .bytes = size},
        [&] {
            scheduler.RequestOutsideRenderPassOperationContext();
            scheduler.Record(std::move(copy_buffer));
            pending_bytes += size;
            recorded_bytes += size;
        });
}

void FrameDump::DrainIfFull() {
    if (pending_bytes >= STAGING_BUDGET) {
        Drain();
    }
}

void FrameDump::Drain() {
    if (readbacks.empty()) {
        return;
    }
    scheduler.Finish();
    for (Readback& readback : readbacks) {
        readback.buffer.Invalidate();
        const Target& target = readback.target;
        const auto mapped =
            readback.buffer.Mapped().first(readback.raw ? readback.bytes : ReadbackBytes(target));
        Enqueue({.target = target,
                 .name = std::move(readback.name),
                 .tags = std::move(readback.tags),
                 .data = {mapped.begin(), mapped.end()},
                 .raw = readback.raw});
    }
    readbacks.clear();
    pending_bytes = 0;
}

void FrameDump::Enqueue(Job job) {
    {
        std::scoped_lock lock{queue_mutex};
        queue.push_back(std::move(job));
    }
    queue_ready.notify_one();
}

void FrameDump::WriterLoop() {
    for (;;) {
        Job job;
        {
            std::unique_lock lock{queue_mutex};
            queue_ready.wait(lock, [this] { return !queue.empty() || stop_writer; });
            if (queue.empty()) {
                return;
            }
            job = std::move(queue.front());
            queue.pop_front();
        }
        if (job.summary) {
            manifest << fmt::format(
                            R"({{"kind":"summary","images":{},{},"bytes":{},"truncated":{}}})",
                            images, job.tags, written_bytes, job.truncated)
                     << '\n';
            manifest.close();
            shader_manifest.close();
            LOG_INFO(Render_Vulkan, "Frame dump done: {} images, {}, {} MiB in {}{}", images,
                     job.tags, written_bytes >> 20, Common::FS::PathToUTF8String(directory),
                     job.truncated ? fmt::format(" (stopped at the {} MiB cap)", size_cap >> 20)
                                   : "");
            if (const u64 id = schedule.CaptureId(); id != 0) {
                VideoCore::Nx2Debug::FinishCapture(id, {});
            }
            continue;
        }
        if (!job.file.empty()) {
            if (!job.zstd) {
                WriteFile("shaders/" + job.file, job.data);
            } else {
                WriteFile("shaders/" + job.file, Common::Compression::DecompressDataZSTD(job.data));
            }
            continue;
        }
        if (job.shader_line) {
            shader_manifest << job.tags << '\n';
            continue;
        }
        if (job.raw) {
            WriteBuffer(job);
        } else if (job.name.empty()) {
            manifest << job.tags << '\n';
        } else {
            Write(job);
        }
        manifest.flush();
    }
}

void FrameDump::Write(const Job& job) {
    std::string raw{"null"};
    if (write_raw) {
        WriteFile(job.name + ".raw.zst",
                  Common::Compression::CompressDataZSTDDefault(job.data.data(), job.data.size()));
        raw = fmt::format("\"{}.raw.zst\"", job.name);
    }
    ++images;
    Target target = job.target;
    std::span<const u8> data = job.data;
    std::vector<u8> decoded;
    std::string decoded_tag;
    if (const auto format = DecodedFormat(target.format)) {
        decoded = DecodeBlocks(target.format, data, target.width, target.height, target.depth);
        decoded_tag = fmt::format(R"(,"decoded":"{}")", *format);
        target.format = *format;
        data = decoded;
    }
    const u32 bytes_per_pixel = TexelBytes(target);
    const size_t pixels = size_t{target.width} * target.height * target.depth;

    std::array<float, 4> pixel;
    const int channels = Decode(target, data.data(), pixel);
    std::string stats;
    std::string png{"null"};
    if (channels != 0) {
        constexpr double inf = std::numeric_limits<double>::infinity();
        std::array<double, 4> lo{inf, inf, inf, inf};
        std::array<double, 4> hi{-inf, -inf, -inf, -inf};
        std::array<double, 4> sum{};
        std::array<u64, 4> nans{};
        std::array<u64, 4> infs{};
        const bool encode = target.depth_encoding == DepthEncoding::None && IsFloat(target.format);
        std::vector<u8> rgb(pixels * 3);
        for (size_t index = 0; index < pixels; ++index) {
            Decode(target, data.data() + index * bytes_per_pixel, pixel);
            bool finite = true;
            for (int c = 0; c < channels; ++c) {
                const double value = pixel[c];
                if (std::isnan(value)) {
                    ++nans[c];
                    finite = false;
                } else if (std::isinf(value)) {
                    ++infs[c];
                    finite = false;
                } else {
                    lo[c] = std::min(lo[c], value);
                    hi[c] = std::max(hi[c], value);
                    sum[c] += value;
                }
            }
            u8* const out = &rgb[index * 3];
            if (!finite) {
                out[0] = 255;
                out[1] = 0;
                out[2] = 255;
                continue;
            }
            for (int c = 0; c < 3; ++c) {
                out[c] = PreviewByte(pixel[channels == 1 ? 0 : c], encode);
            }
        }
        std::array<double, 4> mean{};
        for (int c = 0; c < channels; ++c) {
            const u64 finite_count = pixels - nans[c] - infs[c];
            mean[c] = finite_count != 0 ? sum[c] / static_cast<double>(finite_count) : inf;
        }
        const auto first = [channels](const auto& values) {
            return std::span(values.data(), static_cast<size_t>(channels));
        };
        stats = fmt::format(R"(,"min":{},"max":{},"mean":{},"nan":{},"inf":{})",
                            JsonArray(first(lo)), JsonArray(first(hi)), JsonArray(first(mean)),
                            JsonArray(first(nans)), JsonArray(first(infs)));
        int width = static_cast<int>(target.width);
        int height = static_cast<int>(target.height * target.depth);
        if (preview_max != 0 && static_cast<u32>((std::max)(width, height)) > preview_max) {
            const double scale = static_cast<double>(preview_max) / (std::max)(width, height);
            const int scaled_width = (std::max)(1, static_cast<int>(width * scale));
            const int scaled_height = (std::max)(1, static_cast<int>(height * scale));
            std::vector<u8> scaled(size_t(scaled_width) * scaled_height * 3);
            stbir_resize_uint8(rgb.data(), width, height, 0, scaled.data(), scaled_width,
                               scaled_height, 0, 3);
            rgb = std::move(scaled);
            width = scaled_width;
            height = scaled_height;
        }
        const auto append = [](void* context, void* bytes, int size) {
            auto* const out = static_cast<std::vector<u8>*>(context);
            const auto* const begin = static_cast<const u8*>(bytes);
            out->insert(out->end(), begin, begin + size);
        };
        std::vector<u8> encoded;
        const int ok = preview_jpeg
                           ? stbi_write_jpg_to_func(append, &encoded, width, height, 3, rgb.data(), 85)
                           : stbi_write_png_to_func(append, &encoded, width, height, 3, rgb.data(),
                                                    width * 3);
        if (ok != 0) {
            const std::string file = job.name + (preview_jpeg ? ".jpg" : ".png");
            WriteFile(file, encoded);
            png = preview_jpeg ? fmt::format(R"(null,"preview":"{}")", file)
                               : fmt::format("\"{}\"", file);
        }
    }
    manifest << fmt::format(
                    R"({{"name":"{}",{},"format":"{}"{},"width":{},"height":{},"depth":{},"level":{},"layer":{},"gpu_addr":"{:#x}","rescaled":{},"depth_encoding":{},"raw":{},"png":{}{}}})",
                    job.name, job.tags, job.target.format, decoded_tag, target.width,
                    target.height, target.depth, target.level, target.layer, target.gpu_addr,
                    target.rescaled, static_cast<u32>(target.depth_encoding), raw, png, stats)
             << '\n';
}

void FrameDump::WriteBuffer(const Job& job) {
    const u64 hash = Common::CityHash64(reinterpret_cast<const char*>(job.data.data()),
                                        job.data.size());
    const std::string name = fmt::format("buffer_{:016x}.bin.zst", hash);
    if (std::ranges::find(written_buffers, hash) == written_buffers.end()) {
        written_buffers.push_back(hash);
        WriteFile(name, Common::Compression::CompressDataZSTDDefault(job.data.data(),
                                                                     job.data.size()));
    }
    manifest << fmt::format(R"({{{},"hash":"{:016x}","raw":"{}"}})", job.tags, hash, name) << '\n';
}

bool FrameDump::WantsShaders(const void* pipeline) const {
    return schedule.Capturing() && schedule.Shaders() &&
           std::ranges::find(shader_pipelines, pipeline) == shader_pipelines.end();
}

std::string FrameDump::NoteProgram(const VideoCommon::CapturedProgram& program) {
    const bool compute = program.slot == 6;
    const std::string name =
        program.native_key != 0
            ? fmt::format("{:016x}-{}-{:x}", program.native_key, compute ? "cs" : "gfx",
                          program.address)
            : fmt::format("{:016x}-maxwell-{:x}", program.unique_hash, program.address);
    if (std::ranges::find(shader_programs, name) == shader_programs.end()) {
        shader_programs.push_back(name);
        Enqueue({.data = program.code, .file = fmt::format("native/{}.bin", name)});
        if (!program.header.empty()) {
            Enqueue({.data = program.header, .file = fmt::format("native/{}.header.bin", name)});
        }
    }
    return fmt::format(
        R"({{"slot":{},"hash":"{:016x}","native_key":"{:016x}","address":"{:#x}","code":"native/{}.bin","header":{}}})",
        program.slot, program.unique_hash, program.native_key, program.address, name,
        program.header.empty() ? "null" : fmt::format("\"native/{}.header.bin\"", name));
}

void FrameDump::NoteGraphicsShaders(const GraphicsPipeline& pipeline,
                                    std::span<const VideoCommon::CapturedProgram> programs) {
    shader_pipelines.push_back(&pipeline);
    const auto& key = pipeline.Key();
    const u64 hash = key.Hash();
    const std::string key_file = fmt::format("pipelines/{:016x}.key.bin", hash);
    const auto* const key_bytes = reinterpret_cast<const u8*>(&key);
    Enqueue({.data = {key_bytes, key_bytes + key.Size()}, .file = key_file});
    std::string program_entries;
    for (const auto& program : programs) {
        program_entries += (program_entries.empty() ? "" : ",") + NoteProgram(program);
    }
    std::string spirv_entries;
    const bool built = pipeline.IsBuilt();
    if (built) {
        const auto& kept = pipeline.KeptSpirv();
        for (size_t stage = 0; stage < kept.size(); ++stage) {
            if (kept[stage].empty()) {
                continue;
            }
            const std::string file = fmt::format("spirv/{:016x}-{}.spv", hash, stage);
            Enqueue({.data = kept[stage], .file = file, .zstd = true});
            spirv_entries += fmt::format(R"({}{{"stage":{},"file":"{}"}})",
                                         spirv_entries.empty() ? "" : ",", stage, file);
        }
    }
    Enqueue({.tags = fmt::format(
                 R"({{"kind":"graphics","pipeline":"{:016x}","key":"{}","key_bytes":{},"built":{},"hashes":[{}],"programs":[{}],"spirv":[{}]}})",
                 hash, key_file, key.Size(), built,
                 fmt::join(pipeline.ShaderHashes() | std::views::transform([](u64 value) {
                               return fmt::format("\"{:016x}\"", value);
                           }),
                           ","),
                 program_entries, spirv_entries),
             .shader_line = true});
}

void FrameDump::NoteComputeShaders(const ComputePipeline& pipeline,
                                   const std::optional<VideoCommon::CapturedProgram>& program,
                                   std::span<const u8> qmd) {
    shader_pipelines.push_back(&pipeline);
    const u64 hash = pipeline.ShaderHash();
    const std::string qmd_file = fmt::format("pipelines/{:016x}.qmd.bin", hash);
    Enqueue({.data = {qmd.begin(), qmd.end()}, .file = qmd_file});
    std::string spirv{"null"};
    const bool built = pipeline.IsBuilt();
    if (built && !pipeline.KeptSpirv().empty()) {
        const std::string file = fmt::format("spirv/{:016x}-cs.spv", hash);
        Enqueue({.data = pipeline.KeptSpirv(), .file = file, .zstd = true});
        spirv = fmt::format("\"{}\"", file);
    }
    Enqueue({.tags = fmt::format(
                 R"({{"kind":"compute","shader":"{:016x}","qmd":"{}","built":{},"program":{},"spirv":{}}})",
                 hash, qmd_file, built, program ? NoteProgram(*program) : std::string{"null"}, spirv),
             .shader_line = true});
}

void FrameDump::WriteFile(const std::string& name, std::span<const u8> data) {
    std::ofstream file{directory / name, std::ios::binary};
    file.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    written_bytes += data.size();
}

void FrameDump::TickFrame() {
    const double elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    switch (schedule.Tick(elapsed)) {
    case FrameDumpSchedule::Step::None:
        return;
    case FrameDumpSchedule::Step::Finish:
        EndPass();
        Drain();
        Enqueue({.tags = fmt::format(R"("passes":{},"draws":{},"dispatches":{}{})", pass_index,
                                     draws, dispatches,
                                     schedule.Shaders()
                                         ? fmt::format(R"(,"pipelines":{},"programs":{})",
                                                       shader_pipelines.size(),
                                                       shader_programs.size())
                                         : std::string{}),
                 .summary = true,
                 .truncated = truncated});
        return;
    case FrameDumpSchedule::Step::Start:
        break;
    }
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    manifest.open(directory / "manifest.jsonl", std::ios::trunc);
    if (!manifest) {
        LOG_ERROR(Render_Vulkan, "Frame dump: cannot write {}",
                  Common::FS::PathToUTF8String(directory));
        if (const u64 id = schedule.CaptureId(); id != 0) {
            VideoCore::Nx2Debug::FinishCapture(
                id, {.error = fmt::format("cannot write {}", directory.generic_string())});
        }
        schedule.Abort();
        return;
    }
    if (schedule.Shaders()) {
        for (const char* const folder : {"native", "spirv", "pipelines"}) {
            std::filesystem::create_directories(directory / "shaders" / folder, error);
        }
        shader_manifest.open(directory / "shaders" / "shaders.jsonl", std::ios::trunc);
    }
    const u64 frame = schedule.Frame();
    manifest << fmt::format(R"({{"kind":"frame","frame":{},"seconds":{:.3f}{}}})", frame,
                            elapsed, Focused() ? fmt::format(",\"first_graphics_pass\":{}", first_pass)
                                               : std::string{})
             << '\n';
    writer = std::thread{[this] { WriterLoop(); }};
    LOG_INFO(Render_Vulkan, "Frame dump: capturing frame {} ({:.1f} s after boot){} into {}", frame,
             elapsed, schedule.Sampled() ? (schedule.Buffers() ? " with sampled textures and buffers" : " with sampled textures") : (schedule.Buffers() ? " with buffers" : ""), Common::FS::PathToUTF8String(directory));
}

void FrameDumpSchedule::Configure(std::string_view at, std::filesystem::path trigger_file_,
                                  bool sampled_) {
    enabled = true;
    sampled = sampled_;
    buffers = sampled_;
    if (at == "file") {
        trigger_file = std::move(trigger_file_);
    } else if (at.ends_with('f')) {
        trigger_frame = std::strtoull(std::string{at}.c_str(), nullptr, 10);
    } else {
        trigger_seconds = std::strtod(std::string{at}.c_str(), nullptr);
    }
}

bool FrameDumpSchedule::Arm(bool sampled_, bool buffers_, u64 id, bool shaders_) {
    if (capturing) {
        return false;
    }
    enabled = true;
    done = false;
    sampled = sampled_;
    buffers = buffers_;
    shaders = shaders_;
    trigger_frame = 0;
    capture_id = id;
    return true;
}

FrameDumpSchedule::Step FrameDumpSchedule::Tick(double elapsed_seconds) {
    if (!enabled || done) {
        return Step::None;
    }
    ++frame;
    if (capturing) {
        SetCapturing(false);
        done = true;
        return Step::Finish;
    }
    std::error_code error;
    if (frame < trigger_frame && elapsed_seconds < trigger_seconds &&
        (trigger_file.empty() || frame % 30 != 0 ||
         !std::filesystem::exists(trigger_file, error))) {
        return Step::None;
    }
    SetCapturing(true);
    return Step::Start;
}

void FrameDumpSchedule::Abort() {
    SetCapturing(false);
    done = true;
}

void FrameDumpSchedule::SetCapturing(bool value) {
    capturing = value;
    recording_sampled.store(value && sampled, std::memory_order_relaxed);
}

bool RecordingSampledTextures() noexcept {
    return recording_sampled.load(std::memory_order_relaxed);
}

} // namespace Vulkan
