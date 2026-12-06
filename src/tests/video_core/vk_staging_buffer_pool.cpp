// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <barrier>
#include <exception>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

TEST_CASE("Vulkan staging: follower threads can reuse and retire the same pool",
          "[vulkan_staging_threads]") {
    VideoCore::Tests::VulkanTestDevice test;
    auto& render_thread = Settings::values.render_thread;
    const bool previous = render_thread.GetValue();
    render_thread.SetValue(true);
    SCOPE_EXIT {
        render_thread.SetValue(previous);
    };
    Vulkan::MemoryAllocator allocator(*test.device);
    Vulkan::StateTracker state_tracker;
    Vulkan::Scheduler scheduler(*test.device, state_tracker);
    if (!scheduler.RenderRecordersEnabled()) {
        SKIP("Render thread explicitly disabled in the environment");
    }
    Vulkan::StagingBufferPool pool(*test.device, allocator, scheduler, nullptr, 16);

    constexpr size_t size = 4096;
    constexpr size_t batch = 32;
    constexpr auto usage = Vulkan::MemoryUsage::Download;
    std::array<std::array<Vulkan::StagingBufferRef, batch>, 2> refs{};
    std::array<u64, 2 * batch> warmed{};
    for (size_t side = 0; side < refs.size(); ++side) {
        for (size_t i = 0; i < batch; ++i) {
            auto& ref = refs[side][i];
            ref = pool.Request(size, usage, true);
            REQUIRE(ref.buffer != VK_NULL_HANDLE);
            warmed[side * batch + i] = ref.index;
        }
    }
    for (auto& side : refs) {
        for (auto& ref : side) {
            pool.FreeDeferred(ref);
        }
    }
    std::ranges::sort(warmed);
    scheduler.Finish();

    for (u32 round = 0; round < 64; ++round) {
        std::barrier phase{2};
        std::array<std::exception_ptr, 2> errors{};
        const auto run = [&](size_t side) {
            size_t count = 0;
            phase.arrive_and_wait();
            try {
                for (auto& ref : refs[side]) {
                    ref = pool.Request(size, usage, true);
                    ++count;
                }
            } catch (...) {
                errors[side] = std::current_exception();
            }
            phase.arrive_and_wait();
            for (size_t i = 0; i < count; ++i) {
                pool.FreeDeferred(refs[side][i]);
            }
        };
        std::jthread render{run, 1};
        run(0);
        render.join();
        REQUIRE_FALSE(errors[0]);
        REQUIRE_FALSE(errors[1]);
        std::array<u64, warmed.size()> ids{};
        for (size_t side = 0; side < refs.size(); ++side) {
            for (size_t i = 0; i < batch; ++i) {
                REQUIRE(refs[side][i].buffer != VK_NULL_HANDLE);
                ids[side * batch + i] = refs[side][i].index;
            }
        }
        std::ranges::sort(ids);
        REQUIRE(ids == warmed);
        REQUIRE(pool.CachedBytes(usage) == warmed.size() * size);
        scheduler.Finish();
    }
    pool.ReleaseMemory();
    REQUIRE(pool.CachedBytes(usage) == 0);
}
