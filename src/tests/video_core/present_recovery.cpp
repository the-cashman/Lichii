// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/vk_present_recovery.h"

using namespace std::chrono_literals;
using Vulkan::AcquireAction;
using Vulkan::PresentRecovery;

TEST_CASE("An acquire that gets no image recreates the swapchain", "[video_core][present_recovery]") {
    REQUIRE(Vulkan::ClassifyAcquire(VK_SUCCESS) == AcquireAction::Present);
    REQUIRE(Vulkan::ClassifyAcquire(VK_SUBOPTIMAL_KHR) == AcquireAction::Present);
    REQUIRE(Vulkan::ClassifyAcquire(VK_TIMEOUT) == AcquireAction::Recreate);
    REQUIRE(Vulkan::ClassifyAcquire(VK_NOT_READY) == AcquireAction::Recreate);
    REQUIRE(Vulkan::ClassifyAcquire(VK_ERROR_OUT_OF_DATE_KHR) == AcquireAction::Recreate);
    REQUIRE(Vulkan::ClassifyAcquire(VK_ERROR_SURFACE_LOST_KHR) == AcquireAction::Throw);
    REQUIRE(Vulkan::ClassifyAcquire(VK_ERROR_DEVICE_LOST) == AcquireAction::Throw);
}

TEST_CASE("A changed surface extent is detected, an undefined one is not",
          "[video_core][present_recovery]") {
    constexpr VkExtent2D swapchain{1920, 1080};
    REQUIRE_FALSE(Vulkan::SurfaceExtentChanged({1920, 1080}, swapchain));
    REQUIRE(Vulkan::SurfaceExtentChanged({1280, 720}, swapchain));
    REQUIRE(Vulkan::SurfaceExtentChanged({1920, 0}, swapchain));
    REQUIRE_FALSE(Vulkan::SurfaceExtentChanged({0xFFFFFFFFu, 0xFFFFFFFFu}, swapchain));
}

TEST_CASE("One recovery event is reported once at its start and once at its end",
          "[video_core][present_recovery]") {
    PresentRecovery recovery;
    const auto t0 = PresentRecovery::Clock::now();

    REQUIRE_FALSE(recovery.Succeed(t0).has_value());

    REQUIRE(recovery.Fail(VK_TIMEOUT, t0));
    REQUIRE_FALSE(recovery.Fail(VK_ERROR_OUT_OF_DATE_KHR, t0 + 1000ms));
    REQUIRE_FALSE(recovery.Fail(VK_TIMEOUT, t0 + 2000ms));

    const auto recovered = recovery.Succeed(t0 + 2500ms);
    REQUIRE(recovered.has_value());
    REQUIRE(recovered->first_result == VK_TIMEOUT);
    REQUIRE(recovered->failures == 3);
    REQUIRE(recovered->duration == 2500ms);

    REQUIRE_FALSE(recovery.Succeed(t0 + 3000ms).has_value());

    REQUIRE(recovery.Fail(VK_ERROR_SURFACE_LOST_KHR, t0 + 4000ms));
    const auto second = recovery.Succeed(t0 + 4100ms);
    REQUIRE(second.has_value());
    REQUIRE(second->first_result == VK_ERROR_SURFACE_LOST_KHR);
    REQUIRE(second->failures == 1);
}

TEST_CASE("A wait is reported once after the threshold and once when it ends",
          "[video_core][present_recovery]") {
    Vulkan::WaitWatch watch;
    const auto t0 = Vulkan::WaitWatch::Clock::now();

    REQUIRE_FALSE(watch.Poll(t0, 1000ms).has_value());
    REQUIRE_FALSE(watch.End(t0).has_value());

    watch.Begin("scheduler wait", 2, 40, t0);
    REQUIRE_FALSE(watch.Poll(t0 + 999ms, 1000ms).has_value());
    const auto stalled = watch.Poll(t0 + 1250ms, 1000ms);
    REQUIRE(stalled.has_value());
    REQUIRE(stalled->index == 2);
    REQUIRE(stalled->tick == 40);
    REQUIRE(stalled->elapsed == 1250ms);
    REQUIRE_FALSE(watch.Poll(t0 + 2000ms, 1000ms).has_value());

    const auto ended = watch.End(t0 + 3000ms);
    REQUIRE(ended.has_value());
    REQUIRE(ended->elapsed == 3000ms);
    REQUIRE_FALSE(watch.Poll(t0 + 4000ms, 1000ms).has_value());

    watch.Begin("submit", 0, 0, t0 + 5000ms);
    REQUIRE_FALSE(watch.End(t0 + 5100ms).has_value());
}

namespace {

struct PresentError {
    VkResult result;
};

bool Recoverable(const PresentError& error) {
    return Vulkan::RecoverableAtPresent(error.result);
}

/// One frame's GPU-side ownership: the scheduler's flush signalled render_ready once. A submit or
/// a discard waits on it and signals the frame's fence; a second one would wait on a binary
/// semaphore nothing signals again, and signal a fence that is already pending.
struct FrameModel {
    int render_ready_waits = 0;
    int fence_signals = 0;
    int recreations = 0;

    void Submit() {
        ++render_ready_waits;
        ++fence_signals;
    }

    bool NoWaitPending() const {
        return render_ready_waits == 1 && fence_signals == 1;
    }
};

/// The present thread's frame: `present` stands in for vkQueuePresentKHR's result, handled the
/// way Swapchain::Present does (returned) or, with `throws_at_present`, raised after the submit.
Vulkan::PresentEnd PresentFrame(FrameModel& frame, int failures_before_submit, VkResult present,
                                bool throws_at_present,
                                VkResult before_submit = VK_ERROR_OUT_OF_DATE_KHR) {
    const auto end = Vulkan::RunPresentAttempts<PresentError>(
        3, false,
        [&](bool recreate, bool& submitted) {
            if (recreate) {
                ++frame.recreations;
            }
            if (failures_before_submit > 0) {
                --failures_before_submit;
                throw PresentError{before_submit};
            }
            frame.Submit();
            submitted = true;
            if (throws_at_present && Vulkan::ClassifyPresent(present) != Vulkan::PresentResult::Shown) {
                throw PresentError{present};
            }
        },
        Recoverable, [](const PresentError&) {});
    if (end == Vulkan::PresentEnd::Discarded) {
        frame.Submit();
    }
    return end;
}

} // Anonymous namespace

TEST_CASE("Present results map to the recovery each needs", "[video_core][present_recovery]") {
    using Vulkan::PresentResult;
    REQUIRE(Vulkan::ClassifyPresent(VK_SUCCESS) == PresentResult::Shown);
    REQUIRE(Vulkan::ClassifyPresent(VK_SUBOPTIMAL_KHR) == PresentResult::Shown);
    REQUIRE(Vulkan::ClassifyPresent(VK_ERROR_OUT_OF_DATE_KHR) == PresentResult::OutOfDate);
    REQUIRE(Vulkan::ClassifyPresent(VK_ERROR_SURFACE_LOST_KHR) == PresentResult::SurfaceLost);
    REQUIRE(Vulkan::ClassifyPresent(VK_ERROR_OUT_OF_HOST_MEMORY) == PresentResult::NotQueued);
    REQUIRE(Vulkan::ClassifyPresent(VK_ERROR_OUT_OF_DEVICE_MEMORY) == PresentResult::NotQueued);
    REQUIRE(Vulkan::ClassifyPresent(VK_ERROR_DEVICE_LOST) == PresentResult::Failed);

    REQUIRE_FALSE(Vulkan::RecreateAfterPresent(PresentResult::Shown));
    REQUIRE(Vulkan::RecreateAfterPresent(PresentResult::OutOfDate));
    REQUIRE(Vulkan::RecreateAfterPresent(PresentResult::SurfaceLost));
    REQUIRE(Vulkan::RecreateAfterPresent(PresentResult::NotQueued));
    REQUIRE_FALSE(Vulkan::RecreateAfterPresent(PresentResult::Failed));
}

TEST_CASE("A present refused after the copy was submitted leaves no wait pending",
          "[video_core][present_recovery]") {
    for (const VkResult present : {VK_ERROR_SURFACE_LOST_KHR, VK_ERROR_OUT_OF_DATE_KHR}) {
        for (const bool throws : {false, true}) {
            CAPTURE(present, throws);
            FrameModel frame;
            const auto end = PresentFrame(frame, 0, present, throws);
            REQUIRE(end == (throws ? Vulkan::PresentEnd::Retired : Vulkan::PresentEnd::Done));
            REQUIRE(frame.NoWaitPending());
            REQUIRE(frame.recreations == 0);
        }
    }
}

TEST_CASE("An out of memory present keeps its frame and recreates before the next acquire",
          "[video_core][present_recovery]") {
    for (const VkResult present : {VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY}) {
        CAPTURE(present);
        FrameModel frame;
        REQUIRE(PresentFrame(frame, 0, present, false) == Vulkan::PresentEnd::Done);
        REQUIRE(frame.NoWaitPending());
        REQUIRE(frame.recreations == 0);
        REQUIRE(Vulkan::RecreateAfterPresent(Vulkan::ClassifyPresent(present)));
    }
}

TEST_CASE("Running out of memory while recreating discards the frame instead of throwing",
          "[video_core][present_recovery]") {
    for (const VkResult result : {VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY}) {
        CAPTURE(result);
        FrameModel recovered;
        REQUIRE(PresentFrame(recovered, 1, VK_SUCCESS, false, result) == Vulkan::PresentEnd::Done);
        REQUIRE(recovered.recreations == 1);
        REQUIRE(recovered.NoWaitPending());

        FrameModel discarded;
        REQUIRE(PresentFrame(discarded, 3, VK_SUCCESS, false, result) ==
                Vulkan::PresentEnd::Discarded);
        REQUIRE(discarded.NoWaitPending());
    }
}

TEST_CASE("Failures before the copy is submitted still retry, then discard once",
          "[video_core][present_recovery]") {
    FrameModel retried;
    REQUIRE(PresentFrame(retried, 2, VK_SUCCESS, false) == Vulkan::PresentEnd::Done);
    REQUIRE(retried.recreations == 2);
    REQUIRE(retried.NoWaitPending());

    FrameModel retried_then_lost;
    REQUIRE(PresentFrame(retried_then_lost, 1, VK_ERROR_SURFACE_LOST_KHR, true) ==
            Vulkan::PresentEnd::Retired);
    REQUIRE(retried_then_lost.NoWaitPending());

    FrameModel discarded;
    REQUIRE(PresentFrame(discarded, 3, VK_SUCCESS, false) == Vulkan::PresentEnd::Discarded);
    REQUIRE(discarded.NoWaitPending());
}

TEST_CASE("The success path presents once without recreating", "[video_core][present_recovery]") {
    FrameModel frame;
    REQUIRE(PresentFrame(frame, 0, VK_SUCCESS, true) == Vulkan::PresentEnd::Done);
    REQUIRE(frame.recreations == 0);
    REQUIRE(frame.NoWaitPending());
}

TEST_CASE("An error the present loop does not recover from propagates",
          "[video_core][present_recovery]") {
    FrameModel frame;
    REQUIRE_THROWS_AS(PresentFrame(frame, 0, VK_ERROR_DEVICE_LOST, true), PresentError);
}

TEST_CASE("Out of memory at the copy submit after every acquire recreates before the next acquire",
          "[video_core][present_recovery]") {
    // The swapchain's acquire semaphore: an acquire signals it, a copy submit waits on it, and a
    // recreation replaces it. Acquiring with it still signalled is invalid.
    bool acquire_signalled = false;
    int invalid_acquires = 0;
    const auto acquire = [&] {
        invalid_acquires += acquire_signalled ? 1 : 0;
        acquire_signalled = true;
    };
    FrameModel frame;
    const auto end = Vulkan::RunPresentAttempts<PresentError>(
        3, false,
        [&](bool recreate, bool&) {
            if (recreate) {
                ++frame.recreations;
                acquire_signalled = false;
            }
            acquire();
            throw PresentError{VK_ERROR_OUT_OF_DEVICE_MEMORY};
        },
        Recoverable, [](const PresentError&) {});
    REQUIRE(end == Vulkan::PresentEnd::Discarded);
    frame.Submit();
    REQUIRE(frame.NoWaitPending());
    REQUIRE(frame.recreations == 2);

    if (Vulkan::RecreateAfterEnd(end)) {
        acquire_signalled = false;
    }
    acquire();
    REQUIRE(invalid_acquires == 0);
}

TEST_CASE("Only a frame that ended on its own keeps the swapchain", "[video_core][present_recovery]") {
    REQUIRE_FALSE(Vulkan::RecreateAfterEnd(Vulkan::PresentEnd::Done));
    REQUIRE(Vulkan::RecreateAfterEnd(Vulkan::PresentEnd::Retired));
    REQUIRE(Vulkan::RecreateAfterEnd(Vulkan::PresentEnd::Discarded));
}
