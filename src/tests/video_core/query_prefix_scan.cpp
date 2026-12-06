// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <vector>

#include <catch2/catch_template_test_macros.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

// Before the Vulkan headers: Xlib defines Success, which NvResult (nvdata.h) declares.
#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "common/common_types.h"
#include "queries_prefix_scan_sum_checked_spv.h"
#include "queries_prefix_scan_sum_nosubgroups_checked_spv.h"
#include "video_core/query_cache/samples_query_resolve.h"
#include "video_core/renderer_vulkan/vk_compute_pass.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_instance.h"
#include "video_core/vulkan_common/vulkan_library.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace {

constexpr size_t DISPATCH_SIZE = 2048;
constexpr size_t CANARY_SLOTS = 2048;
constexpr u64 CANARY = 0xDEADBEEFCAFEF00DULL;
constexpr u64 INITIAL_ACCUMULATION = 0x00000001FFFFFF00ULL;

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

struct Harness {
    explicit Harness(const Vulkan::Device& device_)
        : device{device_}, allocator{device}, scheduler{device, state_tracker},
          descriptor_pool{device, scheduler},
          queue{device, Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE} {}

    const Vulkan::Device& device;
    Vulkan::MemoryAllocator allocator;
    Vulkan::StateTracker state_tracker;
    Vulkan::Scheduler scheduler;
    Vulkan::DescriptorPool descriptor_pool;
    Vulkan::ComputePassDescriptorQueue queue;
};

Vulkan::vk::Buffer HostBuffer(const Vulkan::MemoryAllocator& allocator, size_t size) {
    return allocator.CreateBuffer(
        VkBufferCreateInfo{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .size = size,
            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
        },
        Vulkan::MemoryUsage::Download);
}

void Write(Vulkan::vk::Buffer& buffer, std::span<const u64> values) {
    std::memcpy(buffer.Mapped().data(), values.data(), values.size_bytes());
    buffer.Flush();
}

std::vector<u64> Read(Vulkan::vk::Buffer& buffer, size_t count) {
    buffer.Invalidate();
    std::vector<u64> values(count);
    std::memcpy(values.data(), buffer.Mapped().data(), count * sizeof(u64));
    return values;
}

void WaitForHost(Vulkan::Scheduler& scheduler) {
    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([](Vulkan::vk::CommandBuffer cmdbuf) {
        static constexpr VkMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                               barrier);
    });
    scheduler.Finish();
}

/// Samples near 2^32, so the 64-bit sums carry out of the low word.
std::vector<u64> Samples(size_t count) {
    std::vector<u64> samples(count + CANARY_SLOTS, CANARY);
    for (size_t slot = 0; slot < count; ++slot) {
        samples[slot] = 0xFFFFFFF0ULL + slot * 7919;
    }
    return samples;
}

struct Expected {
    std::vector<u64> prefixes;
    u64 accumulation;
};

Expected Reference(std::span<const u64> samples, size_t count, size_t reset_at) {
    Expected expected{std::vector<u64>(count), 0};
    u64 sum = INITIAL_ACCUMULATION;
    for (size_t slot = 0; slot < count; ++slot) {
        if (slot == reset_at) {
            sum = 0;
        }
        sum += samples[slot];
        expected.prefixes[slot] = sum;
    }
    expected.accumulation = sum;
    return expected;
}

struct PushConstants {
    u32 first_slot;
    u32 read_carry;
    u32 accumulation_limit;
    u32 buffer_offset;
};

constexpr std::array<VkDescriptorSetLayoutBinding, 4> CHECKED_BINDINGS{{
    {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
}};
constexpr VkDescriptorUpdateTemplateEntry CHECKED_TEMPLATE{
    .dstBinding = 0,
    .dstArrayElement = 0,
    .descriptorCount = 4,
    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    .offset = 0,
    .stride = sizeof(Vulkan::DescriptorUpdateEntry),
};
constexpr Vulkan::DescriptorBankInfo CHECKED_BANK_INFO{
    .uniform_buffers = 0,
    .storage_buffers = 4,
    .texture_buffers = 0,
    .image_buffers = 0,
    .textures = 0,
    .images = 0,
    .score = 4,
};
constexpr VkPushConstantRange CHECKED_PUSH_CONSTANTS{
    .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    .offset = 0,
    .size = sizeof(PushConstants),
};

/// The scan shaders built with QUERY_SCAN_CHECK_BOUNDS, which count every index outside the
/// bound input and output ranges and the shared arrays before using it. Dispatched as
/// QueriesPrefixScanPass::Run dispatches them: 2,048 slots at a time over ranges of exactly the
/// scanned slots.
class CheckedScan : public Vulkan::ComputePass {
public:
    explicit CheckedScan(Harness& harness_, std::span<const u32> code)
        : ComputePass(harness_.device, harness_.scheduler, harness_.descriptor_pool,
                      CHECKED_BINDINGS, CHECKED_TEMPLATE, CHECKED_BANK_INFO, CHECKED_PUSH_CONSTANTS,
                      code),
          harness{harness_} {}

    void Run(VkBuffer accumulation, VkBuffer dst, VkBuffer src, VkBuffer out_of_range,
             size_t first_slot, size_t count, bool read_carry) {
        auto& scheduler = harness.scheduler;
        const size_t end = first_slot + count;
        for (size_t offset = first_slot; offset < end; offset += DISPATCH_SIZE) {
            const size_t runs = (std::min)(end - offset, DISPATCH_SIZE);
            harness.queue.Acquire(scheduler, 4);
            harness.queue.AddBuffer(src, 0, end * sizeof(u64));
            harness.queue.AddBuffer(dst, 0, end * sizeof(u64));
            harness.queue.AddBuffer(accumulation, 0, sizeof(u64));
            harness.queue.AddBuffer(out_of_range, 0, sizeof(u32));
            const void* const descriptor_data{harness.queue.UpdateData()};
            const PushConstants constants{
                .first_slot = static_cast<u32>(first_slot),
                .read_carry = read_carry ? 1U : 0U,
                .accumulation_limit = static_cast<u32>(runs - 1),
                .buffer_offset = static_cast<u32>(offset),
            };
            scheduler.RequestOutsideRenderPassOperationContext();
            scheduler.Record([this, descriptor_data, constants](Vulkan::vk::CommandBuffer cmdbuf) {
                static constexpr VkMemoryBarrier barrier{
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .pNext = nullptr,
                    .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                };
                const VkDescriptorSet set = descriptor_allocator.Commit();
                device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptor_data);
                cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
                cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
                cmdbuf.PushConstants(*layout, VK_SHADER_STAGE_COMPUTE_BIT, constants);
                cmdbuf.Dispatch(1, 1, 1);
                cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, barrier);
            });
        }
    }

private:
    Harness& harness;
};

struct ScanBuffers {
    ScanBuffers(const Vulkan::MemoryAllocator& allocator, std::span<const u64> samples)
        : src{HostBuffer(allocator, samples.size_bytes())},
          dst{HostBuffer(allocator, samples.size_bytes())},
          accumulation{HostBuffer(allocator, sizeof(u64))},
          out_of_range{HostBuffer(allocator, sizeof(u32))} {
        Write(src, samples);
        const std::vector<u64> canaries(samples.size(), CANARY);
        Write(dst, canaries);
        const std::array<u64, 1> initial{INITIAL_ACCUMULATION};
        Write(accumulation, initial);
        std::memset(out_of_range.Mapped().data(), 0, sizeof(u32));
        out_of_range.Flush();
    }

    void Check(Vulkan::Scheduler& scheduler, std::span<const u64> samples, size_t count,
               size_t reset_at) {
        WaitForHost(scheduler);
        const Expected expected = Reference(samples, count, reset_at);
        const std::vector<u64> written = Read(dst, samples.size());
        size_t wrong = 0;
        size_t first_wrong = count;
        for (size_t slot = 0; slot < count; ++slot) {
            if (written[slot] != expected.prefixes[slot]) {
                ++wrong;
                first_wrong = (std::min)(first_wrong, slot);
            }
        }
        CAPTURE(first_wrong);
        CHECK(wrong == 0);
        CHECK(Read(accumulation, 1)[0] == expected.accumulation);
        size_t written_past_range = 0;
        for (size_t slot = count; slot < written.size(); ++slot) {
            written_past_range += written[slot] != CANARY ? 1 : 0;
        }
        CHECK(written_past_range == 0);
        CHECK(Read(src, samples.size()) == std::vector<u64>(samples.begin(), samples.end()));
    }

    Vulkan::vk::Buffer src;
    Vulkan::vk::Buffer dst;
    Vulkan::vk::Buffer accumulation;
    Vulkan::vk::Buffer out_of_range;
};

bool HasSubgroupScan(const Vulkan::Device& device) {
    return device.IsSubgroupFeatureSupported(VK_SUBGROUP_FEATURE_BASIC_BIT) &&
           device.IsSubgroupFeatureSupported(VK_SUBGROUP_FEATURE_SHUFFLE_BIT) &&
           device.IsSubgroupFeatureSupported(VK_SUBGROUP_FEATURE_SHUFFLE_RELATIVE_BIT);
}

bool SupportsScanWorkgroup(const VkPhysicalDeviceLimits& limits, bool subgroups) {
    const u32 lanes = subgroups ? 256 : 512;
    return lanes <= limits.maxComputeWorkGroupInvocations &&
           lanes <= limits.maxComputeWorkGroupSize[0];
}

enum class ScanVariant { Production, CheckedSubgroups, CheckedNoSubgroups };

} // namespace

TEMPLATE_TEST_CASE_SIG("Query prefix scans stay in the scanned slots and match a reference sum",
                       "[video_core][query_cache][vulkan]", ((ScanVariant Variant), Variant),
                       ScanVariant::Production, ScanVariant::CheckedSubgroups,
                       ScanVariant::CheckedNoSubgroups) {
    const size_t count =
        GENERATE(size_t{1}, size_t{257}, size_t{2048}, size_t{2049}, size_t{4096}, size_t{5000});
    const bool reset = GENERATE(false, true);
    const size_t reset_at = reset ? count / 3 : count + 1;
    CAPTURE(count, reset_at);
    TestDevice test_device;
    Harness harness{*test_device.device};
    const std::vector<u64> samples = Samples(count + 1);
    const auto limits = harness.device.GetPhysical().GetProperties().limits;
    ScanBuffers buffers{harness.allocator, samples};
    const auto check = [&](auto&& run) {
        if (reset_at > 0) {
            run(0, (std::min)(count, reset_at), true);
        }
        if (reset) {
            run(reset_at, count - reset_at, false);
        }
        buffers.Check(harness.scheduler, samples, count, reset_at);
        run(count, 1, true);
        buffers.Check(harness.scheduler, samples, count + 1, reset_at);
    };

    if constexpr (Variant == ScanVariant::Production) {
        const bool subgroups =
            HasSubgroupScan(harness.device) &&
            harness.device.IsSubgroupFeatureSupported(VK_SUBGROUP_FEATURE_ARITHMETIC_BIT);
        if (!SupportsScanWorkgroup(limits, subgroups)) {
            SKIP("Unsupported query scan workgroup size");
        }
        Vulkan::QueriesPrefixScanPass pass{harness.device, harness.scheduler,
                                           harness.descriptor_pool, harness.queue};
        check([&](size_t start, size_t length, bool read_carry) {
            pass.Run(*buffers.accumulation, *buffers.dst, *buffers.src, start, length, read_carry);
        });
    } else {
        constexpr bool subgroups = Variant == ScanVariant::CheckedSubgroups;
        if (subgroups && !HasSubgroupScan(harness.device)) {
            SKIP("No subgroup shuffles");
        }
        if (!SupportsScanWorkgroup(limits, subgroups)) {
            SKIP("Unsupported query scan workgroup size");
        }
        const std::span<const u32> code =
            subgroups ? std::span<const u32>(QUERIES_PREFIX_SCAN_SUM_CHECKED_SPV)
                      : std::span<const u32>(QUERIES_PREFIX_SCAN_SUM_NOSUBGROUPS_CHECKED_SPV);
        CheckedScan pass{harness, code};
        check([&](size_t start, size_t length, bool read_carry) {
            pass.Run(*buffers.accumulation, *buffers.dst, *buffers.src, *buffers.out_of_range, start,
                     length, read_carry);
        });
        buffers.out_of_range.Invalidate();
        u32 out_of_range = 0;
        std::memcpy(&out_of_range, buffers.out_of_range.Mapped().data(), sizeof(u32));
        CHECK(out_of_range == 0);
    }
}

TEST_CASE("Query resolve covers the live tail without adding a report",
          "[video_core][query_cache]") {
    // The contributor's stale-slot oracle, with the production resolve plan selecting the input.
    struct Query {
        size_t size_slots;
    };
    constexpr std::array<u64, 6> samples{2, 3, 7, 11, 13, 17};
    const auto sum = [&](size_t count) {
        return std::accumulate(samples.begin(), samples.begin() + count, u64{0});
    };

    const size_t reported = GENERATE(size_t{1}, size_t{2}, size_t{3});
    const size_t tail = GENERATE(size_t{0}, size_t{1}, size_t{2}, size_t{3});
    const u64 stale = GENERATE(u64{0}, u64{99});
    const u64 initial = GENERATE(u64{0}, u64{17}, ~u64{0});
    const u64 next = GENERATE(u64{1}, u64{9}, u64{17}, u64{35});
    const Query report{reported};
    const Query live{reported + tail};
    constexpr std::array<size_t, 1> reports{0};
    std::array<u64, samples.size()> packed;
    packed.fill(stale);
    u64 carry = initial;
    VideoCommon::ResolveSamplesQueryRanges(
        reports, {}, &live, initial != 0, [&](size_t) -> const Query& { return report; },
        [&](std::span<const size_t> range, const Query& coverage, size_t start, bool read_carry,
            bool scan) {
            REQUIRE(range.size() == 1);
            CHECK(start == 0);
            CHECK(scan);
            std::copy_n(samples.begin(), coverage.size_slots, packed.begin() + start);
            carry = read_carry ? carry : 0;
            for (size_t slot = start; slot < start + coverage.size_slots; ++slot) {
                carry += packed[slot];
                packed[slot] = carry;
            }
        });
    CHECK(packed[reported - 1] == initial + sum(reported));
    CHECK(carry + next == initial + sum(reported + tail) + next);
}

TEST_CASE("Query resolve packs only the reported prefixes and the post-reset tail",
          "[video_core][query_cache]") {
    struct Query {
        std::span<const u64> samples;
        size_t size_slots;
    };
    constexpr std::array<u64, 3> before{1, 1, 99};
    constexpr std::array<u64, 2> after{1, 1};
    const Query report{before, 2};
    const Query live{after, 2};
    constexpr std::array<size_t, 1> reports{0};
    constexpr std::array<size_t, 1> resets{1};
    const u64 initial = GENERATE(u64{0}, u64{17}, ~u64{0});
    u64 carry = initial;
    std::vector<u64> results;
    VideoCommon::ResolveSamplesQueryRanges(
        reports, resets, &live, true, [&](size_t) -> const Query& { return report; },
        [&](std::span<const size_t> range, const Query& coverage, size_t start, bool read_carry,
            bool scan) {
            CHECK(start == results.size());
            CHECK(scan);
            CHECK(range.size() == (start == 0 ? 1 : 0));
            carry = read_carry ? carry : 0;
            for (const auto value : coverage.samples.first(coverage.size_slots)) {
                carry += value;
                results.push_back(carry);
            }
        });
    CHECK(results == std::vector<u64>{initial + 1, initial + 2, 1, 2});
    CHECK(carry + 1 == 3);
}
