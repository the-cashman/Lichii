// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <stdexcept>
#include <span>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "common/logging.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "video_core/renderer_vulkan/vk_cooperative_hmma_test.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {
namespace {


using Shader::Backend::SPIRV::COOPERATIVE_HMMA_TEST_LANE_WORDS;

constexpr u32 LANES = GuestWarpSize;

float HalfToFloat(u16 half) {
    const u32 sign = static_cast<u32>(half & 0x8000) << 16;
    const u32 exponent = (half >> 10) & 0x1f;
    const u32 mantissa = half & 0x3ff;
    if (exponent == 0) {
        const float magnitude = static_cast<float>(mantissa) * 0x1p-24f;
        return std::bit_cast<float>(sign | std::bit_cast<u32>(magnitude));
    }
    if (exponent == 31) {
        return std::bit_cast<float>(sign | 0x7f800000 | (mantissa << 13));
    }
    return std::bit_cast<float>(sign | ((exponent + 112) << 23) | (mantissa << 13));
}

/// Rounds to the nearest half, ties to even.
u16 FloatToHalf(float value) {
    const u32 bits = std::bit_cast<u32>(value);
    const u16 sign = static_cast<u16>((bits >> 16) & 0x8000);
    const u32 magnitude = bits & 0x7fffffff;
    if (magnitude > 0x7f800000) {
        return sign | 0x7e00;
    }
    if (magnitude >= 0x477ff000) {
        return sign | 0x7c00;
    }
    if (magnitude < 0x38800000) {
        return sign | static_cast<u16>(std::nearbyint(std::bit_cast<float>(magnitude) * 0x1p24f));
    }
    const u32 rounded = magnitude + 0xfff + ((magnitude >> 13) & 1);
    return sign | static_cast<u16>((rounded - 0x38000000) >> 13);
}

u16 IntegerToHalf(s32 value) {
    return FloatToHalf(static_cast<float>(value));
}

u32 PackHalves(u16 low, u16 high) {
    return low | (static_cast<u32>(high) << 16);
}

struct Matrices {
    std::array<std::array<u16, 16>, 16> a{};
    std::array<std::array<u16, 8>, 16> b{};
    std::array<std::array<u16, 8>, 16> c{};
    std::array<std::array<u16, 8>, 16> d{};
};

/// D as Ampere's HMMA.F16 and the software helper compute it: each group of 8 products is added
/// to the accumulator in fp32, k in order, and the sum is rounded to fp16, k 0-7 then k 8-15.
void Multiply(Matrices& m) {
    for (size_t row = 0; row < 16; ++row) {
        for (size_t column = 0; column < 8; ++column) {
            float sum = HalfToFloat(m.c[row][column]);
            for (size_t group = 0; group < 2; ++group) {
                for (size_t k = group * 8; k < group * 8 + 8; ++k) {
                    sum = std::fma(HalfToFloat(m.a[row][k]), HalfToFloat(m.b[k][column]), sum);
                }
                m.d[row][column] = FloatToHalf(sum);
                sum = HalfToFloat(m.d[row][column]);
            }
        }
    }
}

template <typename Next>
Matrices MakeMatrices(Next&& next) {
    Matrices m;
    for (auto& row : m.a) {
        for (u16& value : row) {
            value = next(false);
        }
    }
    for (auto& row : m.b) {
        for (u16& value : row) {
            value = next(false);
        }
    }
    for (auto& row : m.c) {
        for (u16& value : row) {
            value = next(true);
        }
    }
    Multiply(m);
    return m;
}

/// Small integers, whose products and sums stay exact in half precision, so that only the layout
/// can change the results. Every element differs from most others, so that any misplaced element
/// changes them.
Matrices MakeLayoutMatrices() {
    u32 state = 0x2545f491;
    return MakeMatrices([&state](bool) {
        state = state * 1664525U + 1013904223U;
        return IntegerToHalf(static_cast<s32>((state >> 16) % 7) - 3);
    });
}

/// Integers whose sums are exact in fp32 but most of which half precision rounds (up to 12,800
/// for 8 products), so each rounding of the accumulator shows: after every product (an fp16
/// accumulator), once per 8 products (Ampere) or once per 16.
Matrices MakeRoundingMatrices(u32 seed) {
    u32 state = seed;
    return MakeMatrices([&state](bool accumulator) {
        state = state * 1664525U + 1013904223U;
        const u32 bits = state >> 8;
        return IntegerToHalf(accumulator ? static_cast<s32>(bits % 2049) - 1024
                                         : static_cast<s32>(bits % 81) - 40);
    });
}

/// Random halves between 1/8 and 4 in magnitude, with random signs.
Matrices MakeRandomMatrices(u32 seed) {
    u32 state = seed;
    return MakeMatrices([&state](bool) {
        state = state * 1664525U + 1013904223U;
        const u32 bits = state >> 8;
        const u32 exponent = 12 + (bits >> 10) % 5;
        return static_cast<u16>(((bits >> 16) & 1) << 15 | exponent << 10 | (bits & 0x3ff));
    });
}

/// Writes one lane's guest registers, in the layout of mma.m16n8k16: with g = lane / 4 and
/// t = lane % 4, a lane holds rows g and g + 8 of A, C and D, and column g of B.
void WriteLane(const Matrices& m, u32 lane, std::span<u32> words) {
    const size_t g = lane >> 2;
    const size_t t = lane & 3;
    const size_t k = t * 2;
    words[0] = PackHalves(m.a[g][k], m.a[g][k + 1]);
    words[1] = PackHalves(m.a[g + 8][k], m.a[g + 8][k + 1]);
    words[2] = PackHalves(m.a[g][k + 8], m.a[g][k + 9]);
    words[3] = PackHalves(m.a[g + 8][k + 8], m.a[g + 8][k + 9]);
    words[4] = PackHalves(m.b[k][g], m.b[k + 1][g]);
    words[5] = PackHalves(m.b[k + 8][g], m.b[k + 9][g]);
    words[6] = PackHalves(m.c[g][k], m.c[g][k + 1]);
    words[7] = PackHalves(m.c[g + 8][k], m.c[g + 8][k + 1]);
    words[8] = 0;
    words[9] = 0;
}

std::vector<u32> WriteWarps(std::span<const Matrices> warps) {
    std::vector<u32> words(warps.size() * LANES * COOPERATIVE_HMMA_TEST_LANE_WORDS);
    for (size_t warp = 0; warp < warps.size(); ++warp) {
        for (u32 lane = 0; lane < LANES; ++lane) {
            WriteLane(warps[warp], lane,
                      std::span{words}.subspan((warp * LANES + lane) *
                                                   COOPERATIVE_HMMA_TEST_LANE_WORDS,
                                               COOPERATIVE_HMMA_TEST_LANE_WORDS));
        }
    }
    return words;
}

bool SameHalf(u32 got, u16 want) {
    // A sum that cancels to zero may have either sign.
    return got == want || ((want & 0x7fff) == 0 && (got & 0x7fff) == 0);
}

/// The number of results of a warp that differ from D, and the lanes that hold any of them.
std::pair<u32, u32> CountWrong(const Matrices& m, std::span<const u32> words) {
    u32 wrong_halves = 0;
    u32 wrong_lanes = 0;
    for (u32 lane = 0; lane < LANES; ++lane) {
        const size_t g = lane >> 2;
        const size_t k = (lane & 3) * 2;
        const auto lane_words = words.subspan(lane * COOPERATIVE_HMMA_TEST_LANE_WORDS);
        const u32 d0 = lane_words[8];
        const u32 d1 = lane_words[9];
        const u32 wrong = !SameHalf(d0 & 0xffff, m.d[g][k]) + !SameHalf(d0 >> 16, m.d[g][k + 1]) +
                          !SameHalf(d1 & 0xffff, m.d[g + 8][k]) +
                          !SameHalf(d1 >> 16, m.d[g + 8][k + 1]);
        wrong_halves += wrong;
        wrong_lanes += wrong != 0;
    }
    return {wrong_halves, wrong_lanes};
}

std::span<const u32> WarpWords(std::span<const u32> words, size_t warp) {
    return words.subspan(warp * LANES * COOPERATIVE_HMMA_TEST_LANE_WORDS,
                         LANES * COOPERATIVE_HMMA_TEST_LANE_WORDS);
}

/// How long a self-test waits for its dispatch before it gives up.
constexpr u64 SUBMIT_TIMEOUT_NS = 10'000'000'000ULL;

/// What a test dispatch uses, held together so that a dispatch the GPU never finishes can keep
/// all of it. Members are destroyed in reverse order: the buffer before its allocator.
struct Resources {
    vk::ShaderModule module;
    vk::DescriptorSetLayout set_layout;
    vk::PipelineLayout layout;
    vk::Pipeline pipeline;
    vk::DescriptorPool pool;
    vk::DescriptorSets sets;
    std::unique_ptr<MemoryAllocator> allocator;
    vk::Buffer buffer;
    vk::CommandPool command_pool;
    vk::CommandBuffers command_buffers;
    vk::Fence fence;
};

/// Runs a test shader in its own submission over the words of one warp a workgroup. Throws when
/// the GPU does not finish it in time, so the caller keeps the shader emulation.
std::vector<u32> RunShader(const Device& device, std::span<const u32> code,
                           std::vector<u32> words) {
    const auto& logical = device.GetLogical();
    auto resources = std::make_unique<Resources>();
    auto& r = *resources;
    r.module = logical.CreateShaderModule(VkShaderModuleCreateInfo{
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .codeSize = code.size() * sizeof(u32),
        .pCode = code.data(),
    });
    const VkDescriptorSetLayoutBinding binding{
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .pImmutableSamplers = nullptr,
    };
    r.set_layout = logical.CreateDescriptorSetLayout(VkDescriptorSetLayoutCreateInfo{
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .bindingCount = 1,
            .pBindings = &binding,
        });
    const VkDescriptorSetLayout set_layout_handle = *r.set_layout;
    r.layout = logical.CreatePipelineLayout(VkPipelineLayoutCreateInfo{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .setLayoutCount = 1,
        .pSetLayouts = &set_layout_handle,
        .pushConstantRangeCount = 0,
        .pPushConstantRanges = nullptr,
    });
    r.pipeline = logical.CreateComputePipeline(VkComputePipelineCreateInfo{
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .stage{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .pNext = nullptr,
            .flags = VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = *r.module,
            .pName = "main",
            .pSpecializationInfo = nullptr,
        },
        .layout = *r.layout,
        .basePipelineHandle = VK_NULL_HANDLE,
        .basePipelineIndex = 0,
    });
    const VkDescriptorPoolSize pool_size{
        .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
    };
    r.pool = logical.CreateDescriptorPool(VkDescriptorPoolCreateInfo{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .pNext = nullptr,
        .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &pool_size,
    });
    r.sets = r.pool.Allocate(VkDescriptorSetAllocateInfo{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .pNext = nullptr,
        .descriptorPool = *r.pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &set_layout_handle,
    });
    const VkDescriptorSet set = r.sets[0];

    r.allocator = std::make_unique<MemoryAllocator>(device);
    r.buffer = r.allocator->CreateBuffer(
        VkBufferCreateInfo{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .size = words.size() * sizeof(u32),
            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
        },
        MemoryUsage::Download);

    const u32 warps = static_cast<u32>(words.size() / (LANES * COOPERATIVE_HMMA_TEST_LANE_WORDS));
    std::memcpy(r.buffer.Mapped().data(), words.data(), words.size() * sizeof(u32));
    r.buffer.Flush();

    const VkDescriptorBufferInfo buffer_info{
        .buffer = *r.buffer,
        .offset = 0,
        .range = VK_WHOLE_SIZE,
    };
    const VkWriteDescriptorSet write{
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .pNext = nullptr,
        .dstSet = set,
        .dstBinding = 0,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pImageInfo = nullptr,
        .pBufferInfo = &buffer_info,
        .pTexelBufferView = nullptr,
    };
    logical.UpdateDescriptorSets(write, {});

    // Its own submission: this runs while the renderer is being built, before the scheduler can
    // flush (it needs the query cache) and before anything else submits to the queue.
    r.command_pool = logical.CreateCommandPool(VkCommandPoolCreateInfo{
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .queueFamilyIndex = device.GetGraphicsFamily(),
    });
    r.command_buffers = r.command_pool.Allocate(1);
    const vk::CommandBuffer cmdbuf{r.command_buffers[0], device.GetDispatchLoader()};
    cmdbuf.Begin(VkCommandBufferBeginInfo{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = nullptr,
    });
    cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *r.pipeline);
    cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *r.layout, 0, set, {});
    cmdbuf.Dispatch(warps, 1, 1);
    const VkMemoryBarrier read_results{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    };
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                           read_results);
    cmdbuf.End();
    r.fence = logical.CreateFence(VkFenceCreateInfo{
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
    });
    const VkCommandBuffer submitted = *cmdbuf;
    const VkSubmitInfo submit{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = 0,
        .pWaitSemaphores = nullptr,
        .pWaitDstStageMask = nullptr,
        .commandBufferCount = 1,
        .pCommandBuffers = &submitted,
        .signalSemaphoreCount = 0,
        .pSignalSemaphores = nullptr,
    };
    vk::Check(device.GetGraphicsQueue().Submit(submit, *r.fence));
    const VkResult waited = r.fence.Wait(SUBMIT_TIMEOUT_NS);
    if (waited != VK_SUCCESS) {
        // The GPU may still run the dispatch: its objects must outlive it, so they are left
        // allocated for the rest of the session.
        static_cast<void>(resources.release());
        if (waited == VK_TIMEOUT) {
            throw std::runtime_error("the dispatch did not finish in 10 s");
        }
        vk::Check(waited);
    }

    r.buffer.Invalidate();
    std::memcpy(words.data(), r.buffer.Mapped().data(), words.size() * sizeof(u32));
    return words;
}

bool RunTest(const Device& device) {
    const std::vector<u32> code =
        Shader::Backend::SPIRV::EmitCooperativeHmmaTest(device.SupportedSpirvVersion());
    const Matrices matrices = MakeLayoutMatrices();
    const std::vector<u32> words = RunShader(device, code, WriteWarps({&matrices, 1}));
    const u32 wrong = CountWrong(matrices, words).second;
    if (wrong != 0) {
        LOG_WARNING(Render_Vulkan,
                    "Cooperative matrices lay out elements differently on this driver ({} of {} "
                    "lanes wrong): guest tensor operations stay in shader emulation",
                    wrong, LANES);
        return false;
    }
    LOG_INFO(Render_Vulkan, "Guest tensor operations run on cooperative matrices");
    return true;
}

// Warp 0 decides: integers that need rounding, compared bit for bit. The random warps after it
// compare with the software helper's arithmetic, whose fp32 sums the matrix hardware may order
// differently; they are logged.
constexpr u32 RANDOM_TILE_WARPS = 63;

bool RunTileTest(const Device& device) {
    const std::vector<u32> code =
        Shader::Backend::SPIRV::EmitCooperativeHmmaTileTest(device.SupportedSpirvVersion());
    std::vector<Matrices> warps{MakeRoundingMatrices(0x9e3779b9)};
    for (u32 warp = 0; warp < RANDOM_TILE_WARPS; ++warp) {
        warps.push_back(MakeRandomMatrices(0x2545f491 + warp * 0x6c8e9cf5));
    }
    const std::vector<u32> words = RunShader(device, code, WriteWarps(warps));
    const auto [rounding_wrong, rounding_lanes] = CountWrong(warps[0], WarpWords(words, 0));
    u32 random_wrong = 0;
    for (size_t warp = 1; warp < warps.size(); ++warp) {
        random_wrong += CountWrong(warps[warp], WarpWords(words, warp)).first;
    }
    const u32 random_results = RANDOM_TILE_WARPS * 16 * 8;
    if (rounding_wrong != 0) {
        LOG_WARNING(Render_Vulkan,
                    "8x8x8 cooperative matrices give other results than the guest's HMMA ({} of "
                    "128 results in {} lanes; {} of {} on random halves): guest tensor operations "
                    "stay in shader emulation",
                    rounding_wrong, rounding_lanes, random_wrong, random_results);
        return false;
    }
    LOG_INFO(Render_Vulkan,
             "Guest tensor operations run on 8x8x8 cooperative matrices ({} of {} results on "
             "random halves differ from the software helper)",
             random_wrong, random_results);
    return true;
}

} // Anonymous namespace

bool TestCooperativeHmma(const Device& device) {
    try {
        return RunTest(device);
    } catch (const std::exception& exception) {
        LOG_WARNING(Render_Vulkan,
                    "Cooperative matrix self-test failed ({}): guest tensor operations stay in "
                    "shader emulation",
                    exception.what());
        return false;
    }
}

bool TestCooperativeHmmaTiles(const Device& device) {
    try {
        return RunTileTest(device);
    } catch (const std::exception& exception) {
        LOG_WARNING(Render_Vulkan,
                    "8x8x8 cooperative matrix self-test failed ({}): guest tensor operations stay "
                    "in shader emulation",
                    exception.what());
        return false;
    }
}

} // namespace Vulkan
