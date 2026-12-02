// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>
#include <thread>
#include <utility>

#include "common/display_hdr.h"
#include "common/dkb_frame_trace.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/thread.h"
#ifdef _WIN32
#include "common/windows/timer_resolution.h"
#endif
#include "core/frontend/emu_window.h"
#include "video_core/host_vsync.h"
#include "video_core/nx2_profile.h"
#ifdef HAS_LSFG
#include "video_core/renderer_vulkan/present/lsfg_common.h"
#include "video_core/renderer_vulkan/present/util.h"
#endif
#include "video_core/renderer_vulkan/vk_ocarina_hdr.h"
#include "video_core/renderer_vulkan/vk_present_manager.h"
#include "video_core/renderer_vulkan/nx2_pipeline_stats.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_swapchain.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_surface.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"
#ifdef EGLANTINE_STREAMLINE
#include "video_core/vulkan_common/streamline.h"
#endif

namespace Vulkan {


namespace {

constexpr size_t MAX_FRAMES_IN_FLIGHT = 7;
constexpr u32 MAX_PRESENT_ATTEMPTS = 3;
#ifdef HAS_LSFG
static_assert(MAX_FRAMES_IN_FLIGHT <= LSFG_MAX_TARGETS);
#endif

// Sleeps until the deadline, without spinning: it may pass by up to a timer tick (about 0.5 ms
// on Windows), well within a refresh, and the next deadline counts from this one.
void SleepUntil(std::chrono::steady_clock::time_point deadline) {
    while (true) {
        const auto left = deadline - std::chrono::steady_clock::now();
        if (left <= std::chrono::steady_clock::duration::zero()) {
            return;
        }
#ifdef _WIN32
        Common::Windows::SleepForOneTick();
#else
        std::this_thread::sleep_for(left);
#endif
    }
}

// Sleeps short of the deadline and yields through the last millisecond: for the start of the
// game's frame (HostVsync), where a timer tick of overshoot would show as uneven frame times.
void WaitUntil(std::chrono::steady_clock::time_point deadline) {
    SleepUntil(deadline - std::chrono::milliseconds{1});
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
}

bool CanStoreToFrame(const vk::PhysicalDevice& physical_device, VkFormat format) {
#ifdef HAS_LSFG
    const VkFormatProperties props{physical_device.GetFormatProperties(format)};
    return (props.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
#else
    return false;
#endif
}

bool CanBlitToSwapchain(const vk::PhysicalDevice& physical_device, VkFormat format) {
    const VkFormatProperties props{physical_device.GetFormatProperties(format)};
    return (props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT);
}

[[nodiscard]] VkImageSubresourceLayers MakeImageSubresourceLayers() {
    return VkImageSubresourceLayers{
        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
        .mipLevel = 0,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };
}

[[nodiscard]] VkImageBlit MakeImageBlit(s32 frame_width, s32 frame_height, s32 swapchain_width,
                                        s32 swapchain_height) {
    return VkImageBlit{
        .srcSubresource = MakeImageSubresourceLayers(),
        .srcOffsets =
            {
                {
                    .x = 0,
                    .y = 0,
                    .z = 0,
                },
                {
                    .x = frame_width,
                    .y = frame_height,
                    .z = 1,
                },
            },
        .dstSubresource = MakeImageSubresourceLayers(),
        .dstOffsets =
            {
                {
                    .x = 0,
                    .y = 0,
                    .z = 0,
                },
                {
                    .x = swapchain_width,
                    .y = swapchain_height,
                    .z = 1,
                },
            },
    };
}

[[nodiscard]] VkImageCopy MakeImageCopy(u32 frame_width, u32 frame_height, u32 swapchain_width,
                                        u32 swapchain_height) {
    return VkImageCopy{
        .srcSubresource = MakeImageSubresourceLayers(),
        .srcOffset =
            {
                .x = 0,
                .y = 0,
                .z = 0,
            },
        .dstSubresource = MakeImageSubresourceLayers(),
        .dstOffset =
            {
                .x = 0,
                .y = 0,
                .z = 0,
            },
        .extent =
            {
                .width = (std::min)(frame_width, swapchain_width),
                .height = (std::min)(frame_height, swapchain_height),
                .depth = 1,
            },
    };
}

} // Anonymous namespace

PresentManager::PresentManager(const vk::Instance& instance_,
                               Core::Frontend::EmuWindow& render_window_,
                               const Device& device_,
                               MemoryAllocator& memory_allocator_,
                               Scheduler& scheduler_,
                               Swapchain& swapchain_,
                               vk::SurfaceKHR& surface_)
    : instance{instance_}
    , render_window{render_window_}
    , device{device_}
    , memory_allocator{memory_allocator_}
    , scheduler{scheduler_}
    , swapchain{swapchain_}
    , surface{surface_}
    , storage_supported{CanStoreToFrame(device.GetPhysical(), swapchain.GetImageFormat())}
    // Frame generation needs the present thread to space generated frames without stalling the
    // emulator.
    // EDEN_NX2_PACE holds presents to its grid, which must not hold the GPU thread.
    , use_present_thread{Settings::values.async_presentation.GetValue() ||
                         Settings::values.frame_gen.GetValue() ||
                         Tegra::Nx2Pace::HoldsPresents()}
    , present_log{Nx2PresentLog::Create(device_)}
    , present_wait{device.IsPresentWaitEnabled()}
{
    // No frame starter of an earlier boot is left for this presenter.
    VideoCore::HostVsync::Reset();
    SetImageCount();

    auto& dld = device.GetLogical();
    cmdpool = dld.CreateCommandPool({
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .pNext = nullptr,
        .flags =
            VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = device.GetGraphicsFamily(),
    });
    auto cmdbuffers = cmdpool.Allocate(image_count);

    frames.resize(image_count);
    for (u32 i = 0; i < frames.size(); i++) {
        Frame& frame = frames[i];
        frame.index = i;
        frame.cmdbuf = vk::CommandBuffer{cmdbuffers[i], device.GetDispatchLoader()};
        frame.render_ready = dld.CreateSemaphore({
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
        });
        frame.present_done = dld.CreateFence({
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .pNext = nullptr,
            .flags = VK_FENCE_CREATE_SIGNALED_BIT,
        });
        frame.storage_capable = storage_supported;
        free_queue.push_back(&frame);
    }

    if (const char* path = std::getenv("EDEN_NX2_LUMA_LOG"); path != nullptr && *path != '\0') {
        luma_log = std::fopen(path, "w");
        if (luma_log == nullptr) {
            LOG_ERROR(Render_Vulkan, "EDEN_NX2_LUMA_LOG: can't open {}", path);
        } else {
            std::fprintf(luma_log, "# seq,composite_ns,format,mean,cells (24x14, 2 hex digits each)\n");
        }
    }

    if (use_present_thread) {
        StartPresentThread();
    }
    if (present_wait) {
        present_wait_thread =
            std::jthread([this](std::stop_token token) { PresentWaitThread(token); });
    }
}

void PresentManager::StartPresentThread() {
    use_present_thread = true;
    present_thread = std::jthread([this](std::stop_token token) { PresentThread(token); });
}

void PresentManager::LogPacing(const Frame* frame, std::chrono::steady_clock::duration took,
                               std::chrono::steady_clock::time_point now) {
    if (!Settings::values.frame_gen.GetValue()) {
        return;
    }
    const bool generated = frame->present_spacing.count() != 0;
    ++(generated ? pacing_log.generated : pacing_log.real);
    pacing_log.spacing += frame->present_spacing;
    pacing_log.present_time += took;
    if (pacing_log.since == std::chrono::steady_clock::time_point{}) {
        pacing_log.since = now;
    } else if (now - pacing_log.since >= std::chrono::seconds(10)) {
        const auto ms = [](auto duration) {
            return std::chrono::duration<double, std::milli>(duration).count();
        };
        const u64 total = pacing_log.real + pacing_log.generated;
        LOG_INFO(Render_Vulkan,
                 "Frame gen pacing (10 s): {} real and {} generated presents, spacing {:.2f} ms "
                 "after each generated frame, {:.2f} ms average wait and present",
                 pacing_log.real, pacing_log.generated,
                 pacing_log.generated ? ms(pacing_log.spacing) / pacing_log.generated : 0.0,
                 total ? ms(pacing_log.present_time) / total : 0.0);
        pacing_log = {.since = now};
    }
}

PresentManager::~PresentManager() {
    // FrameGenSuspend uses state only the present thread touches: stop that thread first.
    if (present_thread.joinable()) {
        present_thread.request_stop();
        present_thread.join();
    }
#ifdef EGLANTINE_STREAMLINE
    Streamline::FrameGenSuspend();
#endif
    if (luma_log != nullptr) {
        std::fclose(luma_log);
    }
}

namespace {
constexpr u32 LumaGridW = 24;
constexpr u32 LumaGridH = 14;
constexpr u32 LumaCells = LumaGridW * LumaGridH;
constexpr VkDeviceSize LumaStride = 8; // one texel of up to 8 bytes per cell

float HalfToFloat(u16 h) {
    const u32 sign = (h >> 15) & 1;
    const u32 exponent = (h >> 10) & 0x1f;
    const u32 mantissa = h & 0x3ff;
    float value;
    if (exponent == 0) {
        value = static_cast<float>(mantissa) / 1024.0f / 16384.0f;
    } else if (exponent == 31) {
        value = mantissa != 0 ? 0.0f : 65504.0f;
    } else {
        value = (1.0f + static_cast<float>(mantissa) / 1024.0f) *
                static_cast<float>(1u << exponent) / 32768.0f;
    }
    return sign != 0 ? -value : value;
}

/// A cell's luma in 0..1: Rec. 2020/709 weights on the encoded values (PQ or sRGB), or for
/// linear scRGB (RGBA16F) a 1/2.4 power of the linear luma relative to 12.5 (1000 nits).
std::optional<float> CellLuma(VkFormat format, const u8* texel) {
    u32 word;
    std::memcpy(&word, texel, sizeof(word));
    switch (format) {
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        return (0.2627f * (word & 0x3ff) + 0.6780f * ((word >> 10) & 0x3ff) +
                0.0593f * ((word >> 20) & 0x3ff)) /
               1023.0f;
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
        return (0.2627f * ((word >> 20) & 0x3ff) + 0.6780f * ((word >> 10) & 0x3ff) +
                0.0593f * (word & 0x3ff)) /
               1023.0f;
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
        return (0.2126f * texel[0] + 0.7152f * texel[1] + 0.0722f * texel[2]) / 255.0f;
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
        return (0.2126f * texel[2] + 0.7152f * texel[1] + 0.0722f * texel[0]) / 255.0f;
    case VK_FORMAT_R16G16B16A16_SFLOAT: {
        std::array<u16, 3> h;
        std::memcpy(h.data(), texel, sizeof(h));
        const float y = 0.2126f * HalfToFloat(h[0]) + 0.7152f * HalfToFloat(h[1]) +
                        0.0722f * HalfToFloat(h[2]);
        return std::pow(std::clamp(y / 12.5f, 0.0f, 1.0f), 1.0f / 2.4f);
    }
    default:
        return std::nullopt;
    }
}
} // namespace

void PresentManager::RecordLumaProbe(Frame* frame, vk::CommandBuffer cmdbuf) {
    frame->luma_seq = 0;
    if (luma_log == nullptr || frame->width == 0 || frame->height == 0) {
        return;
    }
    if (!frame->luma_buffer) {
        frame->luma_buffer =
            CreateWrappedBuffer(memory_allocator, LumaCells * LumaStride, MemoryUsage::Download);
    }
    std::array<VkBufferImageCopy, LumaCells> regions;
    for (u32 gy = 0; gy < LumaGridH; ++gy) {
        for (u32 gx = 0; gx < LumaGridW; ++gx) {
            const u32 cell = gy * LumaGridW + gx;
            regions[cell] = VkBufferImageCopy{
                .bufferOffset = cell * LumaStride,
                .bufferRowLength = 0,
                .bufferImageHeight = 0,
                .imageSubresource{
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .mipLevel = 0,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
                .imageOffset{
                    .x = static_cast<s32>((2 * gx + 1) * frame->width / (2 * LumaGridW)),
                    .y = static_cast<s32>((2 * gy + 1) * frame->height / (2 * LumaGridH)),
                    .z = 0,
                },
                .imageExtent{1, 1, 1},
            };
        }
    }
    cmdbuf.CopyImageToBuffer(*frame->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             *frame->luma_buffer, regions);
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                           VkMemoryBarrier{
                               .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                               .pNext = nullptr,
                               .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                               .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
                           });
    frame->luma_seq = present_seq;
    frame->luma_composite_ns = frame->composite_ns;
    frame->luma_format = frame->image_format;
}

void PresentManager::WriteLumaProbe(Frame* frame) {
    if (luma_log == nullptr || frame->luma_seq == 0 || !frame->luma_buffer) {
        return;
    }
    const u64 seq = std::exchange(frame->luma_seq, 0);
    frame->luma_buffer.Invalidate();
    const auto bytes = frame->luma_buffer.Mapped();
    std::array<char, LumaCells * 2 + 1> cells{};
    static constexpr char Hex[] = "0123456789abcdef";
    float sum = 0.0f;
    for (u32 cell = 0; cell < LumaCells; ++cell) {
        const auto luma = CellLuma(frame->luma_format, bytes.data() + cell * LumaStride);
        if (!luma) {
            static bool reported = false;
            if (!std::exchange(reported, true)) {
                LOG_WARNING(Render_Vulkan, "EDEN_NX2_LUMA_LOG: format {} not decoded",
                            static_cast<int>(frame->luma_format));
            }
            return;
        }
        const float value = std::clamp(*luma, 0.0f, 1.0f);
        sum += value;
        const u32 q = static_cast<u32>(value * 255.0f + 0.5f);
        cells[cell * 2] = Hex[q >> 4];
        cells[cell * 2 + 1] = Hex[q & 0xf];
    }
    std::fprintf(luma_log, "%llu,%lld,%d,%.4f,%s\n", static_cast<unsigned long long>(seq),
                 static_cast<long long>(frame->luma_composite_ns),
                 static_cast<int>(frame->luma_format), sum / LumaCells, cells.data());
}

Frame* PresentManager::GetRenderFrame() {

    VideoCommon::Nx2Profile::Scope scope{VideoCommon::Nx2Profile::Zone::PresentWait};
    // Wait for free presentation frames
    const auto waiting = std::chrono::steady_clock::now();
    std::unique_lock lock{free_mutex};
    free_cv.wait(lock, [this] { return !free_queue.empty(); });

    // Take the frame from the queue
    Frame* frame = free_queue.front();
    free_queue.pop_front();

    // Wait for the presentation to be finished so all frame resources are free
    frame->present_done.Wait();
    if (present_log) {
        // The log thread may still wait on the fence reset below.
        present_log->WaitFrame(frame->index);
    }
    blocked_time.fetch_add((std::chrono::steady_clock::now() - waiting).count(),
                           std::memory_order_relaxed);
    WriteLumaProbe(frame);
    frame->present_done.Reset();
    frame->color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    frame->present_spacing = {};
    frame->game_frame_presents = 1;
#ifdef EGLANTINE_STREAMLINE
    frame->frame_gen = false;
#endif

    return frame;
}

void PresentManager::Present(Frame* frame) {
    if (!use_present_thread && Settings::values.frame_gen.GetValue()) {
        // Frame generation was turned on from the status bar while a game runs. Earlier frames
        // were presented here, so none are in flight.
        StartPresentThread();
    }
    if (use_present_thread) {
        scheduler.Record([this, frame](vk::CommandBuffer) {
            std::unique_lock lock{queue_mutex};
            present_queue.push_back(frame);
            frame_cv.notify_one();
        });
    } else {
        {
            VideoCommon::Nx2Profile::Scope scope{VideoCommon::Nx2Profile::Zone::PresentWait};
            scheduler.WaitWorker();
        }
        CopyToSwapchain(frame);
        free_queue.push_back(frame);
    }
}

size_t PresentManager::MaxExtraFrames() const {
    return image_count - 1;
}

size_t PresentManager::FreeFrames() {
    std::scoped_lock lock{free_mutex};
    return free_queue.size();
}

bool PresentManager::NeedsStorage(const Frame* frame, bool required) const {
    return required && frame->storage_capable && !frame->storage_view;
}

VkFormat PresentManager::GetFrameImageFormat(VkFormat image_view_format) const {
    if (image_view_format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ||
        image_view_format == VK_FORMAT_A2R10G10B10_UNORM_PACK32 || // Ocarina HDR's alternative
        image_view_format == VK_FORMAT_R16G16B16A16_SFLOAT) {
        return image_view_format;
    }
    // Render SDR through a UNORM view, but preserve the surface's transfer encoding for blits.
    return swapchain.GetSdrImageFormat();
}

void PresentManager::RecreateFrame(Frame* frame, u32 width, u32 height, VkFormat image_view_format,
                                   VkRenderPass rd, bool storage) {
    auto& dld = device.GetLogical();

    frame->width = width;
    frame->height = height;
    frame->format = image_view_format;
    frame->image_format = GetFrameImageFormat(image_view_format);
    frame->storage_capable = CanStoreToFrame(device.GetPhysical(), frame->image_format);

    const bool with_storage = storage && frame->storage_capable;
    VkImageUsageFlags storage_usage = 0;
    if (with_storage) {
        storage_usage = VK_IMAGE_USAGE_STORAGE_BIT;
    }

    frame->image = memory_allocator.CreateImage({
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = frame->image_format,
        .extent =
            {
                .width = width,
                .height = height,
                .depth = 1,
            },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | storage_usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    });

    frame->image_view = dld.CreateImageView({
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .image = *frame->image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = image_view_format,
        .components =
            {
                .r = VK_COMPONENT_SWIZZLE_IDENTITY,
                .g = VK_COMPONENT_SWIZZLE_IDENTITY,
                .b = VK_COMPONENT_SWIZZLE_IDENTITY,
                .a = VK_COMPONENT_SWIZZLE_IDENTITY,
            },
        .subresourceRange =
            {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
    });

    frame->storage_view = vk::ImageView{};
    if (with_storage) {
        frame->storage_view = dld.CreateImageView({
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .image = *frame->image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = frame->image_format,
            .components =
                {
                    .r = VK_COMPONENT_SWIZZLE_IDENTITY,
                    .g = VK_COMPONENT_SWIZZLE_IDENTITY,
                    .b = VK_COMPONENT_SWIZZLE_IDENTITY,
                    .a = VK_COMPONENT_SWIZZLE_IDENTITY,
                },
            .subresourceRange =
                {
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
        });
    }

    const VkImageView image_view{*frame->image_view};
    frame->framebuffer = dld.CreateFramebuffer({
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .renderPass = rd,
        .attachmentCount = 1,
        .pAttachments = &image_view,
        .width = width,
        .height = height,
        .layers = 1,
    });
}

void PresentManager::WaitPresent() {
    if (!use_present_thread) {
        return;
    }

    // Wait for the present queue to be empty
    {
        std::unique_lock queue_lock{queue_mutex};
        frame_cv.wait(queue_lock, [this] { return present_queue.empty(); });
    }

    // The above condition will be satisfied when the last frame is taken from the queue.
    // To ensure that frame has been presented as well take hold of the swapchain
    // mutex.
    std::scoped_lock swapchain_lock{swapchain_mutex};
}

void PresentManager::PresentThread(std::stop_token token) {
    Common::SetCurrentThreadName("VulkanPresent");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
    Common::SetCurrentThreadToPerformanceCores();
    while (!token.stop_requested()) {
        std::unique_lock lock{queue_mutex};
        // Wait for presentation frames
        frame_cv.wait(lock, token, [this] { return !present_queue.empty(); });
        if (!token.stop_requested()) {
            // Take the frame and notify anyone waiting
            Frame* frame = present_queue.front();
            present_queue.pop_front();
            frame_cv.notify_one();

            // By exchanging the lock ownership we take the swapchain lock
            // before the queue lock goes out of scope. This way the swapchain
            // lock in WaitPresent is guaranteed to occur after here.
            void(std::exchange(lock, std::unique_lock{swapchain_mutex}));
            const auto ready = std::chrono::steady_clock::now();
            // The spacing counts from when this present was due, not from when it returned. A
            // present that waits for vblank has already spent part of the spacing; counting it
            // again cost each generated frame an extra refresh, which lengthened the measured
            // frame interval and with it the spacing, until the game ran at a fraction of its
            // speed (#1772).
            const auto start = (std::max)(next_present, ready);
            SleepUntil(start);
            CopyToSwapchain(frame);
            next_present = start + frame->present_spacing;
            if (Common::DkbFrameTrace::Enabled()) {
                const auto presented = std::chrono::steady_clock::now();
                LogPacing(frame, presented - ready, presented);
            }

            // Free the frame for reuse
            std::scoped_lock fl{free_mutex};
            free_queue.push_back(frame);
            free_cv.notify_one();
        }
    }
}

void PresentManager::UpdateHdrMetadata() {
    // The values the guest was told it renders for (nx2:vi2 QueryDisplayHdrStatus).
    auto& monitor = Common::DisplayHdrMonitor::Instance();
    monitor.Watch(render_window.GetWindowInfo().render_surface);
    hdr_metadata_generation = monitor.Generation();
    if (OcarinaHdr::SwapchainHdr()) {
        // Ocarina HDR's frames go out without mastering metadata, as before #1326: its peak isn't
        // the one the guest was told.
        return;
    }
    const auto output = Common::ResolveHdrOutput(monitor.Current(), Settings::HdrMode::On,
                                                 Settings::values.hdr_peak_luminance.GetValue(),
                                                 Settings::values.hdr_reference_white.GetValue());
    swapchain.SetHdrMetadata(output.peak_luminance, output.reference_white);
}

// Returns false after discarding a deferred or incompatible frame; creation exceptions propagate.
bool PresentManager::RecreateSwapchain(Frame* frame) {
#ifdef EGLANTINE_STREAMLINE
    Streamline::FrameGenSuspend();
#endif
    if (swapchain.Create(*surface, frame->width, frame->height, frame->format,
                         frame->color_space)) {
        SetImageCount();
        if (frame->color_space == VK_COLOR_SPACE_HDR10_ST2084_EXT) {
            UpdateHdrMetadata();
        }
        ConfigureTransfer(frame);
        if (transfer_mode != TransferMode::Unsupported) {
            return true;
        }
    }
    DiscardFrame(frame);
    return false;
}

void PresentManager::ConfigureTransfer(const Frame* frame) {
    transfer_source_format = frame->image_format;
    transfer_mode = TransferMode::Unsupported;
    if (frame->image_format == GetFrameImageFormat(frame->format)) {
        if (CanBlitToSwapchain(device.GetPhysical(), swapchain.GetImageFormat()) &&
            (device.GetPhysical().GetFormatProperties(frame->image_format).optimalTilingFeatures &
             VK_FORMAT_FEATURE_BLIT_SRC_BIT) != 0) {
            transfer_mode = TransferMode::Blit;
        } else if (frame->image_format == swapchain.GetImageFormat()) {
            transfer_mode = TransferMode::Copy;
        }
    }
}

void PresentManager::SetImageCount() {
    // We cannot have more than 7 images in flight at any given time.
    // FRAMES_IN_FLIGHT is 8, and the cache TICKS_TO_DESTROY is 8.
    // Mali drivers will give us 6.
#ifdef HAS_LSFG
    const size_t generations = Settings::FrameGenMaxGenerations();
    const size_t queued_composites = Settings::values.frame_gen_queue_target.GetValue() + 1;
    // One frame more than the presents of the queued composites, for the next game frame
    // (GenerationsWithoutWaiting).
    image_count =
        std::clamp<size_t>((generations + 1) * queued_composites + 1, swapchain.GetImageCount(),
                           MAX_FRAMES_IN_FLIGHT);
#else
    image_count = std::min<size_t>(swapchain.GetImageCount(), MAX_FRAMES_IN_FLIGHT);
#endif
    swapchain_image_count = swapchain.GetImageCount();
    swapchain_image_format = swapchain.GetImageFormat();
}

void PresentManager::DiscardFrame(Frame* frame) {
    static constexpr VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    const VkSemaphore render_ready = *frame->render_ready;
    const VkSubmitInfo submit_info{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 1U,
        .pWaitSemaphores = &render_ready,
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 0U,
        .pCommandBuffers = nullptr,
        .signalSemaphoreCount = 0U,
        .pSignalSemaphores = nullptr,
    };

    std::scoped_lock submit_lock{scheduler.submit_mutex};
    void(device.GetGraphicsQueue().Submit(submit_info, *frame->present_done));
}

void PresentManager::CopyToSwapchain(Frame* frame) {
#ifdef EGLANTINE_STREAMLINE
    SCOPE_EXIT {
        if (frame->frame_gen) {
            Streamline::FrameGenClosePresent(frame->frame_gen_frame.index);
        }
    };
#endif
    Nx2Stats::Frame();
    bool requires_recreation = false;

    for (u32 attempt = 0; attempt < MAX_PRESENT_ATTEMPTS; ++attempt) {
        const auto began = std::chrono::steady_clock::now();
        try {
            // Recreate surface and swapchain if needed.
            if (requires_recreation) {
#ifdef __ANDROID__
                surface = CreateSurface(instance, render_window.GetWindowInfo());
#endif
                if (!RecreateSwapchain(frame)) {
                    return;
                }
            }

            // Draw to swapchain.
            return CopyToSwapchainImpl(frame);
        } catch (const vk::Exception& except) {
            const VkResult result = except.GetResult();
            if (result != VK_ERROR_SURFACE_LOST_KHR && result != VK_INCOMPLETE &&
                result != VK_ERROR_OUT_OF_DATE_KHR && result != VK_ERROR_NATIVE_WINDOW_IN_USE_KHR) {
                throw;
            }

            swapchain.ReportRecovery(result, "present", std::chrono::steady_clock::now() - began);
            requires_recreation = true;
        }
    }

    DiscardFrame(frame);
}

void PresentManager::CopyToSwapchainImpl(Frame* frame) {
    // The host's display starts the game's frames only while a session asks for it (a game whose
    // frame rate is unlocked), and not with frame generation, which spaces its own presents. The
    // swapchain is made with present ids the first time that happens, not before.
    const bool host_vsync = present_wait && !Settings::values.frame_gen.GetValue() &&
                            VideoCore::HostVsync::Active();
    swapchain.RequestPresentIds(host_vsync);

    // Recreate for size changes, SDR/HDR10/scRGB transitions, or a suboptimal swapchain.
    const bool is_suboptimal = swapchain.NeedsRecreation() || swapchain.IsOutDated();
    const bool surface_changed = swapchain.SurfaceExtentChanged();
    const bool size_changed =
        swapchain.GetWidth() != frame->width || swapchain.GetHeight() != frame->height;
    const bool format_changed = swapchain.GetRequestedFormat() != frame->format;
    const bool color_space_changed = swapchain.GetRequestedColorSpace() != frame->color_space;
    if (is_suboptimal || surface_changed || size_changed || format_changed ||
        color_space_changed) {
        const VkExtent2D old_extent = swapchain.GetExtent();
        if (!RecreateSwapchain(frame)) {
            return;
        }
        if (surface_changed) {
            const VkExtent2D new_extent = swapchain.GetExtent();
            LOG_WARNING(Render_Vulkan,
                        "The surface changed size under a {}x{} swapchain, recreated it at {}x{}",
                        old_extent.width, old_extent.height, new_extent.width, new_extent.height);
        }
    } else if (frame->color_space == VK_COLOR_SPACE_HDR10_ST2084_EXT &&
               Common::DisplayHdrMonitor::Instance().Generation() != hdr_metadata_generation) {
        // A new calibration or peak while HDR stays on: the game tone maps to the new peak.
        UpdateHdrMetadata();
    }

    // Queued SDR frames can retain an older underlying format after surface recreation.
    if (transfer_source_format != frame->image_format) {
        ConfigureTransfer(frame);
    }
    if (transfer_mode == TransferMode::Unsupported) {
        DiscardFrame(frame);
        return;
    }
    if (!swapchain.IsCreated()) {
        DiscardFrame(frame);
        return;
    }

    if (host_vsync) {
        WaitForDisplay();
    }
    // Bounded like CopyToSwapchain: a surface that keeps going out of date (or an acquire that
    // keeps timing out) must not hold this frame for ever. The swapchain stays marked outdated,
    // so the next frame recreates it again (RomainROCH, #2626).
    u32 acquire_attempts = 0;
    while (swapchain.AcquireNextImage(!use_present_thread, frame->game_frame_presents)) {
        if (++acquire_attempts >= MAX_PRESENT_ATTEMPTS) {
            DiscardFrame(frame);
            return;
        }
        if (!RecreateSwapchain(frame)) {
            return;
        }
    }

    const vk::CommandBuffer cmdbuf{frame->cmdbuf};
    cmdbuf.Begin({
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = nullptr,
    });

    const VkImage image{swapchain.CurrentImage()};
    const VkExtent2D extent = swapchain.GetExtent();
    const std::array pre_barriers{
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        },
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = *frame->image,
            .subresourceRange{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        },
    };
    const std::array post_barriers{
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        },
        VkImageMemoryBarrier{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = *frame->image,
            .subresourceRange{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        },
    };

    cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER, VK_PIPELINE_STAGE_TRANSFER_BIT, {},
                           {}, {}, pre_barriers);
    RecordLumaProbe(frame, cmdbuf);

    if (transfer_mode == TransferMode::Blit) {
        cmdbuf.BlitImage(*frame->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         MakeImageBlit(frame->width, frame->height, extent.width, extent.height),
                         VK_FILTER_LINEAR);
    } else {
        cmdbuf.CopyImage(*frame->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         MakeImageCopy(frame->width, frame->height, extent.width, extent.height));
    }

    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, {},
                           {}, {}, post_barriers);

    cmdbuf.End();

    const VkSemaphore present_semaphore = swapchain.CurrentPresentSemaphore();
    const VkSemaphore render_semaphore = swapchain.CurrentRenderSemaphore();
    const std::array wait_semaphores = {present_semaphore, *frame->render_ready};

    static constexpr std::array<VkPipelineStageFlags, 2> wait_stage_masks{
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
    };

    const VkSubmitInfo submit_info{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 2U,
        .pWaitSemaphores = wait_semaphores.data(),
        .pWaitDstStageMask = wait_stage_masks.data(),
        .commandBufferCount = 1,
        .pCommandBuffers = cmdbuf.address(),
        .signalSemaphoreCount = 1U,
        .pSignalSemaphores = &render_semaphore,
    };

    // Submit the image copy/blit to the swapchain
    {
        const Swapchain::WaitScope waiting{swapchain, "swapchain copy submit",
                                           swapchain.GetImageIndex(), scheduler.CurrentTick()};
        std::scoped_lock submit_lock{scheduler.submit_mutex};
        switch (const VkResult result =
                    device.GetGraphicsQueue().Submit(submit_info, *frame->present_done)) {
        case VK_SUCCESS:
            break;
        case VK_ERROR_DEVICE_LOST:
            device.ReportLoss();
        default:
            vk::Check(result);
            break;
        }
    }

    // Present
#ifdef EGLANTINE_STREAMLINE
    if (frame->frame_gen) {
        Streamline::FrameGenBeforePresent({
            .frame = frame->frame_gen_frame,
            .guest_rect = frame->guest_rect,
            .frame_extent = {frame->width, frame->height},
            .swapchain_extent = extent,
            .swapchain_format = swapchain.GetImageFormat(),
            .swapchain_images = static_cast<u32>(swapchain.GetImageCount()),
        });
    }
#endif
    Nx2PresentLog::Record log_record{
        .seq = present_seq++,
        .frame_index = frame->index,
        .composite_ns = frame->composite_ns,
    };
    if (Tegra::Nx2Pace::HoldsPresents()) {
        // EDEN_NX2_PACE: release on the grid once the copy is done (the earliest the compositor
        // can show the frame), so a frame that finished early waits here, not on the display.
        const auto& pace = Tegra::Nx2Pace::Get();
        frame->present_done.Wait();
        const auto ready = std::chrono::steady_clock::now();
        const s64 interval = Tegra::Nx2Pace::IntervalNs();
        const auto slot =
            pace_grid.Next(ready, interval, pace.decay_ns, pace.max_hold_ns, pace.margin_ns);
        SleepUntil(slot.release);
        const auto ns = [](std::chrono::steady_clock::time_point t) {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch())
                .count();
        };
        log_record.ready_ns = ns(ready);
        log_record.release_ns = ns(slot.release);
        log_record.interval_ns = interval;
        log_record.late = slot.late;
    }
    log_record.call_ns = present_log ? Nx2PresentLog::Now() : 0;
    PresentRecord record{
        .generation = swapchain.Generation(),
        .id = host_vsync && swapchain.WaitsForDisplay() ? ++last_present_id : 0,
    };
    record.accepted = swapchain.Present(render_semaphore, record.id,
                                        present_log ? static_cast<u32>(log_record.seq) : 0);
    if (present_log) {
        log_record.return_ns = Nx2PresentLog::Now();
        log_record.fence = *frame->present_done;
        log_record.present_id = record.id;
        present_log->Push(log_record);
        swapchain.CollectPastTimings([this](const VkPastPresentationTimingGOOGLE& timing) {
            present_log->PushTiming({
                .present_id = timing.presentID,
                .desired = timing.desiredPresentTime,
                .actual = timing.actualPresentTime,
                .earliest = timing.earliestPresentTime,
                .margin = timing.presentMargin,
            });
        });
    }
#ifdef EGLANTINE_STREAMLINE
    if (frame->frame_gen) {
        Streamline::FrameGenAfterPresent(frame->frame_gen_frame.index);
    }
#endif
    if (record.id == 0) {
        return;
    }
    {
        std::scoped_lock lock{wait_mutex};
        wait_queue.push_back(record);
    }
    wait_cv.notify_one();
}

void PresentManager::WaitForDisplay() {
    if (last_present_id < 2 || !swapchain.WaitsForDisplay() ||
        display_silent.load(std::memory_order_acquire)) {
        return;
    }
    // Long enough for any refresh rate, short enough that a window that shows nothing does not
    // stall presentation.
    constexpr std::chrono::milliseconds Timeout{100};
    const u64 target = last_present_id - 1;
    {
        std::unique_lock lock{shown_mutex};
        if (!shown_cv.wait_for(lock, Timeout, [this, target] {
                return completed_present_id.load(std::memory_order_acquire) >= target;
            })) {
            display_silent.store(true, std::memory_order_release);
            return;
        }
    }
    if (shown_present_id.load(std::memory_order_acquire) < target) {
        return;
    }
    // The present before the last is on screen: the game may start its next frame, once the FPS
    // limit allows it. This thread holds its next present until then on purpose: the game has
    // nothing new to show before that start, and the frame after it is acquired right behind it.
    const auto start = VideoCore::HostVsync::NextStart(std::chrono::steady_clock::now());
    if (!start) {
        return;
    }
    WaitUntil(*start);
    VideoCore::HostVsync::StartFrame();
}

void PresentManager::PresentWaitThread(std::stop_token token) {
    Common::SetCurrentThreadName("VulkanPresentWait");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
    // Vulkan allows no acquire or present on a swapchain during a present wait, so the swapchain
    // locks them out for each wait: short waits, which an acquire or a present gets in between
    // (it waits 1 ms at most), until the present is shown or counts as not shown.
    constexpr u64 WaitSliceNs = 1'000'000;
    constexpr std::chrono::milliseconds WaitLimit{100};
    while (!token.stop_requested()) {
        PresentRecord record{};
        {
            std::unique_lock lock{wait_mutex};
            if (!wait_cv.wait(lock, token, [this] { return !wait_queue.empty(); })) {
                break;
            }
            record = wait_queue.front();
            wait_queue.pop_front();
            // While the display shows nothing, only the newest present is worth waiting for.
            if (display_silent.load(std::memory_order_acquire) && !wait_queue.empty()) {
                continue;
            }
        }
        // Only the id of an accepted present can be waited for. One the driver refused (an
        // out of date swapchain) went through the queue in order and counts as gone.
        const auto began = std::chrono::steady_clock::now();
        VkResult result = record.accepted ? VK_TIMEOUT : VK_ERROR_OUT_OF_DATE_KHR;
        while (result == VK_TIMEOUT && !token.stop_requested() &&
               std::chrono::steady_clock::now() - began < WaitLimit) {
            result = swapchain.WaitForPresent(record.generation, record.id, WaitSliceNs);
        }
        // A present to a swapchain that is gone (VK_ERROR_OUT_OF_DATE_KHR), or that the driver
        // refused, holds nothing back: the game's next frame starts as after a shown one, without
        // a pause at each recreation.
        const bool shown = result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR;
        const bool gone = result == VK_ERROR_OUT_OF_DATE_KHR;
        {
            std::scoped_lock lock{shown_mutex};
            completed_present_id.store(record.id, std::memory_order_release);
            if (shown || gone) {
                shown_present_id.store(record.id, std::memory_order_release);
            }
            if (shown && present_log) {
                present_log->PushShown(record.id, Nx2PresentLog::Now());
            }
            if (shown) {
                display_silent.store(false, std::memory_order_release);
            } else if (!gone) {
                // Not shown in time, or no present waits (a driver that ignored the timeout).
                display_silent.store(true, std::memory_order_release);
            }
        }
        shown_cv.notify_all();
    }
}

} // namespace Vulkan
