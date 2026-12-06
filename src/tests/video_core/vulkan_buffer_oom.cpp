// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <thread>
#include <tuple>
#include <vector>

#include <catch2/catch_test_macros.hpp>

// Before the Vulkan headers: Xlib defines Success, which NvResult (nvdata.h) declares.
#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "common/common_types.h"
#include "video_core/renderer_vulkan/vk_multi_range_buffer.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_instance.h"
#include "video_core/vulkan_common/vulkan_library.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vma.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace {

// A device on any Vulkan driver (lavapipe in CI); the test skips without one.
struct TestDevice {
    TestDevice() {
        library = Vulkan::OpenLibrary();
        if (!library) {
            SKIP("No Vulkan library");
        }
        try {
            instance.emplace(Vulkan::CreateInstance(*library, dld, VK_API_VERSION_1_1));
        } catch (const Vulkan::vk::Exception&) {
            SKIP("No Vulkan instance");
        }
        for (const VkPhysicalDevice physical : instance->EnumeratePhysicalDevices()) {
            try {
                device.emplace(**instance, Vulkan::vk::PhysicalDevice(physical, dld),
                               VK_NULL_HANDLE, dld);
                break;
            } catch (const Vulkan::vk::Exception&) {
                continue;
            }
        }
        if (!device) {
            SKIP("No Vulkan device");
        }
        UNSCOPED_INFO(device->GetDriverName() << " " << device->GetModelName());
    }

    std::shared_ptr<Common::DynamicLibrary> library;
    Vulkan::vk::InstanceDispatch dld;
    std::optional<Vulkan::vk::Instance> instance;
    std::optional<Vulkan::Device> device;
};

VkBufferCreateInfo TooLargeBuffer(const Vulkan::Device& device, VkBufferUsageFlags usage) {
    const VkPhysicalDeviceMemoryProperties memory =
        device.GetPhysical().GetMemoryProperties().memoryProperties;
    VkDeviceSize largest_heap = 0;
    for (u32 i = 0; i < memory.memoryHeapCount; ++i) {
        largest_heap = (std::max)(largest_heap, memory.memoryHeaps[i].size);
    }
    return {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .size = largest_heap * 2,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
    };
}

} // Anonymous namespace

// #262: a staging buffer the device had no memory for threw from the GPU thread and aborted.
TEST_CASE("Vulkan buffers: TryCreateBuffer returns a null buffer when no heap can hold it",
          "[vulkan_buffer_oom]") {
    TestDevice test;
    const VkBufferCreateInfo too_large =
        TooLargeBuffer(*test.device, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    Vulkan::MemoryAllocator allocator(*test.device);

    REQUIRE_FALSE(allocator.TryCreateBuffer(too_large, Vulkan::MemoryUsage::Upload));
    REQUIRE_THROWS_AS(allocator.CreateBuffer(too_large, Vulkan::MemoryUsage::Upload),
                      Vulkan::vk::Exception);

    VkBufferCreateInfo fits = too_large;
    fits.size = 64 * 1024;
    const Vulkan::vk::Buffer buffer = allocator.TryCreateBuffer(fits, Vulkan::MemoryUsage::Upload);
    REQUIRE(buffer);
    REQUIRE(buffer.IsHostVisible());
}

// The aligned overload (sparse-compatible buffer cache buffers) shares the plain one's
// allocation path and its retry outside the memory budget, and keeps its alignment.
TEST_CASE("Vulkan buffers: aligned CreateBuffer keeps its alignment on the shared path",
          "[vulkan_buffer_oom]") {
    TestDevice test;
    constexpr VkDeviceSize alignment = 64 * 1024;
    const VkBufferCreateInfo too_large = TooLargeBuffer(
        *test.device, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    Vulkan::MemoryAllocator allocator(*test.device);

    REQUIRE_THROWS_AS(
        allocator.CreateBuffer(too_large, Vulkan::MemoryUsage::DeviceLocal, alignment),
        Vulkan::vk::Exception);

    VkBufferCreateInfo fits = too_large;
    fits.size = 4096;
    std::vector<Vulkan::vk::Buffer> buffers;
    for (int i = 0; i < 4; ++i) {
        buffers.push_back(allocator.CreateBuffer(fits, Vulkan::MemoryUsage::DeviceLocal, alignment));
        REQUIRE(buffers.back());
        CHECK(buffers.back().Location().offset % alignment == 0);
    }
}

// #262 again: a guest buffer the buffer cache had no memory for after a scene change.
TEST_CASE("Vulkan buffers: CreateAfterRecovery retries once after freeing memory",
          "[vulkan_buffer_oom]") {
    int creates = 0;
    int recoveries = 0;
    const auto recover = [&] { ++recoveries; };

    SECTION("a create that succeeds recovers nothing") {
        REQUIRE(Vulkan::CreateAfterRecovery([&] { return ++creates; }, recover) == 1);
        REQUIRE(recoveries == 0);
    }
    SECTION("out of memory once: recovered, then created") {
        const int result = Vulkan::CreateAfterRecovery(
            [&] {
                if (++creates == 1) {
                    throw Vulkan::vk::Exception(VK_ERROR_OUT_OF_DEVICE_MEMORY);
                }
                return creates;
            },
            recover);
        REQUIRE(result == 2);
        REQUIRE(recoveries == 1);
    }
    SECTION("out of memory twice: the second failure throws") {
        REQUIRE_THROWS_AS(Vulkan::CreateAfterRecovery(
                              [&]() -> int {
                                  ++creates;
                                  throw Vulkan::vk::Exception(VK_ERROR_OUT_OF_HOST_MEMORY);
                              },
                              recover),
                          Vulkan::vk::Exception);
        REQUIRE(creates == 2);
        REQUIRE(recoveries == 1);
    }
    SECTION("another error is not retried") {
        REQUIRE_THROWS_AS(Vulkan::CreateAfterRecovery(
                              [&]() -> int {
                                  ++creates;
                                  throw Vulkan::vk::Exception(VK_ERROR_DEVICE_LOST);
                              },
                              recover),
                          Vulkan::vk::Exception);
        REQUIRE(creates == 1);
        REQUIRE(recoveries == 0);
    }
}

// #1993: the recovery runs while a draw is set up, after its index and vertex binds were
// recorded. A submit there left those binds in the submitted command buffer.
TEST_CASE("Vulkan buffers: staging memory recovery does not submit the open command buffer",
          "[vulkan_buffer_oom]") {
    TestDevice test;
    Vulkan::MemoryAllocator allocator(*test.device);
    Vulkan::StateTracker state_tracker;
    Vulkan::Scheduler scheduler(*test.device, state_tracker);
    Vulkan::StagingBufferPool pool(*test.device, allocator, scheduler);

    constexpr size_t size = 1 << 20;
    const Vulkan::StagingBufferRef in_use = pool.Request(size, Vulkan::MemoryUsage::Download);
    REQUIRE(in_use.buffer != VK_NULL_HANDLE);
    const u64 tick = scheduler.CurrentTick();
    const u64 epoch = scheduler.RecordingEpoch();

    pool.ReleaseMemory();

    CHECK(scheduler.CurrentTick() == tick);
    CHECK(scheduler.RecordingEpoch() == epoch);
    CHECK(pool.CachedBytes(Vulkan::MemoryUsage::Download) == size);
}

TEST_CASE("Multi-range buffers retire after more than 60 unused frames",
          "[multi_range_buffer]") {
    TestDevice test;
    Vulkan::MemoryAllocator allocator(*test.device);
    Vulkan::StateTracker state_tracker;
    Vulkan::Scheduler scheduler(*test.device, state_tracker);
    Vulkan::MultiRangeBufferCache cache(*test.device);
    cache.use_sparse = false;
    const Vulkan::MultiRangeSource source{.size = 4096};
    const auto get = [&](u64 key) {
        return cache.Get(*test.device, scheduler, allocator, key, std::span{&source, 1}, source.size);
    };
    const auto tick_frame = [&] {
        cache.TickFrame(scheduler, scheduler.CurrentTick(),
                        scheduler.GetMasterSemaphore().KnownGpuTick());
    };
    const auto idle = get(1);
    const auto boundary = get(2);
    const auto active = get(3);
    REQUIRE(idle.handle != VK_NULL_HANDLE);
    cache.MarkGathered(1);
    cache.MarkGathered(2);
    cache.MarkGathered(3);
    const u64 tick = scheduler.CurrentTick();
    for (u32 frame = 0; frame < 60; ++frame) {
        tick_frame();
        CHECK(get(3).handle == active.handle);
    }
    CHECK(get(2).handle == boundary.handle);
    tick_frame();
    const auto recreated = get(1);
    CHECK(recreated.handle != idle.handle);
    CHECK(recreated.needs_gather);
    CHECK(get(2).handle == boundary.handle);
    CHECK(get(3).handle == active.handle);
    CHECK_FALSE(get(3).needs_gather);
    for (u32 frame = 0; frame < 60; ++frame) {
        tick_frame();
    }
    CHECK(get(1).handle == recreated.handle);
    CHECK(scheduler.CurrentTick() == tick);
    CHECK_FALSE(scheduler.IsFree(tick));
}

// With the render thread on, the GPU back (the buffer cache and its upload pool) and GPURender
// (the texture cache and the rasterizer's staging pool) allocate at once, each under its own
// cache's lock. VMA must keep its own locks for that.
TEST_CASE("Vulkan buffers: VMA keeps its own locks", "[vulkan_buffer_oom][vma_threads]") {
    for (const bool memory_budget : {false, true}) {
        for (const bool buffer_device_address : {false, true}) {
            CAPTURE(memory_budget, buffer_device_address);
            const VkFlags flags =
                Vulkan::AllocatorCreateFlags(memory_budget, buffer_device_address);
            REQUIRE((flags & VMA_ALLOCATOR_CREATE_EXTERNALLY_SYNCHRONIZED_BIT) == 0);
            CHECK(((flags & VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT) != 0) == memory_budget);
            CHECK(((flags & VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT) != 0) ==
                  buffer_device_address);
        }
    }
}

// Two threads allocate and free upload buffers from one allocator at once, as the two staging
// pools do with the render thread on. Upload buffers share the memory type's default blocks, so
// without VMA's locks two allocations can be given the same bytes.
TEST_CASE("Vulkan buffers: two threads allocating at once get their own memory",
          "[vulkan_buffer_oom][vma_threads]") {
    TestDevice test;
    Vulkan::MemoryAllocator allocator(*test.device);

    struct Live {
        Vulkan::vk::Buffer buffer;
        VkDeviceSize size;
        u8 stamp;
    };
    constexpr int Iterations = 2000;
    std::array<std::vector<Live>, 2> live;
    std::exception_ptr failure;
    std::mutex failure_mutex;
    // Both threads spin on this, so they start allocating together. The main thread sets it
    // even when the second thread fails to start, so the first never waits forever.
    std::atomic<bool> go{false};
    const auto run = [&](size_t thread) {
        try {
            std::mt19937 rng{static_cast<u32>(thread + 1)};
            std::uniform_int_distribution<u32> log2_size{8, 16}; // 256 B to 64 KiB
            std::vector<Live>& mine = live[thread];
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int i = 0; i < Iterations; ++i) {
                const VkDeviceSize size = (VkDeviceSize{1} << log2_size(rng)) + rng() % 256;
                const VkBufferCreateInfo ci{
                    .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                    .pNext = nullptr,
                    .flags = 0,
                    .size = size,
                    .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                    .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                    .queueFamilyIndexCount = 0,
                    .pQueueFamilyIndices = nullptr,
                };
                Vulkan::vk::Buffer buffer =
                    allocator.CreateBuffer(ci, Vulkan::MemoryUsage::Upload);
                // Thread 0 stamps 1 to 127, thread 1 129 to 255.
                const u8 stamp = static_cast<u8>(thread * 128 + 1 + i % 127);
                std::memset(buffer.Mapped().data(), stamp, buffer.Mapped().size());
                mine.push_back({std::move(buffer), size, stamp});
                if (rng() % 2 == 0) {
                    const size_t victim = rng() % mine.size();
                    if (victim != mine.size() - 1) {
                        std::swap(mine[victim], mine.back());
                    }
                    mine.pop_back();
                }
            }
        } catch (...) {
            std::scoped_lock lock{failure_mutex};
            failure = std::current_exception();
        }
    };
    {
        std::jthread first;
        std::jthread second;
        try {
            first = std::jthread{run, 0};
            second = std::jthread{run, 1};
        } catch (...) {
            go.store(true, std::memory_order_release);
            throw;
        }
        go.store(true, std::memory_order_release);
    }
    if (failure) {
        std::rethrow_exception(failure);
    }

    // Every live buffer still holds its own stamp, and no two share bytes.
    size_t overwritten = 0;
    std::vector<std::tuple<VkDeviceMemory, VkDeviceSize, VkDeviceSize>> ranges;
    for (const auto& buffers : live) {
        for (const Live& entry : buffers) {
            const std::span<const u8> bytes = entry.buffer.Mapped();
            REQUIRE(bytes.size() == entry.size);
            overwritten += !std::ranges::all_of(bytes, [&](u8 b) { return b == entry.stamp; });
            const Vulkan::vk::MemoryLocation location = entry.buffer.Location();
            ranges.emplace_back(location.memory, location.offset, location.offset + entry.size);
        }
    }
    std::ranges::sort(ranges);
    // Sorted by memory and offset: a range overlaps an earlier one of its memory when it starts
    // before the furthest end seen in that memory.
    size_t overlaps = 0;
    VkDeviceMemory memory_seen{};
    VkDeviceSize furthest_end = 0;
    for (const auto& [memory, begin, end] : ranges) {
        if (memory != memory_seen) {
            memory_seen = memory;
            furthest_end = 0;
        }
        overlaps += begin < furthest_end;
        furthest_end = (std::max)(furthest_end, end);
    }
    CAPTURE(ranges.size());
    CHECK(overwritten == 0);
    CHECK(overlaps == 0);
}
