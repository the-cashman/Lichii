// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

// Before the Vulkan headers: Xlib defines Success, which NvResult (nvdata.h) declares.
#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "common/common_types.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/runtime_info.h"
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

namespace SPIRV = Shader::Backend::SPIRV;
using Constants = SPIRV::MeshEmulationDistributionConstants;
constexpr u32 SATURATED = (std::numeric_limits<u32>::max)();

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

constexpr std::array<VkDescriptorSetLayoutBinding, 4> BINDINGS{{
    {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
}};
constexpr VkDescriptorUpdateTemplateEntry TEMPLATE{
    .dstBinding = 0,
    .dstArrayElement = 0,
    .descriptorCount = 4,
    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
    .offset = 0,
    .stride = sizeof(Vulkan::DescriptorUpdateEntry),
};
constexpr Vulkan::DescriptorBankInfo BANK_INFO{
    .uniform_buffers = 0,
    .storage_buffers = 4,
    .texture_buffers = 0,
    .image_buffers = 0,
    .textures = 0,
    .images = 0,
    .score = 4,
};
constexpr VkPushConstantRange PUSH_CONSTANTS{
    .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    .offset = 0,
    .size = sizeof(Constants),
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

std::vector<u32> DistributionCode() {
    Shader::Profile profile;
    profile.supported_spirv = 0x00010300;
    return SPIRV::EmitMeshEmulationDistribution(profile);
}

// The distribution pass of the mesh emulation, run on its own: each Run is one task draw of a
// submission that shares the arena counter with the draws before it.
class Distribution : public Vulkan::ComputePass {
public:
    explicit Distribution(const Vulkan::Device& device_, Vulkan::Scheduler& scheduler_,
                          Vulkan::DescriptorPool& descriptor_pool_,
                          const Vulkan::MemoryAllocator& allocator_,
                          Vulkan::ComputePassDescriptorQueue& queue_,
                          std::span<const u32> code)
        : ComputePass(device_, scheduler_, descriptor_pool_, BINDINGS, TEMPLATE, BANK_INFO,
                      PUSH_CONSTANTS, code),
          scheduler{scheduler_}, allocator{allocator_}, queue{queue_},
          counter{HostBuffer(allocator, sizeof(u32))} {
        std::memset(counter.Mapped().data(), 0, sizeof(u32));
        counter.Flush();
    }

    struct Result {
        std::vector<u32> offsets;
        std::vector<u32> args;
        u32 counter;
    };

    // Each task asks for requested[task] mesh workgroups (payload word 1).
    Result Run(std::span<const u32> requested, Constants constants) {
        constexpr u32 payload_words = 2;
        constants.tasks = static_cast<u32>(requested.size());
        constants.payload_words = payload_words;
        const size_t payload_bytes = requested.size() * payload_words * sizeof(u32);
        const size_t offsets_bytes = requested.size() * sizeof(u32);
        constexpr size_t args_bytes = SPIRV::MESH_EMULATION_ARGS_WORDS * sizeof(u32);
        Vulkan::vk::Buffer payload = HostBuffer(allocator, payload_bytes);
        const Vulkan::vk::Buffer offsets = HostBuffer(allocator, offsets_bytes);
        const Vulkan::vk::Buffer args = HostBuffer(allocator, args_bytes);
        for (size_t task = 0; task < requested.size(); ++task) {
            const std::array<u32, payload_words> words{0, requested[task]};
            std::memcpy(payload.Mapped().data() + task * sizeof(words), words.data(),
                        sizeof(words));
        }
        payload.Flush();

        queue.Acquire(scheduler, 4);
        queue.AddBuffer(*payload, 0, payload_bytes);
        queue.AddBuffer(*offsets, 0, offsets_bytes);
        queue.AddBuffer(*args, 0, args_bytes);
        queue.AddBuffer(*counter, 0, sizeof(u32));
        const void* const descriptor_data{queue.UpdateData()};
        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Record([this, descriptor_data, constants](Vulkan::vk::CommandBuffer cmdbuf) {
            const VkDescriptorSet set = descriptor_allocator.Commit();
            device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptor_data);
            cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
            cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
            cmdbuf.PushConstants(*layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(constants),
                                 &constants);
            cmdbuf.Dispatch(1, 1, 1);
            const VkMemoryBarrier barrier{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                   VK_PIPELINE_STAGE_HOST_BIT, 0, barrier);
        });
        scheduler.Finish();

        offsets.Invalidate();
        args.Invalidate();
        counter.Invalidate();
        Result result{std::vector<u32>(requested.size()),
                      std::vector<u32>(SPIRV::MESH_EMULATION_ARGS_WORDS), 0};
        std::memcpy(result.offsets.data(), offsets.Mapped().data(), offsets_bytes);
        std::memcpy(result.args.data(), args.Mapped().data(), args_bytes);
        std::memcpy(&result.counter, counter.Mapped().data(), sizeof(u32));
        return result;
    }

private:
    Vulkan::Scheduler& scheduler;
    const Vulkan::MemoryAllocator& allocator;
    Vulkan::ComputePassDescriptorQueue& queue;
    Vulkan::vk::Buffer counter;
};

struct Harness {
    explicit Harness(const Vulkan::Device& device_)
        : device{device_}, allocator{device}, scheduler{device, state_tracker},
          descriptor_pool{device, scheduler},
          queue{device, Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE},
          code{DistributionCode()},
          distribution{device, scheduler, descriptor_pool, allocator, queue, code} {}

    const Vulkan::Device& device;
    Vulkan::MemoryAllocator allocator;
    Vulkan::StateTracker state_tracker;
    Vulkan::Scheduler scheduler;
    Vulkan::DescriptorPool descriptor_pool;
    Vulkan::ComputePassDescriptorQueue queue;
    std::vector<u32> code;
    Distribution distribution;
};

u32 Saturate(u64 value) {
    return static_cast<u32>((std::min)(value, u64{SATURATED}));
}

constexpr u32 LOOKUP_PAYLOAD_WORDS = 3;
constexpr u32 LOOKUP_GROUPS = 2;

std::vector<u32> MeshLookupCode(const Shader::MeshInfo& mesh, u32 spirv_version) {
    namespace IR = Shader::IR;
    Shader::ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::Program program;
    program.stage = Shader::Stage::Mesh;
    program.workgroup_size = {1, 1, 1};
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};
    program.mesh = mesh;
    program.info.is_mesh = true;
    program.info.uses_workgroup_id = true;
    program.info.uses_local_invocation_id = true;

    IR::IREmitter ir{block};
    ir.Prologue();
    ir.IsbeWriteAttribute(ir.Imm32(0), ir.IsbeRead(ir.Imm32(8)));
    ir.IsbeWriteAttribute(ir.Imm32(128), ir.IsbeRead(ir.Imm32(0)));
    ir.Epilogue();

    Shader::Profile profile;
    profile.supported_spirv = spirv_version;
    Shader::RuntimeInfo runtime;
    runtime.mesh_as_compute = true;
    runtime.mesh_output_binding = 0;
    runtime.mesh_task_payload_binding = 1;
    runtime.mesh_task_offsets_binding = 2;
    runtime.mesh_task_args_binding = 3;
    runtime.mesh_task_payload_stride = LOOKUP_PAYLOAD_WORDS;
    Shader::Backend::Bindings bindings;
    return SPIRV::EmitSPIRV(profile, runtime, program, bindings);
}

class MeshLookup : public Vulkan::ComputePass {
public:
    explicit MeshLookup(Harness& harness_, std::span<const u32> code)
        : ComputePass(harness_.device, harness_.scheduler, harness_.descriptor_pool, BINDINGS,
                      TEMPLATE, BANK_INFO, {}, code),
          harness{harness_} {}

    std::vector<u32> Run(u32 tasks, u32 live_task, u32 leading_groups, u32 block_words) {
        const u32 groups = leading_groups + LOOKUP_GROUPS;
        std::vector<u32> payload(size_t{tasks} * LOOKUP_PAYLOAD_WORDS);
        std::vector<u32> offsets(tasks);
        for (u32 task = 0; task < tasks; ++task) {
            offsets[task] = (task > 0 ? leading_groups : 0) +
                            (task > live_task ? LOOKUP_GROUPS : 0);
            payload[size_t{task} * LOOKUP_PAYLOAD_WORDS + 2] = task;
        }
        payload[1] = leading_groups;
        payload[size_t{live_task} * LOOKUP_PAYLOAD_WORDS + 1] = LOOKUP_GROUPS;
        std::array<u32, SPIRV::MESH_EMULATION_ARGS_WORDS> args{};
        args[SPIRV::MESH_EMULATION_ARGS_TASKS] = tasks;
        std::vector<u32> result(groups * block_words);
        std::array<Vulkan::vk::Buffer, 4> buffers;
        auto& scheduler = harness.scheduler;
        auto& queue = harness.queue;
        queue.Acquire(scheduler, buffers.size());
        const std::array<std::span<const u32>, 4> data{result, payload, offsets, args};
        for (size_t binding = 0; binding < data.size(); ++binding) {
            const auto words = data[binding];
            auto& buffer = buffers[binding];
            buffer = HostBuffer(harness.allocator, words.size_bytes());
            std::memcpy(buffer.Mapped().data(), words.data(), words.size_bytes());
            buffer.Flush();
            queue.AddBuffer(*buffer, 0, words.size_bytes());
        }
        const void* const descriptor_data{queue.UpdateData()};
        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Record([this, descriptor_data, groups](Vulkan::vk::CommandBuffer cmdbuf) {
            const VkDescriptorSet set = descriptor_allocator.Commit();
            device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptor_data);
            cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
            cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
            cmdbuf.Dispatch(groups, 1, 1);
            const VkMemoryBarrier barrier{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                   VK_PIPELINE_STAGE_HOST_BIT, 0, barrier);
        });
        scheduler.Finish();
        buffers[0].Invalidate();
        std::memcpy(result.data(), buffers[0].Mapped().data(), result.size() * sizeof(u32));
        return result;
    }

private:
    Harness& harness;
};

} // Anonymous namespace

// #2774: the arena counter of a submission grew by every draw's demand in 32-bit arithmetic.
// Once it wrapped, a later draw saw room at the arena's start again and was given blocks that
// earlier draws of the submission still use.
TEST_CASE("Mesh fallback distribution: the arena stays exhausted once demand passes 32 bits",
          "[video_core][mesh_fallback][mesh_arena_demand]") {
    TestDevice test;
    Harness harness{*test.device};

    constexpr u32 capacity = 1U << 28;
    constexpr u32 block_words = 4096;
    constexpr u32 max_groups = 65535;
    constexpr u32 requested = 65536;
    const Constants constants{
        .tasks = 0,
        .payload_words = 0,
        .capacity_words = capacity,
        .block_words = block_words,
        .vertices_per_group = 3,
        .max_groups = max_groups,
    };
    u64 demand = 0;
    for (u32 draw = 0; draw < 18; ++draw) {
        INFO("draw " << draw);
        const u64 base = demand;
        const u64 room = base < capacity ? capacity - base : 0;
        const u64 groups = (std::min)({u64{requested}, room / block_words, u64{max_groups}});
        demand += u64{requested} * block_words;
        const auto result = harness.distribution.Run(std::array{requested}, constants);
        CHECK(result.args[0] == groups);
        CHECK(result.args[SPIRV::MESH_EMULATION_ARGS_BASE] == Saturate(base));
        CHECK(result.counter == Saturate(demand));
    }
}

TEST_CASE("Mesh fallback distribution: task offsets stay ordered when their sum passes 32 bits",
          "[video_core][mesh_fallback][mesh_arena_demand]") {
    TestDevice test;
    Harness harness{*test.device};

    const Constants constants{
        .tasks = 0,
        .payload_words = 0,
        .capacity_words = 1U << 20,
        .block_words = 64,
        .vertices_per_group = 3,
        .max_groups = 65535,
    };
    const std::array<u32, 4> requested{3, SATURATED - 8, 32, 5};
    const auto result = harness.distribution.Run(requested, constants);
    CHECK(result.offsets == std::vector<u32>{0, 3, SATURATED - 5, SATURATED});
    CHECK(result.args[SPIRV::MESH_EMULATION_ARGS_REQUESTED] == SATURATED);
    CHECK(result.args[0] == (1U << 20) / 64);
    CHECK(result.counter == SATURATED);
    CHECK(std::ranges::is_sorted(result.offsets));
}

TEST_CASE("Mesh fallback selects the live task and its payload across the 17-bit boundary",
          "[video_core][mesh_fallback][mesh_task_lookup]") {
    TestDevice test;
    const u32 spirv_version = test.device->SupportedSpirvVersion();
    if (spirv_version < 0x00010400) {
        SKIP("The mesh compute shader requires SPIR-V 1.4 workgroup interfaces");
    }
    Harness harness{*test.device};
    Shader::MeshInfo mesh;
    mesh.payload_words = LOOKUP_PAYLOAD_WORDS;
    mesh.max_vertices = 1;
    mesh.max_primitives = 1;
    mesh.vertex_lines = {static_cast<u32>(Shader::IR::Attribute::PositionX),
                         static_cast<u32>(Shader::IR::Attribute::PositionY)};
    const u32 block_words = SPIRV::MeshEmulationBlockWords(mesh);
    const auto code = MeshLookupCode(mesh, spirv_version);
    MeshLookup lookup{harness, code};

    constexpr u32 boundary = 1U << 17;
    struct Case {
        u32 tasks;
        u32 live_task;
        u32 leading_groups;
    };
    for (const auto [tasks, live_task, leading_groups] :
         {Case{1, 0, 0}, Case{boundary - 1, boundary - 2, 0}, Case{boundary, boundary - 1, 0},
          Case{boundary + 1, boundary, 0}, Case{boundary + 1, boundary - 1, 1}}) {
        CAPTURE(tasks, live_task, leading_groups);
        const auto result = lookup.Run(tasks, live_task, leading_groups, block_words);
        for (u32 group = 0; group < leading_groups + LOOKUP_GROUPS; ++group) {
            const u32 base = group * block_words;
            const bool leading = group < leading_groups;
            CHECK(result[base] == (leading ? 0 : live_task));
            CHECK(result[base + 1] == (leading ? group : group - leading_groups));
        }
    }
}
