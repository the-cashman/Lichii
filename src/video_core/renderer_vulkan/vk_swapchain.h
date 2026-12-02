// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "common/settings_enums.h"
#include "video_core/renderer_vulkan/vk_present_recovery.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Layout {
struct FramebufferLayout;
}

namespace Vulkan {

class Device;
class Scheduler;

/// The HDR swapchain pair the surface lists: the preferred encoding, else the other one, else
/// nullopt (present SDR).
std::optional<VkSurfaceFormatKHR> ChooseHdrSurfaceFormat(
    std::span<const VkSurfaceFormatKHR> formats, Settings::HdrSwapchain preferred);

class Swapchain {
public:
    /// Creates the initial swapchain in the requested format (SDR unless HDR output is active).
    /// Throws on startup failure rather than constructing an unusable presenter.
    explicit Swapchain(
        VkSurfaceKHR_T* surface,
        const Device& device,
        Scheduler& scheduler,
        u32 width,
        u32 height,
        VkSurfaceFormatKHR requested = {VK_FORMAT_B8G8R8A8_UNORM,
                                        VK_COLOR_SPACE_SRGB_NONLINEAR_KHR});
    ~Swapchain();

    /// Creates (or recreates) the swapchain; returns false when deferred for zero extent.
    bool Create(
        VkSurfaceKHR_T* surface,
        u32 width,
        u32 height,
        VkFormat requested_format = VK_FORMAT_B8G8R8A8_UNORM,
        VkColorSpaceKHR requested_color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR);

    /// Acquires the next image in the swapchain, waits ACQUIRE_TIMEOUT_NS at most. Returns true
    /// when no image was acquired (out of date, or the wait timed out) and the swapchain has to be
    /// recreated first.
    /// `may_flush`: false on the async present thread (see Scheduler::Wait).
    /// `game_frame_presents`: how many presents show this game frame, its generated frames
    /// included; Frame Pacing Mode targets game frames.
    bool AcquireNextImage(bool may_flush = true, u32 game_frame_presents = 1);

    /// The surface reports another size than the swapchain has (a display that changed under it).
    bool SurfaceExtentChanged() const;

    /// Logs the first failure of a recovery (once per event, with its VkResult and how long the
    /// failed call took); Present logs the end of the event.
    void ReportRecovery(VkResult result, std::string_view what,
                        std::chrono::steady_clock::duration took);

    /// Marks a wait of the present path for the watchdog, which logs it once when it passes
    /// WAIT_STALL_THRESHOLD and once when it ends. Nothing about the wait changes.
    class WaitScope {
    public:
        WaitScope(Swapchain& swapchain_, const char* what, u64 index, u64 tick)
            : swapchain{swapchain_} {
            swapchain.BeginWait(what, index, tick);
        }
        ~WaitScope() {
            swapchain.EndWait();
        }
        WaitScope(const WaitScope&) = delete;
        WaitScope& operator=(const WaitScope&) = delete;

    private:
        Swapchain& swapchain;
    };

    /// Presents the rendered image to the swapchain. A non-zero `present_id` is chained as the
    /// present's id when the swapchain has ids (HasPresentIds). Returns whether the present was
    /// accepted (VK_SUCCESS or VK_SUBOPTIMAL_KHR): only then can its id be waited for.
    /// `timing_id`: non-zero tags the present for VK_GOOGLE_display_timing (present log).
    bool Present(VkSemaphore render_semaphore, u64 present_id = 0, u32 timing_id = 0);

    /// Asks for presents that carry ids and can be waited for. A swapchain made without them is
    /// recreated for it once (NeedsRecreation); nothing is recreated to drop them.
    void RequestPresentIds(bool requested) {
        present_ids_requested = requested;
    }

    /// Presents of this swapchain carry ids and can be waited for (VK_KHR_present_id2 and
    /// VK_KHR_present_wait2 where the surface supports them, else the first versions).
    bool HasPresentIds() const {
        return present_ids;
    }

    /// A present waits in the swapchain's queue for the display (every mode but MAILBOX, which
    /// replaces the waiting present), so the presenter can hold the next one until it is shown.
    bool WaitsForDisplay() const {
        return present_ids && present_mode != VK_PRESENT_MODE_MAILBOX_KHR;
    }

    /// vkWaitForPresentKHR (or vkWaitForPresent2KHR) on the swapchain of `generation`, for the
    /// present wait thread. Vulkan allows no other use of a swapchain during that wait, so it
    /// holds the lock AcquireNextImage, Present and Create take: keep `timeout_ns` short (they
    /// wait for it to end) and call again after VK_TIMEOUT. VK_ERROR_OUT_OF_DATE_KHR once that
    /// swapchain is gone.
    VkResult WaitForPresent(u64 generation, u64 present_id, u64 timeout_ns);

    /// Changes each time the swapchain is destroyed (present ids are per swapchain).
    u64 Generation() const {
        return generation.load(std::memory_order_acquire);
    }

    /// Hands the compositor's times of finished presents (VK_GOOGLE_display_timing, when the
    /// device has it) to `sink`. Called after Present on the presenting thread.
    template <typename Sink>
    void CollectPastTimings(Sink&& sink) {
        if (!past_timing_fn) {
            return;
        }
        const auto use_lock = LockForUse();
        if (!swapchain) {
            return;
        }
        u32 count = 0;
        if (past_timing_fn(device_handle, *swapchain, &count, nullptr) != VK_SUCCESS || count == 0) {
            return;
        }
        past_timings.resize(count);
        if (past_timing_fn(device_handle, *swapchain, &count, past_timings.data()) < 0) {
            return;
        }
        for (u32 i = 0; i < count; ++i) {
            sink(past_timings[i]);
        }
    }

    /// Returns true when the swapchain needs to be recreated.
    bool NeedsRecreation() const {
        return !swapchain || IsSubOptimal() || NeedsPresentModeUpdate() ||
               (present_ids_requested && !present_ids && !present_ids_refused);
    }

    bool IsCreated() const {
        return static_cast<bool>(swapchain);
    }

    /// Returns true when the swapchain is outdated.
    bool IsOutDated() const {
        return is_outdated;
    }

    /// The next frame recreates the swapchain before acquiring.
    void MarkOutdated() {
        is_outdated = true;
    }

    /// A present after its frame's copy was submitted found the surface lost: the next frame
    /// recreates the surface and the swapchain first.
    void MarkSurfaceLost() {
        surface_lost = true;
        is_outdated = true;
    }

    /// Whether the next frame has to recreate the surface first; clears the request.
    bool TakeSurfaceLost() {
        return std::exchange(surface_lost, false);
    }

    /// Returns true when the swapchain is suboptimal.
    bool IsSubOptimal() const {
        return is_suboptimal;
    }

    VkExtent2D GetSize() const {
        return extent;
    }

    std::size_t GetImageCount() const {
        return image_count;
    }

    std::size_t GetImageIndex() const {
        return image_index;
    }

    std::size_t GetFrameIndex() const {
        return frame_index;
    }

    VkImage GetImageIndex(std::size_t index) const {
        return images[index];
    }

    VkImage CurrentImage() const {
        return images[image_index];
    }

    VkFormat GetImageViewFormat() const {
        return image_view_format;
    }

    VkFormat GetImageFormat() const {
        return surface_format.format;
    }

    /// Hands the display the HDR10 mastering metadata (VK_EXT_hdr_metadata) of an HDR10 swapchain.
    void SetHdrMetadata(u16 peak_luminance, u16 reference_white) const;

    /// Returns the cached SDR surface format, including while an HDR swapchain is active.
    VkFormat GetSdrImageFormat() const {
        return sdr_image_format.load();
    }

    /// Returns the producer format requested by the latest creation attempt.
    VkFormat GetRequestedFormat() const {
        return requested_format;
    }

    VkColorSpaceKHR GetRequestedColorSpace() const {
        return requested_color_space;
    }

    VkSemaphore CurrentPresentSemaphore() const {
        return *present_semaphores[frame_index];
    }

    VkSemaphore CurrentRenderSemaphore() const {
        return *render_semaphores[image_index];
    }

    u32 GetWidth() const {
        return width;
    }

    u32 GetHeight() const {
        return height;
    }

    VkExtent2D GetExtent() const {
        return extent;
    }

private:
    PFN_vkGetPastPresentationTimingGOOGLE past_timing_fn{};
    VkDevice device_handle{};
    std::vector<VkPastPresentationTimingGOOGLE> past_timings;

    void CreateSwapchain(const VkSurfaceCapabilitiesKHR& capabilities);
    void CreateSemaphores();
    void CreateImageViews();

    void Destroy();

    bool NeedsPresentModeUpdate() const;

    void BeginWait(const char* what, u64 index, u64 tick);
    void EndWait();
    void WatchWaits(std::stop_token token);

    /// Locks the swapchain for an acquire, a present or its recreation, ahead of the present wait
    /// thread (WaitForPresent).
    [[nodiscard]] std::unique_lock<std::mutex> LockForUse();

    /// The surface takes VK_KHR_present_id2 ids and VK_KHR_present_wait2 waits.
    bool SurfaceSupportsPresentWait2() const;

    VkSurfaceKHR_T* surface;

    const Device& device;
    Scheduler& scheduler;

    vk::SwapchainKHR swapchain;

    std::size_t image_count{};
    std::vector<VkImage> images;
    std::vector<u64> resource_ticks;
    std::vector<vk::Semaphore> present_semaphores;
    std::vector<vk::Semaphore> render_semaphores;

    u32 width;
    u32 height;

    u32 image_index{};
    u32 frame_index{};

    VkFormat image_view_format{};
    VkExtent2D extent{};
    VkPresentModeKHR present_mode{};
    VkSurfaceFormatKHR surface_format{};
    std::atomic<VkFormat> sdr_image_format{VK_FORMAT_B8G8R8A8_UNORM};
    VkFormat requested_format{VK_FORMAT_B8G8R8A8_UNORM};
    VkColorSpaceKHR requested_color_space{VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    bool has_imm{false};
    bool has_mailbox{false};
    bool has_fifo_relaxed{false};
    bool present_ids_requested{}; ///< RequestPresentIds
    bool present_ids{};           ///< Presents carry ids and can be waited for.
    bool present_ids2{};          ///< Through VK_KHR_present_id2/wait2, not the first versions.
    bool present_ids_refused{};   ///< Requested, but this swapchain can have none.
    bool present_ids2_failed{};   ///< No swapchain could be made with the second versions.
    bool present_wait_stalled{};  ///< A present wait ignored its timeout (guarded by use_mutex).

    bool is_outdated{};
    bool is_suboptimal{};
    bool surface_lost{};

    PresentRecovery recovery;

    /// Held for each use of the swapchain handle that Vulkan wants synchronized: acquires,
    /// presents, present waits and its destruction.
    std::mutex use_mutex;
    std::condition_variable use_cv;
    std::atomic<u32> use_requests{}; ///< Threads in LockForUse; WaitForPresent lets them in first.
    std::atomic<u64> generation{};

    WaitWatch wait_watch;
    std::mutex watchdog_mutex;
    std::condition_variable_any watchdog_cv;
    std::jthread watchdog; ///< Last member: stopped first.
};

} // namespace Vulkan
