// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <span>

#include "common/settings.h"
#include "video_core/ocarina_upscale.h"
#include "video_core/texture_cache/texture_cache_base.h"

#include "shader_recompiler/shader_info.h"
#include "video_core/renderer_vulkan/vk_compute_pass.h"
#include "video_core/renderer_vulkan/vk_dlss_network_probe.h"
#include "video_core/renderer_vulkan/vk_fsr3_upscaler.h"
#include "video_core/renderer_vulkan/vk_fsr4_upscaler.h"
#ifdef EGLANTINE_STREAMLINE
#include "video_core/renderer_vulkan/vk_streamline_dlss.h"
#endif
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/texture_cache/depth_image_reuse.h"
#include "video_core/texture_cache/image_view_base.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Settings {
struct ResolutionScalingInfo;
}

namespace Vulkan {

using Common::SlotVector;
using VideoCommon::ImageId;
using VideoCommon::NUM_RT;
using VideoCommon::Region2D;
using VideoCore::Surface::PixelFormat;

class BlitImageHelper;
class DescriptorPool;
class Device;
class Image;
class ImageView;
class Framebuffer;
class RenderPassCache;
class StagingBufferPool;
class Scheduler;

struct ByteAddressedShadow {
    VkImage original{};
    VkImage packed{};
    VkImageView view{};
    VkBuffer bridge{};
    VkExtent2D extent{};
};

struct ByteAddressedRange {
    DAddr address{};
    u64 size{};

    [[nodiscard]] bool Overlaps(const ByteAddressedRange& other) const noexcept {
        return size != 0 && other.size != 0 &&
               (address < other.address ? other.address - address < size
                                        : address - other.address < other.size);
    }
};

[[nodiscard]] inline std::optional<VkExtent2D> PackedByteAddressedExtent(u32 width, u32 height) {
    if (width < 2 || (width & 1) != 0 || height == 0) {
        return std::nullopt;
    }
    return VkExtent2D{width / 2, height};
}

struct SamplerBinding {
    struct Compatibility {
        bool mag_linear : 1;
        bool min_linear : 1;
        bool mipmap_linear : 1;
        bool anisotropy : 1;
        bool compare : 1;
        bool minmax : 1;
        bool clamp_to_border : 1;
        bool custom_border : 1;

        bool operator==(const Compatibility&) const noexcept = default;
    };

    VkSampler handle{};
    Compatibility compatibility{};
};

class TextureCacheRuntime {
public:
    explicit TextureCacheRuntime(const Device& device_, Scheduler& scheduler_,
                                 MemoryAllocator& memory_allocator_,
                                 StagingBufferPool& staging_buffer_pool_,
                                 BlitImageHelper& blit_image_helper_,
                                 RenderPassCache& render_pass_cache_,
                                 DescriptorPool& descriptor_pool,
                                 ComputePassDescriptorQueue& compute_pass_descriptor_queue);
    ~TextureCacheRuntime();

    void Finish();

    StagingBufferRef UploadStagingBuffer(size_t size, bool deferred = false);

    StagingBufferRef DownloadStagingBuffer(size_t size, bool deferred = false);

    void FreeDeferredStagingBuffer(StagingBufferRef& ref);

    void TickFrame();

    bool DepthImageReuseEnabled() const;
    bool PrepareDepthImageRetirement(bool under_pressure);
    void RetireDepthImage(Image& image);
    vk::Image AcquireDepthImage(const VideoCommon::ImageInfo& info);

    bool TransientImageReuseEnabled() const;
    u64 TransientImagePoolBytes() const noexcept;
    bool PrepareTransientImageRetirement(bool hard_pressure, bool soft_pressure,
                                         u64 headroom_bytes = 0);
    bool ReclaimTransientImages() noexcept;
    void RetireTransientImages(Image& image);
    vk::Image AcquireTransientImage(const VideoCommon::TransientImageReuseKey& key);
    /// Cached per-VkFormat optimal tiling bits: bit 0 = depth compare, bit 1 = minmax filter.
    [[nodiscard]] u8 GetFormatViewCaps(VkFormat vk_format);

    void FlushDeferredClear();

    u64 GetDeviceLocalMemory() const;

    u64 GetDeviceMemoryUsage() const;

    /// EDEN_NX2_IMAGE_POOL: the bytes of the destroyed host images kept for reuse, and dropping
    /// the oldest of them until at most target_bytes are kept (the texture cache does when it
    /// needs the memory).
    [[nodiscard]] u64 PooledImageBytes() const;
    void TrimImagePool(u64 target_bytes);
    /// The most bytes the pool keeps (EDEN_NX2_IMAGE_POOL_MIB, when set, wins).
    void SetImagePoolCap(u64 cap_bytes);

    /// GPU progress: the texture cache frees a deleted image once the GPU is past its last use.
    [[nodiscard]] u64 CurrentTick() const noexcept;

    [[nodiscard]] bool IsFree(u64 tick) const noexcept;

    u64 GetDeviceMemoryBudget() const;

    u64 GetDeviceHeapMemoryBudget() const;

    u64 GetDeviceMemorySlack() const;

    bool CanReportMemoryUsage() const;

    /// The largest width and height a scaled image may take: the device's 2D image and
    /// framebuffer limits (16384 on AMD).
    u32 GetMaxScaledExtent() const noexcept;

    /// Images that did not fit the device memory budget so far (see MemoryAllocator).
    u32 MemoryPressureEvents() const noexcept {
        return memory_allocator.MemoryPressureEvents();
    }

    u32 FailedImages() const noexcept {
        return memory_allocator.FailedImages();
    }

    /// Device-local bytes placed in host memory since the last call (see MemoryAllocator).
    u64 TakeSpilledBytes() const noexcept {
        return memory_allocator.TakeSpilledBytes();
    }

    void LogMemoryStatistics() const;

    /// EDEN_NX2_MEM_TRACE: staging buffers, then the process, DXGI and VMA (LogMemoryTrace).
    void LogMemoryTrace();

    /// True when ASTC is re-compressed to BC3 and opaque images may use BC1 instead.
    bool UseOpaqueAstcFormat() const;

    bool CanDownloadMsaa(const VideoCommon::ImageInfo& info) const;

    [[nodiscard]] VkImage AcquireMsaaScratchImage(const VkImageCreateInfo& image_ci);

    void ReleaseMsaaScratchImage(VkImage image);

    void BlitImage(Framebuffer* dst_framebuffer, ImageView& dst, ImageView& src,
                   const Region2D& dst_region, const Region2D& src_region,
                   Tegra::Engines::Fermi2D::Filter filter,
                   Tegra::Engines::Fermi2D::Operation operation);

    /// Stands in for a DLSS evaluation: temporal upscale of input_color (render_size on the host)
    /// into dst, with FSR 3.1 when given the depth, else with the temporal stand-in. False when dst
    /// cannot take it.
    bool TemporalUpscale(Framebuffer* dst_framebuffer, ImageView& dst, ImageView& input_color,
                         ImageView& motion_vectors, ImageView* depth,
                         std::array<u32, 2> render_size, std::array<f32, 2> jitter,
                         std::array<f32, 2> motion_scale, bool use_history);

    /// True when TemporalUpscale would use the depth (FSR 3.1 not forced off and not failed).
    [[nodiscard]] bool WantsTemporalUpscaleDepth() const;

    /// True while TemporalUpscale would use NVIDIA DLSS (on, Streamline running, not failed).
    [[nodiscard]] bool UsesNvidiaDlss() const;

    /// Records a health check of a game's DLSS network output against its input (both sampled in
    /// the GENERAL layout) and returns an earlier check's result once the GPU has finished it.
    [[nodiscard]] std::optional<VideoCore::GameDlssProbe> ProbeGameDlssOutput(
        ImageView& input, ImageView& output, std::optional<std::array<u32, 2>> input_region);

    void CopyImage(Image& dst, Image& src, std::span<const VideoCommon::ImageCopy> copies);

    void CopyImageMSAA(Image& dst, Image& src, std::span<const VideoCommon::ImageCopy> copies);

    bool ShouldReinterpret(Image& dst, Image& src);

    void ReinterpretImage(Image& dst, Image& src, std::span<const VideoCommon::ImageCopy> copies);

    [[nodiscard]] ByteAddressedShadow CreateByteAddressedShadow(const ImageView& view);

    void RetireByteAddressedShadow(const ByteAddressedShadow& shadow);

    static void CopyByteAddressedShadow(vk::CommandBuffer cmdbuf,
                                        const ByteAddressedShadow& shadow, bool unpack);

    void ConvertImage(Framebuffer* dst, ImageView& dst_view, ImageView& src_view);

    bool CanAccelerateImageUpload(Image&) const noexcept {
        return false;
    }

    bool CanUploadMSAA() const noexcept {
        return true;
    }

    void AccelerateImageUpload(Image&, const StagingBufferRef&,
                               std::span<const VideoCommon::SwizzleParameters>,
                               u32 z_start, u32 z_count);

    /// Decodes only `layers` of an ASTC array; the staging buffer holds those layers in order.
    void AccelerateImageUploadLayers(Image&, const StagingBufferRef&,
                                     std::span<const VideoCommon::SwizzleParameters>,
                                     std::span<const u32> layers);

    void InsertUploadMemoryBarrier() {}

    void TransitionImageLayout(Image& image);

    /// Whether `image` can be zero-initialized directly on the GPU via ClearColorImage /
    /// ClearDepthStencilImage instead of staging and uploading zeros from the CPU.
    [[nodiscard]] bool CanClearZeroImage(const Image& image) const noexcept;

    /// Clears every subresource of `image` to zero on the GPU and leaves it in GENERAL layout.
    void ClearZeroImage(Image& image);

    /// An image from the image pool whose first use defines none of it (an upload skipped or
    /// deferred) is given zeros instead of its previous user's contents: cleared on the GPU, or,
    /// for a BCn format, zero blocks uploaded if `may_allocate`. Left with only its layout, like
    /// TransitionImageLayout, when neither can be done.
    [[nodiscard]] VideoCommon::RecycledFill DefineRecycledContents(Image& image, bool may_allocate);

    bool HasBrokenTextureViewFormats() const noexcept {
        // No known Vulkan driver has broken image views
        return false;
    }

    bool HasNativeBgr() const noexcept {
        // All known Vulkan drivers can natively handle BGR textures
        return true;
    }

    [[nodiscard]] VkBuffer GetTemporaryBuffer(size_t needed_size);

    struct ResolveShadow {
        vk::Image image;
        vk::ImageView view;
        VkFormat format = VK_FORMAT_UNDEFINED;
        VkExtent2D extent{};
        u32 layers = 0;
        VkImageAspectFlags aspect_mask = VK_IMAGE_ASPECT_COLOR_BIT;
        bool up_to_date = false;
    };

    [[nodiscard]] VkImageView GetOrCreateResolveShadow(VkImage msaa_image, VkFormat format,
                                                       VkExtent2D extent, u32 layers,
                                                       VkImageAspectFlags aspect_mask);

    [[nodiscard]] const ResolveShadow* GetValidResolveShadow(VkImage msaa_image) const;

    void InvalidateResolveShadow(VkImage msaa_image);

    void MarkResolveShadowUpToDate(VkImage msaa_image);

    void EraseResolveShadow(VkImage msaa_image);

    std::span<const VkFormat> ViewFormats(PixelFormat format) {
        return view_formats[static_cast<std::size_t>(format)];
    }

    void BarrierFeedbackLoop();

    VkImageView ResolveColorFeedback(const ImageView& sampled, const ImageView& attachment);

    bool IsFormatDitherable(VideoCore::Surface::PixelFormat format);
    bool IsFormatScalable(VideoCore::Surface::PixelFormat format);

    VkFormat GetSupportedFormat(VkFormat requested_format, VkFormatFeatureFlags required_features) const;

    const Device& device;
    Scheduler& scheduler;
    MemoryAllocator& memory_allocator;
    StagingBufferPool& staging_buffer_pool;
    BlitImageHelper& blit_image_helper;
    RenderPassCache& render_pass_cache;
    DescriptorPool& descriptor_pool;
    ComputePassDescriptorQueue& compute_pass_descriptor_queue;

    /// FSR 3.1 in place of a DLSS evaluation (TemporalUpscale), created on first use.
    bool UpscaleWithFsr3(Framebuffer* dst_framebuffer, ImageView& input_color,
                         ImageView& motion_vectors, ImageView& depth,
                         std::array<u32, 2> render_size, std::array<f32, 2> jitter,
                         std::array<f32, 2> motion_scale);
    std::unique_ptr<Fsr3Upscaler> fsr3_upscaler;
    bool fsr3_unsupported{};
    /// bazzite: FSR 4 in place of Fire Emblem: Fortune's Weave's DLSS evaluation when the FSR 4
    /// setting (amd_fsr4) is on, created on first use. False to fall back to FSR 3.1, for good
    /// once FSR 4 failed to start or to dispatch.
    bool UpscaleWithFsr4(Framebuffer* dst_framebuffer, ImageView& input_color,
                         ImageView& motion_vectors, ImageView& depth,
                         std::array<u32, 2> render_size, std::array<f32, 2> jitter,
                         std::array<f32, 2> motion_scale);
    std::unique_ptr<Fsr4Upscaler> fsr4_upscaler;
    vk::Sampler fsr4_point_sampler;
    vk::Image fsr4_color_copy; ///< RGBA16F copy of the game's B10G11R11 colour
    VkExtent2D fsr4_color_extent{};
    bool fsr4_color_fresh{};
    bool fsr4_unsupported{};
    std::optional<std::chrono::steady_clock::time_point> fsr4_last_evaluation;
    /// The backend that last drew a DLSS replacement and why, so each change is logged once.
    std::string_view last_upscale_backend;
    std::string_view last_upscale_reason;

    /// The LOD bias Ocarina's FSR adds to mipmapped samplers this session (0 for other games or
    /// upscalers), resolved on first use.
    [[nodiscard]] f32 OcarinaFsrLodBias();
    std::optional<f32> ocarina_fsr_lod_bias;
    /// Set when the Ocarina upscaler fails during the session: samplers drop the bias again.
    bool ocarina_fsr_failed{};
    SamplerBinding fallback_sampler{};
    /// The game DLSS network's health check (ProbeGameDlssOutput), created on first use.
    std::unique_ptr<DlssNetworkProbe> dlss_network_probe;
    std::optional<std::chrono::steady_clock::time_point> fsr3_last_evaluation;

    /// Draws an upscaler's RGBA16F output into the DLSS output and returns it to GENERAL.
    void DrawUpscaledOutput(Framebuffer* dst_framebuffer, VkImageView view, VkImage image,
                            VkSampler sampler);
#ifdef EGLANTINE_STREAMLINE
    /// NVIDIA's DLSS (through NVIDIA Streamline) in place of the game's,
    /// before FSR 3.1, when the setting is on. Returns false to fall back to FSR 3.1.
    bool UpscaleWithDlss(Framebuffer* dst_framebuffer, ImageView& input_color,
                         ImageView& motion_vectors, ImageView& depth,
                         std::array<u32, 2> render_size, std::array<f32, 2> jitter,
                         std::array<f32, 2> motion_scale, bool reset);
    std::unique_ptr<StreamlineDlssUpscaler> dlss_upscaler;
    bool dlss_unsupported{};
#endif

    /// TemporalUpscale's history: its previous result (images[current]) and the image the next
    /// result is stored to.
    struct TemporalHistory {
        std::array<vk::Image, 2> images;
        std::array<vk::ImageView, 2> views;
        size_t current{};
        VkFormat format{};
        VkExtent2D extent{};
    } temporal_history;

    std::optional<DepthStencilPackPass> depth_stencil_pack_pass;
    std::optional<ASTCDecoderPass> astc_decoder_pass;
    std::optional<BcEncoderPass> bc_encoder_pass;
    std::optional<AstcBcPass> astc_bc_pass;

    /// ASTC decoded and re-compressed to BC1/BC3 on the GPU.
    void TranscodeAstcToBcn(Image& image, const StagingBufferRef& map,
                            std::span<const VideoCommon::SwizzleParameters> swizzles);
    void NoteAstcTranscode(bool fused, u64 output_bytes, u64 rgba8_bytes, bool chunked);

    /// Temporary decode images, reusable once the GPU is past `tick` (or in flight via barrier).
    struct PendingTranscode {
        u64 tick;
        vk::Image image;
        std::vector<vk::ImageView> views;
        u32 width;
        u32 height;
        u32 levels;
        u32 layers;
        u32 unused_frames;

        u64 DecodeBytes() const;
    };
    std::deque<PendingTranscode> pending_transcodes;
    /// Decode images the GPU is done with, for the next texture of the same shape.
    std::vector<PendingTranscode> free_transcodes;
    struct AstcTranscodeMeter {
        std::chrono::steady_clock::time_point window_start{};
        u64 fused{};
        u64 two_pass{};
        u64 chunked{};
        u64 rgba8_bytes{};
        u64 bc_bytes{};
        u64 peak_in_flight{};
        u64 peak_resident{};
    } astc_transcode_meter;

    std::optional<BlockLinearUnswizzle3DPass> bl3d_unswizzle_pass;
    const Settings::ResolutionScalingInfo& resolution;
    std::array<std::vector<VkFormat>, VideoCore::Surface::MaxPixelFormat> view_formats;

    static constexpr size_t indexing_slots = 8 * sizeof(size_t);
    std::array<vk::Buffer, indexing_slots> buffers{};
    struct MsaaScratchKey {
        VkFormat format;
        VkImageType type;
        u32 width;
        u32 height;
        u32 depth;
        u32 levels;
        u32 layers;
        VkImageUsageFlags usage;
        VkImageCreateFlags flags;

        bool operator==(const MsaaScratchKey&) const noexcept = default;
    };

    struct MsaaScratchImage {
        MsaaScratchKey key;
        vk::Image image;
        u64 tick;
        u32 unused_frames;
    };

    std::vector<MsaaScratchImage> msaa_scratch_images;
    ::Common::unordered_map<VkImage, ResolveShadow> resolve_shadows;
    std::vector<std::pair<u64, ResolveShadow>> pending_resolve_shadows;

    struct PendingByteAddressedShadow {
        u64 tick;
        vk::Image image;
        vk::ImageView view;
        vk::Buffer bridge;
    };
    std::deque<PendingByteAddressedShadow> pending_byte_addressed_shadows;

    struct ColorFeedbackSnapshot {
        vk::Image image;
        vk::ImageView view;
        VideoCommon::Extent3D size;
        VkComponentMapping swizzle;
        u64 tick{};
        u32 unused_frames{};
        bool used_this_frame{};
    };
    std::vector<ColorFeedbackSnapshot> color_feedback_snapshots;
    mutable std::mutex transient_pool_mutex;
    std::optional<VideoCommon::DepthImageReusePool<vk::Image>> depth_image_pool;
    /// TickFrame has logged that the image pool could not be made.
    bool image_pool_absence_logged{};
    u64 depth_image_pool_frames{};
    std::optional<VideoCommon::TransientImageReusePool<vk::Image>> transient_image_pool;
    u64 transient_image_pool_frames{};
    u64 transient_pool_normal_bytes{u64{192} << 20};
    size_t transient_pool_normal_images{192};
    u64 transient_pool_normal_age{60};
    u64 transient_pool_configured_bytes{};
    size_t transient_pool_configured_images{};
    u64 transient_pool_configured_age{};
    bool transient_image_reuse_allowed{};
    bool transient_image_reuse_checked{};
    bool transient_image_commit_low{};
    bool transient_pool_soft_capped{};
    ::Common::unordered_map<VkFormat, u8> format_view_caps;
};

class Framebuffer {
public:
    explicit Framebuffer(TextureCacheRuntime& runtime, std::span<ImageView*, NUM_RT> color_buffers,
                         ImageView* depth_buffer, const VideoCommon::RenderTargets& key);

    explicit Framebuffer(TextureCacheRuntime& runtime, ImageView* color_buffer,
                         ImageView* depth_buffer, VkExtent2D extent, bool is_rescaled);

    ~Framebuffer();

    Framebuffer(const Framebuffer&) = delete;
    Framebuffer& operator=(const Framebuffer&) = delete;

    Framebuffer(Framebuffer&&) = default;
    Framebuffer& operator=(Framebuffer&&) = default;

    void CreateFramebuffer(TextureCacheRuntime& runtime,
                           std::span<ImageView*, NUM_RT> color_buffers, ImageView* depth_buffer,
                           bool is_rescaled = false);

    [[nodiscard]] VkFramebuffer Handle() const noexcept {
        return *framebuffer;
    }

    [[nodiscard]] VkRenderPass RenderPass() const noexcept {
        return renderpass;
    }

    [[nodiscard]] const RenderPassKey& RenderPassKeyBase() const noexcept {
        return render_pass_key;
    }

    [[nodiscard]] VkRenderPass RenderPassVariant(u32 color_clear_mask, bool depth_stencil_clear,
                                                 u32 color_discard_mask,
                                                 bool depth_stencil_discard) const;

    [[nodiscard]] VkExtent2D RenderArea() const noexcept {
        return render_area;
    }

    [[nodiscard]] u32 Layers() const noexcept {
        return layers;
    }

    [[nodiscard]] VkSampleCountFlagBits Samples() const noexcept {
        return samples;
    }

    [[nodiscard]] u32 NumColorBuffers() const noexcept {
        return num_color_buffers;
    }

    [[nodiscard]] u32 NumImages() const noexcept {
        return num_images;
    }

    [[nodiscard]] const std::array<VkImage, 9>& Images() const noexcept {
        return images;
    }

    [[nodiscard]] const std::array<VkImageSubresourceRange, 9>& ImageRanges() const noexcept {
        return image_ranges;
    }

    /// The attachment this framebuffer packs for a guest color slot, or nullopt when the slot has
    /// no attachment: an unbound target, or one whose view creation failed.
    [[nodiscard]] std::optional<u32> ColorAttachment(size_t index) const noexcept {
        if (index >= rt_map.size() || rt_map[index] >= num_images) {
            return std::nullopt;
        }
        return static_cast<u32>(rt_map[index]);
    }

    [[nodiscard]] bool HasAspectColorBit(size_t index) const noexcept {
        const std::optional<u32> attachment = ColorAttachment(index);
        return attachment.has_value() &&
               (image_ranges[*attachment].aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) != 0;
    }

    [[nodiscard]] bool HasAspectDepthBit() const noexcept {
        return has_depth;
    }

    [[nodiscard]] bool HasAspectStencilBit() const noexcept {
        return has_stencil;
    }

    [[nodiscard]] bool IsRescaled() const noexcept {
        return is_rescaled;
    }

    /// A bound target whose view creation failed was left out, so the render pass no longer
    /// matches what pipelines were built for.
    [[nodiscard]] bool MissesAttachment() const noexcept {
        return misses_attachment;
    }

    [[nodiscard]] bool DiscardsMsaaColor() const noexcept {
        return discard_msaa_color;
    }

    [[nodiscard]] bool DiscardsMsaaDepthStencil() const noexcept {
        return discard_msaa_depth_stencil;
    }

    /// Records that a render pass has begun, so its resolve attachments will hold valid contents
    /// once it ends.
    void MarkResolveShadowsUpToDate() const;

    /// Dynamic rendering (graphics pipeline library path): the attachments by render target slot.
    [[nodiscard]] VkImageView ColorView(size_t slot) const noexcept {
        return color_views[slot];
    }
    [[nodiscard]] VkImageView DepthView() const noexcept {
        return depth_view;
    }
    /// Highest render target slot with a color buffer + 1.
    [[nodiscard]] u32 NumColorSlots() const noexcept {
        return num_color_slots;
    }
    [[nodiscard]] u32 NumLayers() const noexcept {
        return layers;
    }
    /// The depth attachment's format has depth / stencil (by format, as pipelines see it).
    [[nodiscard]] bool FormatHasDepth() const noexcept {
        return format_has_depth;
    }
    [[nodiscard]] bool FormatHasStencil() const noexcept {
        return format_has_stencil;
    }
    /// Resolve attachments (tilers) have no dynamic rendering path here.
    [[nodiscard]] bool HasResolveAttachments() const noexcept {
        return num_resolve_shadows != 0;
    }

private:
    static constexpr size_t NUM_MEMOIZED_RENDER_PASS_VARIANTS = 8;
    static constexpr size_t NO_ATTACHMENT = std::numeric_limits<size_t>::max();

    vk::Framebuffer framebuffer;
    VkRenderPass renderpass{};
    VkExtent2D render_area{};
    u32 layers = 1;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    u32 num_color_buffers = 0;
    u32 num_images = 0;
    std::array<VkImage, 9> images{};
    std::array<VkImageSubresourceRange, 9> image_ranges{};
    std::array<size_t, NUM_RT> rt_map{};
    bool has_depth{};
    bool has_stencil{};
    bool is_rescaled{};
    bool misses_attachment{};
    std::array<VkImage, 9> resolve_shadow_images{};
    u32 num_resolve_shadows = 0;
    TextureCacheRuntime* runtime_ptr{nullptr};
    RenderPassKey render_pass_key{};
    RenderPassCache* render_pass_cache{nullptr};
    bool discard_msaa_color{};
    bool discard_msaa_depth_stencil{};
    std::array<VkImageView, NUM_RT> color_views{};
    VkImageView depth_view{};
    u32 num_color_slots{};
    bool format_has_depth{};
    bool format_has_stencil{};
    mutable std::array<u32, NUM_MEMOIZED_RENDER_PASS_VARIANTS> variant_keys{};
    mutable std::array<VkRenderPass, NUM_MEMOIZED_RENDER_PASS_VARIANTS> variant_render_passes{};
    mutable u32 num_memoized_variants{};
};

/// What a host image was made from, for EDEN_NX2_IMAGE_POOL: a destroyed image whose key equals a
/// new one's is handed to it instead of a new VkImage and allocation.
struct ImagePoolKey {
    bool valid{};
    bool compression_disabled{};
    VkImageCreateFlags flags{};
    VkImageType type{};
    VkFormat format{};
    u32 width{};
    u32 height{};
    u32 depth{};
    u32 levels{};
    u32 layers{};
    VkSampleCountFlagBits samples{};
    VkImageTiling tiling{};
    VkImageUsageFlags usage{};
    u64 view_formats{}; ///< Hash of the format list
    bool operator==(const ImagePoolKey&) const = default;
};

class Image : public VideoCommon::ImageBase {
public:
    explicit Image(TextureCacheRuntime&, const VideoCommon::ImageInfo& info, GPUVAddr gpu_addr,
                   VAddr cpu_addr);
    explicit Image(const VideoCommon::NullImageParams&);

    ~Image();

    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;

    Image(Image&&) = default;
    Image& operator=(Image&&) = default;

    void RecycleDepthImage(VideoCommon::DepthImageReusePool<vk::Image>& pool);
    void RecycleTransientImages(VideoCommon::TransientImageReusePool<vk::Image>& pool);

    u32 HostMipLevels() const noexcept;

    /// The texture cache sentenced it until the host GPU is done with it: once destroyed, its host
    /// image may go to the pool (EDEN_NX2_IMAGE_POOL).
    void AllowPooling() noexcept {
        pool_allowed = true;
    }

    /// The format a copy out of the host image yields: the guest format, or what a converted one
    /// (ASTC re-compressed to BC1/BC3 or decoded to RGBA8, BCn decoded without host support) is
    /// kept as.
    [[nodiscard]] VideoCore::Surface::PixelFormat HostFormat() const;

    /// No memory was left to make it: the texture cache drops it instead of using it.
    [[nodiscard]] bool OutOfMemory() const noexcept {
        return !original_image && info.type != VideoCommon::ImageType::Buffer;
    }

    void UploadMemory(VkBuffer buffer, VkDeviceSize offset,
                      std::span<const VideoCommon::BufferImageCopy> copies);

    void UploadMemory(const StagingBufferRef& map,
                      std::span<const VideoCommon::BufferImageCopy> copies);

    void DownloadMemory(VkBuffer buffer, size_t offset,
                        std::span<const VideoCommon::BufferImageCopy> copies);

    void DownloadMemory(std::span<VkBuffer> buffers, std::span<size_t> offsets,
                        std::span<const VideoCommon::BufferImageCopy> copies);

    void DownloadMemory(const StagingBufferRef& map,
                        std::span<const VideoCommon::BufferImageCopy> copies);

    [[nodiscard]] bool CanPackDepthStencil() const;

    void AllocateComputeUnswizzleImage();

    [[nodiscard]] VkImage Handle() const noexcept {
        return *(this->*current_image);
    }

    [[nodiscard]] VkImageAspectFlags AspectMask() const noexcept {
        return aspect_mask;
    }

    [[nodiscard]] VkImageUsageFlags UsageFlags() const noexcept {
        return (this->*current_image).UsageFlags();
    }

    /// Where the image's memory lies, for the collector (TextureCache::RunGarbageCollector).
    [[nodiscard]] vk::Image::MemoryBlock MemoryBlock() const noexcept {
        return original_image.GetMemoryBlock();
    }

    /// Returns true when the image is already initialized
    [[nodiscard]] bool IsInitialized() const noexcept {
        return initialized;
    }

    /// Returns true when the image is already initialized and mark it as initialized
    [[nodiscard]] bool ExchangeInitialization() noexcept {
        return std::exchange(initialized, true);
    }

    VkImageView StorageImageView(s32 level) noexcept;

    /// A storage view of one layer of a host level (decoding only some layers of an array).
    VkImageView StorageImageLayerView(s32 level, u32 layer);

    /// SparseLayers images: gives `layers` device memory where they have none yet. Returns the
    /// layers that have memory afterwards (a cap per image can leave some out).
    std::vector<u32> BindLayers(std::span<const u32> layers);

    /// SparseTiles images: gives the host sparse blocks under `rects` (and the mip tail, for
    /// levels in it) device memory where they have none yet. False if that failed.
    bool BindTiles(std::span<const VideoCommon::LevelRect> rects);

    /// SparseTiles images: the host sparse block, in texels, and the first level of the mip tail.
    u32 SparseTileWidth() const noexcept {
        return sparse_layers.tile_width;
    }
    u32 SparseTileHeight() const noexcept {
        return sparse_layers.tile_height;
    }
    s32 SparseTailLevel() const noexcept {
        return static_cast<s32>(sparse_layers.tail_level);
    }

    /// SparseTiles images whose blocks without memory of their own share one zeroed block.
    bool SparseTilesShareZeroBlock() const noexcept {
        return sparse_layers.zero_block != VK_NULL_HANDLE;
    }

    /// SparseTiles images sharing a zeroed block, before the GPU renders into them: every block
    /// gets memory of its own, all cleared (the caller loads the data again). False on failure.
    bool BackTilesWhole();

    /// Device memory BindLayers has bound to the image's layers (an unbacked image has no other).
    u64 SparseBoundBytes() const noexcept {
        return sparse_layers.bound_bytes;
    }

    bool IsRescaled() const noexcept;

    bool ScaleUp(bool ignore = false);

    bool ScaleDown(bool ignore = false);

    u64 allocation_tick;

    friend class BlockLinearUnswizzle3DPass;

private:
    [[nodiscard]] VkFormat PackedDepthStencilHostFormat() const;

    bool BlitScaleHelper(bool scale_up);

    bool NeedsScaleHelper() const;

    Scheduler* scheduler{};
    TextureCacheRuntime* runtime{};

    /// Memory bound to the layers of a SparseLayers image. Declared before the images, so it is
    /// released after them.
    struct SparseLayerMemory {
        SparseLayerMemory() = default;
        SparseLayerMemory(const SparseLayerMemory&) = delete;
        SparseLayerMemory& operator=(const SparseLayerMemory&) = delete;
        SparseLayerMemory(SparseLayerMemory&& other) noexcept {
            *this = std::move(other);
        }
        SparseLayerMemory& operator=(SparseLayerMemory&& other) noexcept {
            Release();
            allocator = std::exchange(other.allocator, nullptr);
            requirements = other.requirements;
            sparse = other.sparse;
            width = other.width;
            height = other.height;
            levels = other.levels;
            tile_width = other.tile_width;
            tile_height = other.tile_height;
            layer_bytes = other.layer_bytes;
            layer_memory = std::move(other.layer_memory);
            other.layer_memory.clear();
            level_tiles = std::move(other.level_tiles);
            other.level_tiles.clear();
            tail_level = other.tail_level;
            zero_block = std::exchange(other.zero_block, VK_NULL_HANDLE);
            tail_memory = std::exchange(other.tail_memory, VK_NULL_HANDLE);
            bound_bytes = other.bound_bytes;
            warned = other.warned;
            return *this;
        }
        ~SparseLayerMemory() {
            Release();
        }
        void Release() noexcept {
            if (allocator == nullptr) {
                return;
            }
            for (const VmaAllocation allocation : layer_memory) {
                allocator->FreeSparseMemory(allocation);
            }
            for (const auto& tiles : level_tiles) {
                for (const VmaAllocation allocation : tiles) {
                    allocator->FreeSparseMemory(allocation);
                }
            }
            allocator->FreeSparseMemory(tail_memory);
            allocator->FreeSparseMemory(zero_block);
            zero_block = VK_NULL_HANDLE;
            layer_memory.clear();
            level_tiles.clear();
            tail_memory = VK_NULL_HANDLE;
        }

        const MemoryAllocator* allocator{};
        VkMemoryRequirements requirements{};
        VkSparseImageMemoryRequirements sparse{};
        u32 width{};       ///< Host level 0
        u32 height{};
        u32 levels{};      ///< Host levels
        u32 tile_width{};  ///< Sparse block, in texels
        u32 tile_height{};
        VkDeviceSize layer_bytes{}; ///< One layer's levels before the mip tail, and its own tail
        std::vector<VmaAllocation> layer_memory; ///< Per layer, null until bound
        /// SparseTiles: per level before the mip tail, per sparse block (rows), null until bound
        std::vector<std::vector<VmaAllocation>> level_tiles;
        u32 tail_level{}; ///< SparseTiles: first level of the mip tail
        /// SparseTiles: the zeroed block every block without memory of its own is bound to, where
        /// the driver can't sample unbound memory
        VmaAllocation zero_block{};
        VmaAllocation tail_memory{};             ///< The mip tail all layers share, if one
        VkDeviceSize bound_bytes{};
        bool warned{};
    };
    SparseLayerMemory sparse_layers;

    /// Reads the image's sparse requirements; false when it can't be bound by layer.
    bool InitSparseLayers();

    /// Reads the image's sparse requirements; false when it can't be bound by sparse block.
    bool InitSparseTiles();

    /// Binds one zeroed block to every block of a SparseTiles image (and memory to its mip tail).
    bool BindZeroBlock();

    /// Records a clear of the whole image to zero.
    void ClearTiles();

    ImagePoolKey pool_key{}; ///< Describes original_image: MakeImage fills it while making that
    bool pool_allowed = false;
    vk::Image original_image;
    vk::Image scaled_image;
    VideoCommon::TransientImageReuseKey original_reuse_key{};
    VideoCommon::TransientImageReuseKey scaled_reuse_key{};

    vk::Buffer compute_unswizzle_buffer;
    VkDeviceSize compute_unswizzle_buffer_size = 0;
    bool has_compute_unswizzle_buffer = false;

    void AllocateComputeUnswizzleBuffer(u32 max_slices);

    // Use a pointer to field because it is relative, so that the object can be
    // moved without breaking the reference.
    vk::Image Image::*current_image{};

    std::vector<vk::ImageView> storage_image_views;
    std::vector<vk::ImageView> storage_layer_views; ///< By host level * layers + layer
    VkImageAspectFlags aspect_mask = 0;
    bool initialized = false;

    std::optional<Framebuffer> scale_framebuffer;
    std::optional<Framebuffer> normal_framebuffer;
    std::unique_ptr<ImageView> scale_view;
    std::unique_ptr<ImageView> normal_view;
};

class ImageView : public VideoCommon::ImageViewBase {
public:
    explicit ImageView(TextureCacheRuntime&, const VideoCommon::ImageViewInfo&, ImageId, Image&);
    explicit ImageView(TextureCacheRuntime&, const VideoCommon::ImageViewInfo&, ImageId, Image&,
                       const SlotVector<Image>&);
    explicit ImageView(TextureCacheRuntime&, const VideoCommon::ImageInfo&,
                       const VideoCommon::ImageViewInfo&, GPUVAddr);
    explicit ImageView(TextureCacheRuntime&, const VideoCommon::NullImageViewParams&);

    ~ImageView();

    ImageView(const ImageView&) = delete;
    ImageView& operator=(const ImageView&) = delete;

    ImageView(ImageView&&) = default;
    ImageView& operator=(ImageView&&) = default;

    [[nodiscard]] VkImageView DepthView();

    [[nodiscard]] VkImageView StencilView();

    [[nodiscard]] VkImageView ColorView();

    [[nodiscard]] VkImageView StorageView(
        Shader::TextureType texture_type, Shader::ImageFormat image_format, bool is_byte_addressed,
        std::optional<Shader::TexturePixelFormat> read_format = std::nullopt);

    [[nodiscard]] bool IsRescaled() const noexcept;

    [[nodiscard]] VkImageView Handle(Shader::TextureType texture_type) const noexcept {
        const size_t idx = static_cast<size_t>(texture_type);
        if (const VkImageView existing = *image_views[idx]; existing != VK_NULL_HANDLE) {
            return existing;
        }
        if ((allowed_view_types_mask & (1u << idx)) == 0) {
            return VK_NULL_HANDLE;
        }
        return CreateLazyView(texture_type);
    }

    [[nodiscard]] VkImage ImageHandle() const noexcept {
        return image_handle;
    }

    [[nodiscard]] const Image* BackingImage() const noexcept {
        return slot_images && image_id ? &(*slot_images)[image_id] : nullptr;
    }

    [[nodiscard]] VkImageView RenderTarget() const noexcept {
        if (render_target != VK_NULL_HANDLE) {
            return render_target;
        }
        if (rt_texture_type != Shader::NUM_TEXTURE_TYPES) {
            render_target = Handle(static_cast<Shader::TextureType>(rt_texture_type));
        }
        return render_target;
    }

    [[nodiscard]] VkSampleCountFlagBits Samples() const noexcept {
        return samples;
    }

    [[nodiscard]] bool SupportsDepthComparison() const noexcept {
        return supports_depth_comparison;
    }

    [[nodiscard]] bool RequiresBorderColorFormat() const noexcept {
        return requires_border_color_format;
    }

    [[nodiscard]] bool SupportsMinmaxFilter() const noexcept {
        return supports_minmax_filter;
    }

    [[nodiscard]] const VkComponentMapping& Swizzle() const noexcept {
        return swizzle_mapping;
    }

    [[nodiscard]] bool HasIdentitySwizzle() const noexcept {
        return has_identity_swizzle;
    }

    [[nodiscard]] u8 SamplerVariantMask() const noexcept {
        return sampler_variant_mask;
    }

    [[nodiscard]] GPUVAddr GpuAddr() const noexcept {
        return gpu_addr;
    }

    [[nodiscard]] u32 BufferSize() const noexcept {
        return buffer_size;
    }

private:
    struct StorageViews {
        std::array<std::array<vk::ImageView, Shader::NUM_TEXTURE_TYPES>,
                   static_cast<size_t>(Shader::ImageFormat::R32G32B32A32_UINT) + 1> formats;
        std::array<vk::ImageView, Shader::NUM_TEXTURE_TYPES> typeless;
    };

    [[nodiscard]] vk::ImageView MakeView(VkFormat vk_format, VkImageAspectFlags aspect_mask,
                                         std::optional<Shader::TextureType> texture_type = std::nullopt);

    [[nodiscard]] VkImageView TypelessReadView(Shader::TextureType texture_type,
                                               Shader::TexturePixelFormat read_format);

    [[nodiscard]] VkImageView CreateLazyView(Shader::TextureType texture_type) const noexcept;

    const Device* device = nullptr;
    const SlotVector<Image>* slot_images = nullptr;

    struct NullImages {
        vk::Image one_dimensional;
        vk::Image two_dimensional;
    };
    std::unique_ptr<NullImages> null_images;
    mutable std::array<vk::ImageView, Shader::NUM_TEXTURE_TYPES> image_views;
    std::optional<StorageViews> storage_views;
    struct ReadFormatView {
        PixelFormat format;
        Shader::TextureType texture_type;
        vk::ImageView handle;
    };
    std::vector<ReadFormatView> typeless_read_views;
    vk::ImageView depth_view;
    vk::ImageView stencil_view;
    vk::ImageView color_view;
    std::optional<VideoCommon::SubresourceRange> compact_view_range;
    VkImage image_handle = VK_NULL_HANDLE;
    mutable VkImageView render_target = VK_NULL_HANDLE;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    u32 buffer_size = 0;

    VkComponentMapping swizzle_mapping{};
    VkFormat view_vk_format = VK_FORMAT_UNDEFINED;
    VkImageUsageFlags view_clamped_usage = 0;
    VkImageSubresourceRange view_subresource_range{};
    u8 allowed_view_types_mask = 0;
    u8 rt_texture_type = static_cast<u8>(Shader::NUM_TEXTURE_TYPES);
    bool view_astc_decode_mode = false;
    bool is_rescaled_cached = false;

    void InitSamplerVariantMask() noexcept;

    bool supports_depth_comparison = false;
    bool requires_border_color_format = false;
    bool supports_minmax_filter = false;
    bool has_identity_swizzle = true;
    /// Bitmask of properties that can require a non-default Sampler variant:
    /// 0: !SupportsAnisotropy, 1: IsPixelFormatInteger, 2: !SupportsMinmaxFilter,
    /// 3: RequiresBorderColorFormat, 4: IsPixelFormatSRGB, 5: !HasIdentitySwizzle.
    u8 sampler_variant_mask = 0x3Fu;
};

class ImageAlloc : public VideoCommon::ImageAllocBase {};

class CustomBorderColorBudget {
public:
    CustomBorderColorBudget() = default;
    ~CustomBorderColorBudget();

    CustomBorderColorBudget(const CustomBorderColorBudget&) = delete;
    CustomBorderColorBudget& operator=(const CustomBorderColorBudget&) = delete;

    CustomBorderColorBudget(CustomBorderColorBudget&& rhs) noexcept;
    CustomBorderColorBudget& operator=(CustomBorderColorBudget&& rhs) noexcept;

    bool TryAcquire(const Device& device, size_t count);
    void Release(size_t count) noexcept;

private:
    void Release() noexcept;

    const Device* device_ptr = nullptr;
    size_t held = 0;
};

class Sampler {
public:
    explicit Sampler(TextureCacheRuntime&, const Tegra::Texture::TSCEntry&);

    [[nodiscard]] VkSampler Handle() const noexcept {
        return default_handle;
    }

    [[nodiscard]] VkSampler HandleFor(const ImageView& image_view, bool is_depth) {
        const u8 low_check =
            static_cast<u8>(image_view.SamplerVariantMask() | (is_depth ? 0x00u : 0x40u));
        if ((variant_check_mask & low_check) == 0) {
            if ((variant_check_mask & 0x80u) == 0) {
                return default_handle;
            }
            const Image* const image = image_view.BackingImage();
            const bool gpu_written =
                image != nullptr && True(image->flags & VideoCommon::ImageFlagBits::GpuModified);
            if (VideoCommon::KeepOcarinaFsrLodBias(Settings::IsDockedMode(), *ocarina_fsr_failed,
                                                   gpu_written)) {
                return default_handle;
            }
            if (drop_lod_bias_handle != VK_NULL_HANDLE) {
                return drop_lod_bias_handle;
            }
        }
        return HandleForSlow(image_view, is_depth);
    }

    /// The guest descriptor and the host state built from it, for EDEN_NX2_FRAME_DUMP_SAMPLED.
    [[nodiscard]] const Tegra::Texture::TSCEntry& Descriptor() const noexcept {
        return descriptor;
    }

    [[nodiscard]] const VkSamplerCreateInfo& CreateInfo() const noexcept {
        return base_ci;
    }

private:
    struct VariantKey {
        bool reduce_anisotropy;
        bool force_nearest;
        bool drop_reduction;
        bool drop_custom_border;
        bool srgb_border;
        bool drop_compare;
        bool drop_lod_bias; ///< the image was written by the GPU: no Ocarina FSR LOD bias
        std::array<VkComponentSwizzle, 4> swizzle;

        bool operator==(const VariantKey&) const noexcept = default;

        [[nodiscard]] bool HasSwizzle() const noexcept {
            return swizzle != std::array<VkComponentSwizzle, 4>{};
        }
    };

    struct Variant {
        VariantKey key;
        vk::Sampler sampler;
        SamplerBinding binding;
    };

    static constexpr size_t MAX_VARIANTS = 32;

    [[nodiscard]] VkSampler HandleForSlow(const ImageView& image_view, bool is_depth);
    [[nodiscard]] VariantKey MakeKey(const ImageView& image_view, bool is_depth) const noexcept;
    [[nodiscard]] VkSampler Find(const VariantKey& key) const noexcept;
    VkSampler Emplace(VariantKey key, const SamplerBinding* fallback = nullptr);

    CustomBorderColorBudget custom_border_color_budget;
    std::vector<Variant> variants;
    VkSampler default_handle{VK_NULL_HANDLE};
    VkSampler drop_lod_bias_handle{VK_NULL_HANDLE};
    u8 variant_check_mask{0xFFu};

    const Device* device_ptr{nullptr};
    const bool* ocarina_fsr_failed{}; ///< TextureCacheRuntime::ocarina_fsr_failed
    Tegra::Texture::TSCEntry descriptor{};
    VkSamplerCreateInfo base_ci{};
    VkSamplerReductionModeEXT reduction_mode{VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE_EXT};
    std::array<float, 4> border_color{};
    std::array<float, 4> srgb_border_color{};
    f32 default_anisotropy{1.0f};

    bool has_added_anisotropy{};
    bool has_linear_filtering{};
    bool has_depth_comparison{};
    f32 added_lod_bias{}; ///< Ocarina FSR part of base_ci.mipLodBias
    bool has_minmax_reduction{};
    bool has_custom_border_colors{};
    bool has_srgb_border_color{};
    bool needs_swizzle_mapping{};
};

struct TextureCacheParams {
    static constexpr bool ENABLE_VALIDATION = true;
    static constexpr bool FRAMEBUFFER_BLITS = false;
    static constexpr bool HAS_EMULATED_COPIES = false;
    static constexpr bool HAS_DEVICE_MEMORY_INFO = true;
    static constexpr bool IMPLEMENTS_ASYNC_DOWNLOADS = true;
    static constexpr bool HAS_MSAA_DOWNLOADS = true;

    using Runtime = Vulkan::TextureCacheRuntime;
    using Image = Vulkan::Image;
    using ImageAlloc = Vulkan::ImageAlloc;
    using ImageView = Vulkan::ImageView;
    using Sampler = Vulkan::Sampler;
    using Framebuffer = Vulkan::Framebuffer;
    using AsyncBuffer = Vulkan::StagingBufferRef;
    using BufferType = VkBuffer;
};

using TextureCache = VideoCommon::TextureCache<TextureCacheParams>;

} // namespace Vulkan
