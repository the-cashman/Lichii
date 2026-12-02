// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <mutex>
#include <optional>

#include <vulkan/vulkan_core.h>

#include "common/common_types.h"

namespace Vulkan {

/// How long vkAcquireNextImageKHR may block. A display that was torn down or changed (a streamed
/// session ending, a virtual display going away) can leave an acquire with an infinite timeout
/// waiting for ever on some drivers; the presenter recreates the swapchain instead (#2618).
constexpr u64 ACQUIRE_TIMEOUT_NS = 1'000'000'000;

enum class AcquireAction {
    Present,  ///< An image was acquired (VK_SUBOPTIMAL_KHR still presents, then recreates).
    Recreate, ///< No image: recreate the swapchain and acquire again.
    Throw,    ///< The surface or device is gone for good: raise it.
};

constexpr AcquireAction ClassifyAcquire(VkResult result) {
    switch (result) {
    case VK_SUCCESS:
    case VK_SUBOPTIMAL_KHR:
        return AcquireAction::Present;
    case VK_TIMEOUT:
    case VK_NOT_READY:
    case VK_ERROR_OUT_OF_DATE_KHR:
    case VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT:
        return AcquireAction::Recreate;
    default:
        return AcquireAction::Throw;
    }
}

enum class PresentResult {
    Shown,       ///< VK_SUCCESS or VK_SUBOPTIMAL_KHR: the present id can be waited for.
    OutOfDate,   ///< Refused: recreate the swapchain for the next frame.
    SurfaceLost, ///< Refused: recreate the surface and the swapchain for the next frame.
    NotQueued,   ///< Out of memory: the present may not have been queued at all, leaving its
                 ///< semaphore signalled and its image acquired. Recreate for the next frame.
    Failed,      ///< Anything else: logged, the frame counts as not shown.
};

/// A refused present (OutOfDate, SurfaceLost) still waits on its semaphores, so it leaves no wait
/// behind; an out of memory one may not, and only a new swapchain lets go of what it held.
constexpr PresentResult ClassifyPresent(VkResult result) {
    switch (result) {
    case VK_SUCCESS:
    case VK_SUBOPTIMAL_KHR:
        return PresentResult::Shown;
    case VK_ERROR_OUT_OF_DATE_KHR:
        return PresentResult::OutOfDate;
    case VK_ERROR_SURFACE_LOST_KHR:
        return PresentResult::SurfaceLost;
    case VK_ERROR_OUT_OF_HOST_MEMORY:
    case VK_ERROR_OUT_OF_DEVICE_MEMORY:
        return PresentResult::NotQueued;
    default:
        return PresentResult::Failed;
    }
}

/// Errors the present loop recovers from by recreating the swapchain (or discarding the frame
/// once its attempts run out). Out of memory is one: recreating after an out of memory present
/// can run out again, and the frame is then discarded instead of the error ending the present
/// thread. DiscardFrame itself still raises when the device cannot go idle, when a submit fails
/// for a reason other than out of memory, or when the frame's replacement semaphore and fence
/// cannot be created.
constexpr bool RecoverableAtPresent(VkResult result) {
    switch (result) {
    case VK_ERROR_SURFACE_LOST_KHR:
    case VK_INCOMPLETE:
    case VK_ERROR_OUT_OF_DATE_KHR:
    case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR:
    case VK_ERROR_OUT_OF_HOST_MEMORY:
    case VK_ERROR_OUT_OF_DEVICE_MEMORY:
        return true;
    default:
        return false;
    }
}

/// The swapchain has to be recreated before the next acquire.
constexpr bool RecreateAfterPresent(PresentResult result) {
    return result == PresentResult::OutOfDate || result == PresentResult::SurfaceLost ||
           result == PresentResult::NotQueued;
}

enum class PresentEnd {
    Done,      ///< The attempt returned: its submit (or its own discard) retires the frame.
    Retired,   ///< A recoverable error after the copy was submitted: its fence retires the frame,
               ///< and the next frame recovers the surface.
    Discarded, ///< Every attempt failed before submitting: the caller discards the frame, and
               ///< the next frame recreates the swapchain, since the last attempt may have
               ///< acquired an image (and signalled its semaphore) that nothing presents.
};

/// The next frame recreates the swapchain before acquiring.
constexpr bool RecreateAfterEnd(PresentEnd end) {
    return end != PresentEnd::Done;
}

/// Runs one frame's present attempts. `attempt(recreate, submitted)` recreates first when asked,
/// then copies and presents, and sets `submitted` once the copy is queued. A recoverable error
/// before that retries with recreation. After it, the submit has queued the wait on the frame's
/// render_ready semaphore and the signal of its fence: submitting or discarding the frame again
/// would wait on a semaphore nothing signals, so the frame ends there.
template <typename Exception, typename Attempt, typename Recoverable, typename OnRecover>
PresentEnd RunPresentAttempts(u32 max_attempts, bool recreate_first, Attempt&& attempt,
                              Recoverable&& recoverable, OnRecover&& on_recover) {
    bool recreate = recreate_first;
    for (u32 i = 0; i < max_attempts; ++i) {
        bool submitted = false;
        try {
            attempt(recreate, submitted);
            return PresentEnd::Done;
        } catch (const Exception& exception) {
            if (!recoverable(exception)) {
                throw;
            }
            on_recover(exception);
            if (submitted) {
                return PresentEnd::Retired;
            }
            recreate = true;
        }
    }
    return PresentEnd::Discarded;
}

/// True when the surface reports a size other than the swapchain's. An undefined current extent
/// (0xFFFFFFFF, the surface follows the swapchain) never counts as a change.
constexpr bool SurfaceExtentChanged(VkExtent2D surface_extent, VkExtent2D swapchain_extent) {
    constexpr u32 undefined = 0xFFFFFFFFu;
    if (surface_extent.width == undefined || surface_extent.height == undefined) {
        return false;
    }
    return surface_extent.width != swapchain_extent.width ||
           surface_extent.height != swapchain_extent.height;
}

/// Groups the failures of one recovery into a single event, so each is logged once at its start
/// and once when presenting works again, however many frames it takes.
class PresentRecovery {
public:
    using Clock = std::chrono::steady_clock;

    struct Recovered {
        VkResult first_result;
        u32 failures;
        std::chrono::milliseconds duration;
    };

    /// Counts a failure. True for the first of an event: the caller logs it.
    bool Fail(VkResult result, Clock::time_point now) {
        ++failures;
        if (active) {
            return false;
        }
        active = true;
        first_result = result;
        began = now;
        return true;
    }

    /// A present went through: the summary of the event it ends, if there was one.
    std::optional<Recovered> Succeed(Clock::time_point now) {
        if (!active) {
            return std::nullopt;
        }
        const Recovered recovered{
            .first_result = first_result,
            .failures = failures,
            .duration = std::chrono::duration_cast<std::chrono::milliseconds>(now - began),
        };
        active = false;
        failures = 0;
        return recovered;
    }

private:
    bool active{};
    VkResult first_result{VK_SUCCESS};
    u32 failures{};
    Clock::time_point began{};
};

/// A wait on the present path that has run for WAIT_STALL_THRESHOLD or more. Diagnostics only: the
/// wait itself is untouched, a watchdog thread polls and each wait is reported once, and once more
/// when it ends.
constexpr std::chrono::milliseconds WAIT_STALL_THRESHOLD{1000};

class WaitWatch {
public:
    using Clock = std::chrono::steady_clock;

    struct Wait {
        const char* what;
        u64 index;
        u64 tick;
        std::chrono::milliseconds elapsed;
    };

    void Begin(const char* what, u64 index, u64 tick, Clock::time_point now) {
        std::scoped_lock lock{mutex};
        active = true;
        reported = false;
        current = {what, index, tick, {}};
        began = now;
    }

    /// The wait in progress once it has run for `threshold`, the first time only.
    std::optional<Wait> Poll(Clock::time_point now, std::chrono::milliseconds threshold) {
        std::scoped_lock lock{mutex};
        if (!active || reported || now - began < threshold) {
            return std::nullopt;
        }
        reported = true;
        return Snapshot(now);
    }

    /// Ends the wait. The wait if it had been reported, with its total time.
    std::optional<Wait> End(Clock::time_point now) {
        std::scoped_lock lock{mutex};
        const bool was_reported = active && reported;
        active = false;
        reported = false;
        if (!was_reported) {
            return std::nullopt;
        }
        return Snapshot(now);
    }

private:
    Wait Snapshot(Clock::time_point now) const {
        Wait wait = current;
        wait.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - began);
        return wait;
    }

    std::mutex mutex;
    bool active{};
    bool reported{};
    Wait current{};
    Clock::time_point began{};
};

} // namespace Vulkan
