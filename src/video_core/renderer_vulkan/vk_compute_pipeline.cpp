// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <limits>
#include <vector>

#include <boost/container/small_vector.hpp>
#include <fmt/format.h>

#include "video_core/nx2_profile.h"
#include "video_core/renderer_vulkan/pipeline_build_failure.h"
#include "video_core/renderer_vulkan/pipeline_build_trace.h"
#include "video_core/renderer_vulkan/pipeline_helper.h"
#include "video_core/renderer_vulkan/pipeline_optimization.h"
#include "video_core/renderer_vulkan/pipeline_statistics.h"
#include "video_core/renderer_vulkan/vk_buffer_cache.h"
#include "video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "video_core/renderer_vulkan/nx2_pipeline_stats.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_frame_dump.h"
#include "video_core/renderer_vulkan/vk_pipeline_binaries.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/shader_handle_program.h"
#include "video_core/shader_notify.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"
#include "video_core/gpu_logging/gpu_logging.h"
#include "common/logging.h"
#include "common/settings.h"
#include "shader_recompiler/exception.h"

namespace Vulkan {

using Shader::ImageBufferDescriptor;
using Shader::Backend::SPIRV::RESCALING_LAYOUT_WORDS_OFFSET;
using Tegra::Texture::TexturePair;

namespace {
std::vector<ByteAddressedRange> ByteAddressedMappedRanges(Tegra::MemoryManager& memory,
                                                        GPUVAddr address, u64 size) {
    if (size == 0 || address > (std::numeric_limits<u64>::max)() - size ||
        !memory.IsWithinGPUAddressRange(address + size - 1)) {
        throw Shader::RuntimeError("Unknown packed surface access range {:#x}+{:#x}", address, size);
    }
    std::vector<ByteAddressedRange> ranges;
    while (size != 0) {
        const u64 count{(std::min)(size, 0x1000 - (address & 0xfff))};
        const auto mapped{memory.GpuToCpuAddress(address)};
        if (!mapped || *mapped > (std::numeric_limits<u64>::max)() - count) {
            throw Shader::RuntimeError("Unmapped packed surface access range at {:#x}", address);
        }
        if (!ranges.empty() && ranges.back().address + ranges.back().size == *mapped) {
            ranges.back().size += count;
        } else {
            ranges.push_back({*mapped, count});
        }
        address += count;
        size -= count;
    }
    return ranges;
}

// EDEN_NX2_UPSCALER_TRACE=1 waits for the first native dispatch using subgroup shuffles (software
// HMMA) at or after frame EDEN_NX2_UPSCALER_TRACE_FRAME (default 600), then logs the resources of
// every native compute dispatch in the next EDEN_NX2_UPSCALER_TRACE_FRAMES frames (default 3), at
// most 4000 lines. It prints guest addresses and hashes of constant data, never the data.
struct UpscalerTrace {
    bool enabled{};
    u64 first_frame{};
    u64 frames{};
    u64 armed_frame{};
    bool armed{};
    std::atomic<u64> frame{};
    u32 lines{};
};

UpscalerTrace& GetUpscalerTrace() {
    static UpscalerTrace trace{[] {
        const auto number{[](const char* name, u64 fallback) {
            const char* const value{std::getenv(name)};
            return value ? u64{std::strtoull(value, nullptr, 10)} : fallback;
        }};
        const char* const enabled{std::getenv("EDEN_NX2_UPSCALER_TRACE")};
        return UpscalerTrace{
            .enabled = enabled != nullptr && *enabled != '\0' && *enabled != '0',
            .first_frame = number("EDEN_NX2_UPSCALER_TRACE_FRAME", 600),
            .frames = number("EDEN_NX2_UPSCALER_TRACE_FRAMES", 3),
        };
    }()};
    return trace;
}

u64 HashGuestMemory(Tegra::MemoryManager& memory, GPUVAddr address, u32 size) {
    std::vector<u8> bytes(size);
    memory.ReadBlockUnsafe(address, bytes.data(), bytes.size());
    u64 hash{0xcbf29ce484222325ULL};
    for (const u8 byte : bytes) {
        hash = (hash ^ byte) * 0x100000001b3ULL;
    }
    return hash;
}

void TraceUpscalerDispatch(UpscalerTrace& trace, const Shader::Info& info, u64 shader_hash,
                           Tegra::Engines::KeplerCompute& kepler_compute,
                           Tegra::MemoryManager& gpu_memory, BufferCache& buffer_cache,
                           TextureCache& texture_cache,
                           std::span<const VideoCommon::ImageViewInOut> views) {
    static constexpr u32 LINE_LIMIT = 4000;
    const auto log{[&trace](std::string_view line) {
        if (trace.lines++ < LINE_LIMIT) {
            LOG_INFO(Render_Vulkan, "Upscaler trace {}", line);
        }
    }};
    const auto& qmd{kepler_compute.launch_description};
    const auto& cbuf0{qmd.const_buffer_config[0]};
    const bool has_cbuf0{(qmd.const_buffer_enable_mask & 1) != 0 && cbuf0.size != 0 &&
                         gpu_memory.IsFullyMappedRange(cbuf0.Address(), cbuf0.size)};
    log(fmt::format("f={} prog={:#x} hash={:016x} grid={}x{}x{} block={}x{}x{} cb0={:#x}+{:#x} "
                    "cb0_fnv={:016x}",
                    trace.frame.load(std::memory_order_relaxed),
                    kepler_compute.regs.code_loc.Address(), shader_hash, qmd.grid_dim_x.Value(),
                    qmd.grid_dim_y.Value(), qmd.grid_dim_z.Value(), qmd.block_dim_x.Value(),
                    qmd.block_dim_y.Value(), qmd.block_dim_z.Value(), cbuf0.Address(),
                    cbuf0.size.Value(),
                    has_cbuf0 ? HashGuestMemory(gpu_memory, cbuf0.Address(), cbuf0.size) : 0));

    struct Range {
        GPUVAddr begin;
        GPUVAddr end;
    };
    std::vector<Range> ssbos;
    for (size_t index = 0; index < info.storage_buffers_descriptors.size(); ++index) {
        const auto& desc{info.storage_buffers_descriptors[index]};
        GPUVAddr slot{qmd.const_buffer_config[desc.cbuf_index].Address() + desc.cbuf_offset};
        if (desc.indirect_offset != ~0U) {
            slot = gpu_memory.Read<u64>(slot) + desc.indirect_offset;
        }
        const GPUVAddr address{gpu_memory.Read<u64>(slot)};
        const auto device_address{address ? gpu_memory.GpuToCpuAddress(address) : std::nullopt};
        u32 size{};
        if (device_address) {
            const u32 layout_size{static_cast<u32>(gpu_memory.GetMemoryLayoutSize(address))};
            const u64 next{gpu_memory.Read<u64>(slot + 8)};
            const bool next_is_size{(next >> 32) == 0 && static_cast<u32>(next) != 0 &&
                                    static_cast<u32>(next) <= layout_size};
            size = next_is_size ? static_cast<u32>(next) : (std::min)(layout_size, 8U << 20);
        }
        ssbos.push_back({address, address + size});
        log(fmt::format("  ssbo{} cb{}+{:#x} {} va={:#x} size={:#x}{} image_gpu_dirty={} "
                        "buffer_gpu_dirty={}",
                        index, desc.cbuf_index, desc.cbuf_offset, desc.is_written ? "w" : "r",
                        address, size, device_address ? "" : " null",
                        device_address && texture_cache.IsRegionGpuModified(*device_address, size),
                        device_address && buffer_cache.IsRegionGpuModified(*device_address, size)));
    }

    size_t view_index{};
    const auto log_views{[&](const auto& descriptors, std::string_view kind) {
        for (const auto& desc : descriptors) {
            for (u32 element = 0; element < desc.count; ++element, ++view_index) {
                const auto& view{texture_cache.GetImageView(views[view_index].id)};
                const auto* const image{view.BackingImage()};
                std::string aliases;
                if (image) {
                    const GPUVAddr end{image->gpu_addr + image->guest_size_bytes};
                    for (size_t ssbo = 0; ssbo < ssbos.size(); ++ssbo) {
                        if (ssbos[ssbo].begin < end && image->gpu_addr < ssbos[ssbo].end) {
                            aliases += fmt::format(" alias=ssbo{}", ssbo);
                        }
                    }
                }
                log(fmt::format("  {}{} cb{}+{:#x} tic={} {} va={:#x} size={:#x} {}x{} fmt={}{}",
                                kind, view_index, desc.cbuf_index, desc.cbuf_offset,
                                views[view_index].index, image ? "" : "null",
                                image ? image->gpu_addr : 0, image ? image->guest_size_bytes : 0,
                                view.size.width, view.size.height,
                                static_cast<u32>(view.format), aliases));
            }
        }
    }};
    log_views(info.texture_buffer_descriptors, "texbuf");
    log_views(info.image_buffer_descriptors, "imgbuf");
    log_views(info.texture_descriptors, "tex");
    log_views(info.image_descriptors, "img");
}
} // namespace

void ComputePipeline::TickUpscalerTrace() {
    auto& trace{GetUpscalerTrace()};
    if (trace.enabled) {
        if (trace.frame.fetch_add(1, std::memory_order_relaxed) == 0) {
            LOG_INFO(Render_Vulkan, "Upscaler trace enabled, arming from frame {}",
                     trace.first_frame);
        }
    }
}

ComputePipeline::ComputePipeline(const Device& device_, Scheduler& scheduler, vk::PipelineCache& pipeline_cache_,
                                 PipelineBinaries* binaries_, u64 binary_key_,
                                 DescriptorPool& descriptor_pool,
                                 GuestDescriptorQueue& guest_descriptor_queue_,
                                 DescriptorBufferRing& descriptor_buffer_ring_,
                                 const PipelineBuildQueue& build_queue,
                                 PipelineStatistics* pipeline_statistics,
                                 VideoCore::ShaderNotify* shader_notify, const Shader::Info& info_,
                                 vk::ShaderModule spv_module_, u64 shader_hash_,
                                 std::vector<u8> kept_spirv_,
                                 std::function<vk::ShaderModule(std::vector<u8>&, bool&)> emit)
    : device{device_},
      pipeline_cache(pipeline_cache_), binaries{binaries_}, binary_key{binary_key_},
      guest_descriptor_queue{guest_descriptor_queue_},
      descriptor_buffer_ring{descriptor_buffer_ring_}, info{info_},
      uses_cooperative_matrix{info_.uses_cooperative_matrix}, shader_hash{shader_hash_},
      spv_module(std::move(spv_module_)),
      kept_spirv(std::move(kept_spirv_)) {
    if (shader_notify) {
        shader_notify->MarkShaderBuilding();
        build_notify = shader_notify;
    }
    std::copy_n(info.constant_buffer_used_sizes.begin(), uniform_buffer_sizes.size(),
                uniform_buffer_sizes.begin());
    num_descriptor_entries = NumDescriptorEntries(info);
    unlend_ok =
        info.texture_buffer_descriptors.empty() && info.image_buffer_descriptors.empty() &&
        std::ranges::none_of(info.image_descriptors, &Shader::ImageDescriptor::is_byte_addressed) &&
        !GetUpscalerTrace().enabled;
    const auto add_handle_cbufs = [this](const auto& descriptors) {
        for (const auto& desc : descriptors) {
            if constexpr (requires { desc.handle_program; }) {
                if (desc.handle_program != ~0U) {
                    handle_cbufs = ~0U;
                    dynamic_handle_cbufs = ~0U;
                    continue;
                }
            }
            if constexpr (requires { desc.secondary_cbuf_index; }) {
                if (desc.has_secondary) {
                    if (desc.secondary_cbuf_index < 32) {
                        handle_cbufs |= 1U << desc.secondary_cbuf_index;
                        handle_cbuf_ranges.push_back(
                            {desc.secondary_cbuf_index, desc.secondary_cbuf_offset, sizeof(u32)});
                    } else {
                        handle_cbufs = ~0U;
                        dynamic_handle_cbufs = ~0U;
                    }
                }
            }
            if (desc.cbuf_index < 32) {
                handle_cbufs |= 1U << desc.cbuf_index;
                u32 bytes = 2 * sizeof(u64); // SSBO descriptor (addr + size)
                if constexpr (requires { desc.size_shift; }) {
                    bytes = desc.count == 0
                                ? 0U
                                : ((desc.count - 1) << desc.size_shift) + sizeof(u32);
                }
                if (bytes != 0) {
                    handle_cbuf_ranges.push_back({desc.cbuf_index, desc.cbuf_offset, bytes});
                }
            } else {
                handle_cbufs = ~0U;
                dynamic_handle_cbufs = ~0U;
            }
        }
    };
    add_handle_cbufs(info.storage_buffers_descriptors);
    add_handle_cbufs(info.texture_descriptors);
    add_handle_cbufs(info.image_descriptors);

    DescriptorLayoutBuilder builder{device};
    builder.Add(info, VK_SHADER_STAGE_COMPUTE_BIT);

    uses_push_descriptor = builder.CanUsePushDescriptor();
    uses_descriptor_buffer = builder.CanUseDescriptorBuffer() && descriptor_buffer_ring.IsValid();
    PipelineLayoutCache& layouts{descriptor_pool.LayoutCache()};
    const PipelineLayoutCache::Entry* layout{
        &builder.GetLayouts(layouts, uses_push_descriptor, uses_descriptor_buffer)};
    if (uses_descriptor_buffer) {
        descriptor_buffer_layout = builder.MakeDescriptorBufferLayout(*layout->set);
        if (!descriptor_buffer_ring.CanAllocate(descriptor_buffer_layout.size)) {
            LOG_DEBUG(Render_Vulkan,
                        "Compute shader {:016X} needs {} descriptor bytes per dispatch, falling "
                        "back to sets",
                        shader_hash, descriptor_buffer_layout.size);
            uses_descriptor_buffer = false;
            descriptor_buffer_layout = {};
            layout = &builder.GetLayouts(layouts, false);
        }
    }
    descriptor_set_layout = *layout->set;
    pipeline_layout = *layout->pipeline;
    if (!uses_descriptor_buffer) {
        descriptor_update_template =
            builder.CreateTemplate(descriptor_set_layout, pipeline_layout, uses_push_descriptor);
        if (!uses_push_descriptor) {
            descriptor_allocator =
                descriptor_pool.Allocator(device, scheduler, descriptor_set_layout, info,
                                          builder.UsesUpdateAfterBindPool());
        }
    }

    auto func{[this, shader_notify, pipeline_statistics] {
        const VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT subgroup_size_ci{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO_EXT,
            .pNext = nullptr,
            .requiredSubgroupSize = GuestWarpSize,
        };
        // Only warp-level ops observe the subgroup size. Forcing 32 on other shaders makes Intel
        // compile SIMD32, which can spill a register-heavy kernel for minutes (Mario Kart World).
        // A shader whose divergent barrier lost its execution barrier relies on a whole warp
        // running in step: at a smaller subgroup size it reads stale shared memory, which shows as
        // banding over the image in Mario Kart World on Intel's Windows driver. So does one that
        // reads shared words other threads of its warp stored with no barrier between.
        const bool uses_warp_ops = info.demoted_conditional_barrier ||
                                   info.orders_warp_shared_memory || info.uses_subgroup_vote ||
                                   info.uses_subgroup_invocation_id ||
                                   info.uses_subgroup_shuffles || info.uses_subgroup_mask ||
                                   info.uses_quad_shuffles || info.uses_fswzadd ||
                                   uses_cooperative_matrix;
        VkPipelineCreateFlags flags{};
        if (device.IsKhrPipelineExecutablePropertiesEnabled() && Settings::values.renderer_debug.GetValue()) {
            flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
        }
        if (uses_descriptor_buffer) {
            flags |= VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
        }
        if (BuildsUnoptimized(device.GetDriverID(), shader_hash)) {
            flags |= VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT;
        }
        const VkComputePipelineCreateInfo compute_ci{
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .pNext = nullptr,
            .flags = flags,
            .stage{
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .pNext = device.IsExtSubgroupSizeControlSupported() && uses_warp_ops &&
                                 device.IsGuestWarpSizeSupported(VK_SHADER_STAGE_COMPUTE_BIT)
                             ? &subgroup_size_ci
                             : nullptr,
                .flags = ComputeStageCreateFlags(uses_cooperative_matrix),
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = *spv_module,
                .pName = "main",
                .pSpecializationInfo = nullptr,
            },
            .layout = pipeline_layout,
            .basePipelineHandle = 0,
            .basePipelineIndex = 0,
        };
        try {
            const std::array<u64, 1> traced{shader_hash};
            const bool unoptimized = (flags & VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT) != 0;
            const auto trace_begin = std::chrono::steady_clock::now();
            TracePipelineBuild("BEGIN", "compute", shader_hash, traced, unoptimized);
            const auto driver_begin = Nx2Stats::Clock::now();
            pipeline = binaries ? binaries->CreateComputePipeline(compute_ci, *pipeline_cache,
                                                                  binary_key)
                                : device.GetLogical().CreateComputePipeline(compute_ci,
                                                                            *pipeline_cache);
            if (Nx2Stats::Enabled()) {
                const auto driver_time = Nx2Stats::Clock::now() - driver_begin;
                Nx2Stats::Add(Nx2Stats::Phase::CsDriver, driver_time);
                if (Nx2Stats::Level() >= 2) {
                    LOG_INFO(Render_Vulkan, "NX2STATS cs-driver {:016x}: {:.2f} ms", shader_hash,
                             Nx2Stats::Ms(driver_time));
                }
            }
            TracePipelineBuild("END", "compute", shader_hash, traced, unoptimized,
                               std::chrono::duration<double, std::milli>(
                                   std::chrono::steady_clock::now() - trace_begin)
                                   .count());
        } catch (const vk::Exception& exception) {
            LOG_CRITICAL(Render_Vulkan, "Driver rejected compute shader {:016X}: {}", shader_hash,
                         exception.what());
            ReportPipelineBuildFailure(exception.GetResult());
            std::scoped_lock lock{build_mutex};
            is_built = true;
            build_condvar.notify_all();
            if (shader_notify) {
                NotifyBuilt();
            }
            return;
        }

        // Log compute pipeline creation
        if (GPU::Logging::IsActive()) {
            GPU::Logging::GPULogger::GetInstance().LogPipelineStateChange(
                "ComputePipeline created"
            );
        }

        if (pipeline_statistics) {
            pipeline_statistics->Collect(device, *pipeline);
        }
        // Nothing reads the module once the pipeline exists; the driver keeps its SPIR-V while it
        // lives.
        spv_module.reset();
        std::scoped_lock lock{build_mutex};
        is_built = true;
        build_condvar.notify_all();
        if (shader_notify) {
            NotifyBuilt();
        }
    }};
    build_task = std::move(func);
    if (build_queue.jobs) {
        jobs = build_queue.jobs;
        VideoCommon::ShaderJob build_job{
            .priority = VideoCommon::ShaderJobPriority::Soon,
            .cpu_bytes = build_queue.cpu_bytes,
            .driver_bytes = build_queue.driver_bytes,
        };
        if (emit) {
            // The SPIR-V is emitted first, in the job's CPU stage (shader cache v2)
            build_job.cpu = [this, shader_notify, emit = std::move(emit)](
                                VideoCommon::ShaderJobContext&) -> VideoCommon::ShaderDriverStage {
                // A pipeline that fails here is built without a VkPipeline: its dispatches are
                // skipped, as for one the driver rejects
                const auto fail = [&](const char* what) {
                    LOG_ERROR(Render_Vulkan,
                              "Compute pipeline compilation failed shader={:#016x}: {}",
                              shader_hash, what);
                    std::scoped_lock lock{build_mutex};
                    is_built = true;
                    build_condvar.notify_all();
                    if (shader_notify) {
                        NotifyBuilt();
                    }
                };
                try {
                    // The emission's cooperative matrices (which need full subgroups) go to the
                    // build's own flag, not to info: the render thread copies info meanwhile
                    // (FinishConfigure's shadow path) before it waits for this build.
                    spv_module = emit(kept_spirv, uses_cooperative_matrix);
                } catch (const std::exception& exception) {
                    fail(exception.what());
                    return {};
                } catch (...) {
                    fail("unknown exception");
                    return {};
                }
                return [this] { RunBuild(); };
            };
        } else {
            build_job.driver = [this] { RunBuild(); };
        }
        job = jobs->Submit(std::move(build_job));
    } else if (!build_queue.owner_builds) {
        RunBuild();
    }
}

ComputePipeline::~ComputePipeline() {
    if (jobs) {
        // Nothing needs a pipeline that goes: a build still queued is dropped.
        jobs->Cancel(job);
        job.Wait();
    }
    // A dropped build never ran, and never counted itself as done.
    NotifyBuilt();
}

void ComputePipeline::NotifyBuilt() noexcept {
    if (build_notify != nullptr && !build_notified.exchange(true)) {
        build_notify->MarkShaderComplete();
    }
}

void ComputePipeline::RunBuild() {
    // A draw or dispatch that needs the pipeline builds it on the scheduler thread instead of
    // waiting for the worker queue, which can hold hundreds of builds, to reach it.
    if (build_claimed.exchange(true)) {
        return;
    }
    build_task();
    build_task = nullptr;
}

bool ComputePipeline::CanReplaceOcarinaUpscale() const {
    return !info.stores_global_memory &&
           info.image_buffer_descriptors.empty() && info.image_descriptors.size() == 1 &&
           info.image_descriptors.front().count == 1 && info.image_descriptors.front().is_written &&
           !info.image_descriptors.front().is_read && !info.image_descriptors.front().is_byte_addressed &&
           std::ranges::none_of(info.storage_buffers_descriptors, &Shader::StorageBufferDescriptor::is_written);
}

bool ComputePipeline::WaitBuilt(std::chrono::microseconds timeout) {
    if (jobs) {
        jobs->Promote(job, VideoCommon::ShaderJobPriority::NeedNow);
    }
    std::unique_lock lock{build_mutex};
    return build_condvar.wait_for(lock, timeout,
                                  [this] { return is_built.load(std::memory_order::relaxed); });
}

ComputePipeline::ConfigureResult ComputePipeline::Configure(
    Tegra::Engines::KeplerCompute& kepler_compute, Tegra::MemoryManager& gpu_memory,
    Scheduler& scheduler, BufferCache& buffer_cache, TextureCache& texture_cache,
    TextureCacheRuntime& texture_runtime, PipelineCache& pipelines,
    std::optional<ByteAddressedShadow>& shadow, BindCommand* deferred_bind) {
    shadow.reset();
    guest_descriptor_queue.Acquire(scheduler, num_descriptor_entries, uses_descriptor_buffer);

    using VideoCommon::Nx2Profile::Zone;
    std::optional<VideoCommon::Nx2Profile::Scope> part;
    part.emplace(Zone::ComputeStorage);
    buffer_cache.SetComputeUniformBufferState(info.constant_buffer_mask, &uniform_buffer_sizes);
    buffer_cache.UnbindComputeStorageBuffers();
    size_t ssbo_index{};
    for (const auto& desc : info.storage_buffers_descriptors) {
        ASSERT(desc.count == 1);
        buffer_cache.BindComputeStorageBuffer(ssbo_index, desc.cbuf_index, desc.cbuf_offset,
                                              desc.is_written, desc.indirect_offset,

                                              desc.write_extent);
        ++ssbo_index;
    }

    part.emplace(Zone::ComputeImages);
    texture_cache.SynchronizeDescriptors(true);

    boost::container::small_vector<VideoCommon::ImageViewInOut, 64> views;
    boost::container::small_vector<VideoCommon::SamplerId, 64> samplers;

    const auto& qmd{kepler_compute.launch_description};
    const auto& cbufs{qmd.const_buffer_config};
    const bool via_header_index{qmd.linked_tsc != 0};
    const auto cbuf_address{[&](u32 cbuf) -> GPUVAddr {
        return cbuf < cbufs.size() && ((qmd.const_buffer_enable_mask >> cbuf) & 1) != 0
                   ? cbufs[cbuf].Address()
                   : GPUVAddr{};
    }};
    const auto read_handle{[&](const auto& desc, u32 index) {
        if (desc.handle_program != ~0U) {
            // Read by the shader from a storage buffer: computed for this dispatch.
            return TexturePair(VideoCommon::EvaluateTextureHandle(
                                   info, desc.handle_program, gpu_memory, cbuf_address,
                                   device.GetStorageBufferAlignment(), index),
                               via_header_index);
        }
        ASSERT(((qmd.const_buffer_enable_mask >> desc.cbuf_index) & 1) != 0);
        const u32 index_offset{index << desc.size_shift};
        const u32 offset{desc.cbuf_offset + index_offset};
        const GPUVAddr addr{cbufs[desc.cbuf_index].Address() + offset};
        if constexpr (std::is_same_v<decltype(desc), const Shader::TextureDescriptor&> ||
                      std::is_same_v<decltype(desc), const Shader::TextureBufferDescriptor&>) {
            if (desc.has_secondary) {
                ASSERT(((qmd.const_buffer_enable_mask >> desc.secondary_cbuf_index) & 1) != 0);
                const u32 secondary_offset{desc.secondary_cbuf_offset};
                const GPUVAddr separate_addr{cbufs[desc.secondary_cbuf_index].Address() +
                                             secondary_offset};
                const u32 lhs_raw{gpu_memory.Read<u32>(addr) << desc.shift_left};
                const u32 rhs_raw{gpu_memory.Read<u32>(separate_addr) << desc.secondary_shift_left};
                return TexturePair(lhs_raw | rhs_raw, via_header_index);
            }
        }
        return TexturePair(gpu_memory.Read<u32>(addr), via_header_index);
    }};
    const auto add_image{[&](const auto& desc, bool blacklist) {
        for (u32 index = 0; index < desc.count; ++index) {
            const auto handle{read_handle(desc, index)};
            views.push_back({
                .index = handle.first,
                .blacklist = blacklist,
                .id = {},
            });
        }
    }};
    for (const auto& desc : info.texture_buffer_descriptors) {
        add_image(desc, false);
    }
    for (const auto& desc : info.image_buffer_descriptors) {
        add_image(desc, false);
    }
    u32 texture{};
    for (const auto& desc : info.texture_descriptors) {
        if (desc.count > 1 && desc.handle_program != ~0U) {
            // A table of handles the shader indexes, read in one go; elements repeating a
            // sampler share its lookup.
            const size_t first{views.size()};
            u32 last_sampler_index{~0U};
            VideoCommon::SamplerId sampler{};
            VideoCommon::EvaluateTextureHandles(
                info, desc.handle_program, gpu_memory, cbuf_address,
                device.GetStorageBufferAlignment(), desc.count, [&](u32, u32 raw) {
                    const auto handle{TexturePair(raw, via_header_index)};
                    views.push_back({handle.first});
                    if (handle.second != last_sampler_index) {
                        sampler = texture_cache.GetSamplerId(handle.second, true);
                        last_sampler_index = handle.second;
                    }
                    samplers.push_back(sampler);
                });
            if (VideoCommon::HandleTableNotes::Wanted()) {
                std::vector<u32> tics(desc.count);
                for (u32 index = 0; index < desc.count; ++index) {
                    tics[index] = views[first + index].index;
                }
                VideoCommon::HandleTableNotes::Note(shader_hash, texture, tics);
            }
            ++texture;
            continue;
        }
        for (u32 index = 0; index < desc.count; ++index) {
            const auto handle{VideoCommon::HandleIsStoragePointer(info, desc, index)
                                  ? VideoCommon::NULL_TEXTURE_HANDLE
                                  : read_handle(desc, index)};
            views.push_back({handle.first});

            VideoCommon::SamplerId sampler = texture_cache.GetSamplerId(handle.second, true);
            samplers.push_back(sampler);
        }
        ++texture;
    }
    for (const auto& desc : info.image_descriptors) {
        add_image(desc, desc.is_written);
    }
    texture_cache.FillImageViews(std::span(views.data(), views.size()), true);
    if (auto& trace{GetUpscalerTrace()}; trace.enabled && kepler_compute.IsNativeMode()) {
        const u64 frame{trace.frame.load(std::memory_order_relaxed)};
        if (!trace.armed && frame >= trace.first_frame && info.uses_subgroup_shuffles) {
            trace.armed = true;
            trace.armed_frame = frame;
            LOG_INFO(Render_Vulkan, "Upscaler trace armed at frame {} by {:016x}", frame,
                     shader_hash);
        }
        if (trace.armed && frame > trace.armed_frame && frame <= trace.armed_frame + trace.frames) {
            TraceUpscalerDispatch(trace, info, shader_hash, kepler_compute, gpu_memory,
                                  buffer_cache, texture_cache, views);
        }
    }

    if (RecordingSampledTextures() || deferred_bind) {
        sampled_images.clear();
        const size_t first = Shader::NumDescriptors(info.texture_buffer_descriptors) +
                             Shader::NumDescriptors(info.image_buffer_descriptors);
        for (size_t index = first; index < first + Shader::NumDescriptors(info.texture_descriptors);
             ++index) {
            sampled_images.push_back({views[index].index, views[index].id, samplers[index - first]});
        }
    }

    std::optional<size_t> shadow_index;
    size_t image_index{Shader::NumDescriptors(info.texture_buffer_descriptors) +
                       Shader::NumDescriptors(info.image_buffer_descriptors) +
                       Shader::NumDescriptors(info.texture_descriptors)};
    written_images.clear();
    for (const auto& desc : info.image_descriptors) {
        for (u32 i = 0; i < desc.count; ++i, ++image_index) {
            if (desc.is_written) {
                written_images.push_back(views[image_index].id);
            }
            const auto& view{texture_cache.GetImageView(views[image_index].id)};
            if (!desc.is_byte_addressed || view.format != PixelFormat::R16_FLOAT) {
                continue;
            }
            if (shadow_index || !kepler_compute.IsNativeMode() ||
                kepler_compute.GetIndirectComputeAddress() || desc.count != 1 ||
                desc.is_read || !desc.is_written || desc.type != Shader::TextureType::Color2D ||
                desc.format != Shader::ImageFormat::R32_UINT || info.uses_global_memory) {
                throw Shader::RuntimeError("Unsupported packed R16 surface dispatch or unbounded global access");
            }
            shadow_index = image_index;
        }
    }
    if (shadow_index) {
        const auto max_dim{device.GetMaxComputeWorkGroupCount()};
        if (qmd.grid_dim_x == 0 || qmd.grid_dim_y == 0 || qmd.grid_dim_z == 0 ||
            qmd.grid_dim_x > max_dim[0] || qmd.grid_dim_y > max_dim[1] ||
            qmd.grid_dim_z > max_dim[2]) {
            throw Shader::RuntimeError("Invalid packed R16 surface dispatch dimensions");
        }
        const auto& target_view{texture_cache.GetImageView(views[*shadow_index].id)};
        const auto* target{target_view.BackingImage()};
        if (!target) {
            throw Shader::RuntimeError("Unknown packed R16 surface backing");
        }
        const auto target_ranges{ByteAddressedMappedRanges(gpu_memory, target->gpu_addr,
                                                          target->guest_size_bytes)};
        for (size_t i = 0; i < views.size(); ++i) {
            if (i == *shadow_index) {
                continue;
            }
            const auto& view{texture_cache.GetImageView(views[i].id)};
            if (view.IsBuffer()) {
                continue;
            }
            const auto* image{view.BackingImage()};
            if (!image) {
                throw Shader::RuntimeError("Unknown packed R16 surface peer image at binding {}", i);
            }
            for (const auto& a : target_ranges) {
                for (const auto& b : ByteAddressedMappedRanges(gpu_memory, image->gpu_addr,
                                                               image->guest_size_bytes)) {
                    if (a.Overlaps(b)) {
                        throw Shader::RuntimeError("Aliased packed R16 surface peer image at binding {}", i);
                    }
                }
            }
        }
        image_index = Shader::NumDescriptors(info.texture_buffer_descriptors) +
                      Shader::NumDescriptors(info.image_buffer_descriptors) +
                      Shader::NumDescriptors(info.texture_descriptors);
        for (const auto& desc : info.image_descriptors) {
            for (u32 i = 0; i < desc.count; ++i, ++image_index) {
                if (image_index != *shadow_index) {
                    static_cast<void>(texture_cache.GetImageView(views[image_index].id)
                        .StorageView(desc.type, desc.format, desc.is_byte_addressed,
                                     desc.read_format));
                }
            }
        }
        shadow = texture_runtime.CreateByteAddressedShadow(target_view);
    }

    buffer_cache.UnbindComputeTextureBuffers();
    size_t index{};
    const auto add_buffer{[&](const auto& desc) {
        constexpr bool is_image = std::is_same_v<decltype(desc), const ImageBufferDescriptor&>;
        for (u32 i = 0; i < desc.count; ++i) {
            bool is_written{false};
            if constexpr (is_image) {
                is_written = desc.is_written;
            }
            ImageView& image_view = texture_cache.GetImageView(views[index].id);
            PixelFormat format{image_view.format};
            if constexpr (is_image) {
                if (const auto explicit_format{PixelFormatFromImageFormat(desc.format)}) {
                    format = *explicit_format;
                }
            }
            buffer_cache.BindComputeTextureBuffer(index, image_view.GpuAddr(),
                                                  image_view.BufferSize(), format,
                                                  is_written, is_image);
            ++index;
        }
    }};
    std::ranges::for_each(info.texture_buffer_descriptors, add_buffer);
    std::ranges::for_each(info.image_buffer_descriptors, add_buffer);

    // Decided before the bindings below mark the outputs GPU-written.
    if (!is_built.load(std::memory_order::relaxed) && kepler_compute.IsNativeMode()) {
        const bool images_hold_shader_writes =
            std::ranges::all_of(written_images, [&](VideoCommon::ImageViewId id) {
                return texture_cache.StorageViewHoldsShaderWrites(id);
            });
        if (pipelines.SkipUnbuiltDispatch(
                *this, images_hold_shader_writes && buffer_cache.ComputeWritesHoldGpuData())) {
            return ConfigureResult::Skipped;
        }
    }

    part.emplace(Zone::ComputeBuffers);
    {
        const BufferArena::SideScope side;
        buffer_cache.UpdateComputeBuffers();
        buffer_cache.BindHostComputeBuffers();
    }
    if (buffer_cache.any_buffer_uploaded) {
        buffer_cache.runtime.PostCopyBarrier();
        buffer_cache.any_buffer_uploaded = false;
    }
    part.reset();

    if (guest_descriptor_queue.HasRejectedTexelBuffer()) {
        return ConfigureResult::Failed;
    }

    // The dispatch records its bindings now, so the views it binds are stamped for this tick; a
    // batch a later call abandons releases them when the queue is next acquired.
    guest_descriptor_queue.RestampTexelViews(buffer_cache.runtime.Arena().Now());
    return FinishConfigure(scheduler, texture_cache, std::span(views.data(), views.size()),
                           std::span(samplers.data(), samplers.size()), shadow, shadow_index,
                           deferred_bind);
}

void ComputePipeline::ConfigureBack(Tegra::Engines::KeplerCompute& kepler_compute,
                                    Tegra::MemoryManager& gpu_memory, BufferCache& buffer_cache,
                                    BackHalf& half, GuestDescriptorQueue& capture) {
    using VideoCommon::Nx2Profile::Zone;
    std::optional<VideoCommon::Nx2Profile::Scope> part;
    part.emplace(Zone::ComputeStorage);
    buffer_cache.SetComputeUniformBufferState(info.constant_buffer_mask, &uniform_buffer_sizes);
    buffer_cache.UnbindComputeStorageBuffers();
    size_t ssbo_index{};
    for (const auto& desc : info.storage_buffers_descriptors) {
        ASSERT(desc.count == 1);
        buffer_cache.BindComputeStorageBuffer(ssbo_index, desc.cbuf_index, desc.cbuf_offset,
                                              desc.is_written, desc.indirect_offset,
                                              desc.write_extent);
        ++ssbo_index;
    }

    part.emplace(Zone::ComputeImages);
    const auto& qmd{kepler_compute.launch_description};
    const auto& cbufs{qmd.const_buffer_config};
    const auto read_u32{[&](GPUVAddr addr) -> u32 {
        const u32 offset = static_cast<u32>(addr & 0xfff);
        if (offset <= 0xffc) [[likely]] {
            if (const u8* const p = buffer_cache.LookupGpuPageHost(addr & ~GPUVAddr{0xfff}))
                [[likely]] {
                u32 value;
                std::memcpy(&value, p + offset, sizeof(value));
                return value;
            }
        }
        return gpu_memory.Read<u32>(addr);
    }};
    const auto read_u64{[&](GPUVAddr addr) -> u64 {
        const u32 offset = static_cast<u32>(addr & 0xfff);
        if (offset <= 0xff8) [[likely]] {
            if (const u8* const p = buffer_cache.LookupGpuPageHost(addr & ~GPUVAddr{0xfff}))
                [[likely]] {
                u64 value;
                std::memcpy(&value, p + offset, sizeof(value));
                return value;
            }
        }
        return gpu_memory.Read<u64>(addr);
    }};
    const auto cbuf_address{[&](u32 cbuf) -> GPUVAddr {
        return cbuf < cbufs.size() && ((qmd.const_buffer_enable_mask >> cbuf) & 1) != 0
                   ? cbufs[cbuf].Address()
                   : GPUVAddr{};
    }};
    const u64 storage_alignment = device.GetStorageBufferAlignment();
    const GPUVAddr storage_align_mask = ~(GPUVAddr{(std::max)(storage_alignment, u64{1})} - 1);
    const auto storage_base{[&](u32 binding) -> GPUVAddr {
        if (binding >= info.storage_buffers_descriptors.size()) {
            return 0;
        }
        const auto& desc = info.storage_buffers_descriptors[binding];
        const GPUVAddr cbuf = cbuf_address(desc.cbuf_index);
        if (cbuf == 0) {
            return 0;
        }
        GPUVAddr base = read_u64(cbuf + desc.cbuf_offset);
        if (base != 0 && desc.indirect_offset != ~0U) {
            base = read_u64(base + desc.indirect_offset);
        }
        return base & storage_align_mask;
    }};
    const auto read_raw{[&](const auto& desc, u32 index) -> u32 {
        if (desc.handle_program != ~0U) {
            return VideoCommon::EvaluateTextureHandleCached(info, desc.handle_program, cbuf_address,
                                                            read_u32, storage_base, index);
        }
        ASSERT(((qmd.const_buffer_enable_mask >> desc.cbuf_index) & 1) != 0);
        const u32 offset{desc.cbuf_offset + (index << desc.size_shift)};
        const GPUVAddr addr{cbufs[desc.cbuf_index].Address() + offset};
        if constexpr (std::is_same_v<decltype(desc), const Shader::TextureDescriptor&>) {
            if (desc.has_secondary) {
                ASSERT(((qmd.const_buffer_enable_mask >> desc.secondary_cbuf_index) & 1) != 0);
                const GPUVAddr separate_addr{cbufs[desc.secondary_cbuf_index].Address() +
                                             desc.secondary_cbuf_offset};
                return (read_u32(addr) << desc.shift_left) |
                       (read_u32(separate_addr) << desc.secondary_shift_left);
            }
        }
        return read_u32(addr);
    }};
    for (const auto& desc : info.texture_descriptors) {
        if (desc.count > 1 && desc.handle_program != ~0U) {
            VideoCommon::EvaluateTextureHandlesCached(
                info, desc.handle_program, cbuf_address, read_u32, storage_base, desc.count,
                [&](u32, u32 raw) { half.handles.push_back(raw); });
            continue;
        }
        for (u32 index = 0; index < desc.count; ++index) {
            half.handles.push_back(
                VideoCommon::HandleIsStoragePointer(info, desc, index) ? 0 : read_raw(desc, index));
        }
    }
    for (const auto& desc : info.image_descriptors) {
        for (u32 index = 0; index < desc.count; ++index) {
            half.handles.push_back(read_raw(desc, index));
        }
    }
    buffer_cache.UnbindComputeTextureBuffers();

    part.emplace(Zone::ComputeBuffers);
    half.channel_id = buffer_cache.CurrentChannelId();
    half.stream_uniforms.clear();
    half.inline_ring_end = 0;
    const u64 inline_ring_start = buffer_cache.runtime.InlineRingWritePos();
    capture.BeginCapture(uses_descriptor_buffer);
    GuestDescriptorQueue* const queue = buffer_cache.runtime.SwapDescriptorQueue(&capture);
    const bool defer_uniforms = buffer_cache.runtime.HasRenderUniformPool();
    {
        const BufferArena::SideScope side;
        buffer_cache.UpdateComputeBuffers();
        if (defer_uniforms) {
            buffer_cache.SetDeferredUniformsOut(&half.stream_uniforms, true);
        }
        buffer_cache.BindHostComputeBuffers();
        if (defer_uniforms) {
            buffer_cache.SetDeferredUniformsOut(nullptr, false);
        }
    }
    const u64 inline_ring_now = buffer_cache.runtime.InlineRingWritePos();
    if (inline_ring_now != inline_ring_start) {
        half.inline_ring_end = inline_ring_now;
    }
    buffer_cache.runtime.SwapDescriptorQueue(queue);
    half.entries.assign(capture.UpdateData(), capture.UpdateData() + capture.UpdateCount());
    if (buffer_cache.any_buffer_uploaded) {
        buffer_cache.runtime.PostCopyBarrier();
        buffer_cache.any_buffer_uploaded = false;
    }
}

bool ComputePipeline::ConfigureRender(BackHalf& half, const VideoCommon::ComputePools& pools,
                                      Scheduler& scheduler, TextureCache& texture_cache,
                                      BufferCacheRuntime& buffer_runtime,
                                      Tegra::MaxwellDeviceMemoryManager& device_memory,
                                      BindCommand* deferred_bind) {
    const VideoCommon::Nx2Profile::Scope scope{VideoCommon::Nx2Profile::Zone::ComputeImages};
    texture_cache.SynchronizeComputeDescriptors(pools);
    boost::container::small_vector<VideoCommon::ImageViewInOut, 64> views;
    boost::container::small_vector<VideoCommon::SamplerId, 64> samplers;
    const u32* handle{half.handles.data()};
    for (const auto& desc : info.texture_descriptors) {
        // A table's elements repeating a sampler share its lookup.
        const bool table = desc.count > 1 && desc.handle_program != ~0U;
        u32 last_sampler_index{~0U};
        VideoCommon::SamplerId sampler{};
        for (u32 index = 0; index < desc.count; ++index, ++handle) {
            const auto pair{!table && VideoCommon::HandleIsStoragePointer(info, desc, index)
                                ? VideoCommon::NULL_TEXTURE_HANDLE
                                : TexturePair(*handle, pools.linked_tsc)};
            views.push_back({pair.first});
            if (!table || pair.second != last_sampler_index) {
                sampler = texture_cache.GetSamplerId(pair.second, true);
                last_sampler_index = pair.second;
            }
            samplers.push_back(sampler);
        }
    }
    for (const auto& desc : info.image_descriptors) {
        for (u32 index = 0; index < desc.count; ++index, ++handle) {
            views.push_back({
                .index = TexturePair(*handle, pools.linked_tsc).first,
                .blacklist = desc.is_written,
                .id = {},
            });
        }
    }
    texture_cache.FillImageViews(std::span(views.data(), views.size()), true);
    if (RecordingSampledTextures() || deferred_bind) {
        sampled_images.clear();
        for (size_t index = 0; index < samplers.size(); ++index) {
            sampled_images.push_back({views[index].index, views[index].id, samplers[index]});
        }
    }
    written_images.clear();
    size_t image_index{samplers.size()};
    for (const auto& desc : info.image_descriptors) {
        for (u32 i = 0; i < desc.count; ++i, ++image_index) {
            if (desc.is_written) {
                written_images.push_back(views[image_index].id);
            }
        }
    }
    guest_descriptor_queue.Acquire(scheduler, num_descriptor_entries, uses_descriptor_buffer);
    u64 uniform_resolve_tick{};
    if (!half.stream_uniforms.empty()) {
        uniform_resolve_tick = scheduler.CurrentTick();
        buffer_runtime.ResolveDeferredUniforms(
            half.channel_id | (size_t{1} << 62), half.stream_uniforms, half.entries,
            uses_descriptor_buffer, device_memory, buffer_runtime.RenderInlineSpan());
    }
    guest_descriptor_queue.AddEntries({half.entries.data(), half.entries.size()});
    buffer_runtime.Arena().PlayCollected(half.commands, half.stamp);
    if (!half.stream_uniforms.empty() && scheduler.CurrentTick() != uniform_resolve_tick)
        [[unlikely]] {
        buffer_runtime.ExtendRenderUniformsTick(uniform_resolve_tick);
    }
    return FinishConfigure(scheduler, texture_cache, std::span(views.data(), views.size()),
                           std::span(samplers.data(), samplers.size()), std::nullopt, std::nullopt,
                           deferred_bind) == ConfigureResult::Ready;
}

ComputePipeline::ConfigureResult ComputePipeline::FinishConfigure(
    Scheduler& scheduler, TextureCache& texture_cache,
    std::span<const VideoCommon::ImageViewInOut> views,
    std::span<const VideoCommon::SamplerId> samplers,
    const std::optional<ByteAddressedShadow>& shadow, std::optional<size_t> shadow_index,
    BindCommand* deferred_bind) {
    RescalingPushConstant rescaling;
    const VideoCommon::SamplerId* samplers_it{samplers.data()};
    const VideoCommon::ImageViewInOut* views_it{views.data()};
    if (!shadow) {
        PushImageDescriptors(texture_cache, guest_descriptor_queue, info, rescaling, samplers_it,
                             views_it);
    } else {
        auto sampled_info{info};
        sampled_info.image_descriptors.clear();
        PushImageDescriptors(texture_cache, guest_descriptor_queue, sampled_info, rescaling,
                             samplers_it, views_it);
        for (const auto& desc : info.image_descriptors) {
            bool is_rescaled{};
            for (u32 i = 0; i < desc.count; ++i) {
                const size_t view_index{static_cast<size_t>(views_it - views.data())};
                auto& view{texture_cache.GetImageView((views_it++)->id)};
                const VkImageView storage{view_index == *shadow_index ? shadow->view :
                    view.StorageView(desc.type, desc.format, desc.is_byte_addressed,
                                     desc.read_format)};
                guest_descriptor_queue.AddImage(storage);
                is_rescaled |= texture_cache.IsRescaling(view);
            }
            rescaling.PushImage(is_rescaled);
        }
    }

    if (guest_descriptor_queue.UpdateCount() != num_descriptor_entries) {
        LOG_CRITICAL(Render_Vulkan, "Compute descriptor count mismatch: expected {}, got {}",
                     num_descriptor_entries, guest_descriptor_queue.UpdateCount());
        return ConfigureResult::Failed;
    }

    if (!is_built.load(std::memory_order::relaxed)) {
        // Wait for the pipeline to be built
        scheduler.Record([this](vk::CommandBuffer) {
            Nx2Stats::Timer wait_timer{Nx2Stats::Phase::CsWait};
            const VideoCommon::Nx2Profile::Scope scope{VideoCommon::Nx2Profile::Zone::PipelineWait};
            const auto begin = std::chrono::steady_clock::now();
            if (jobs) {
                // Raised to NeedNow, and built here unless a driver worker builds it already
                jobs->RunOrWait(job);
                if (job.Status() == VideoCommon::ShaderJobStatus::Cancelled) {
                    return; // The scheduler shut down
                }
            } else {
                RunBuild();
            }
            {
                std::unique_lock lock{build_mutex};
                build_condvar.wait(lock,
                                   [this] { return is_built.load(std::memory_order::relaxed); });
            }
            // Every GPU channel waits with the dispatch, so long waits are freezes.
            const auto waited = std::chrono::steady_clock::now() - begin;
            if (waited > std::chrono::milliseconds{50}) {
                LOG_INFO(Render_Vulkan, "Compute dispatch waited {:.1f} ms for pipeline {:016x}",
                         std::chrono::duration<double, std::milli>(waited).count(), shader_hash);
            }
        });
    }

    // Log compute pipeline binding
    if (GPU::Logging::IsActive() &&
        Settings::values.gpu_log_vulkan_calls.GetValue()) {
        GPU::Logging::GPULogger::GetInstance().LogPipelineBind(
            true, fmt::format("shader={:016x}", shader_hash));
    }

    const DescriptorUpdateEntry* const descriptor_data{guest_descriptor_queue.UpdateData()};
    VkDeviceSize descriptor_buffer_offset{};
    u32 descriptor_buffer_chunk{};
    if (uses_descriptor_buffer) {
        const DescriptorBufferRing::Allocation alloc{
            descriptor_buffer_ring.Allocate(scheduler, descriptor_buffer_layout.size)};
        if (!alloc.host) {
            LOG_DEBUG(Render_Vulkan, "Failed to reserve descriptor memory, skipping dispatch");
            return ConfigureResult::Failed;
        }
        WriteDescriptorBuffer(device, descriptor_buffer_layout, descriptor_data, alloc.host);
        descriptor_buffer_offset = alloc.offset;
        descriptor_buffer_chunk = alloc.chunk;
    }

    const bool bind_descriptor_buffer{
        uses_descriptor_buffer &&
        (deferred_bind || scheduler.UpdateDescriptorBufferChunk(descriptor_buffer_chunk))};

    if (shadow) {
        size_t image_index = Shader::NumDescriptors(info.texture_buffer_descriptors) +
                             Shader::NumDescriptors(info.image_buffer_descriptors) +
                             Shader::NumDescriptors(info.texture_descriptors);
        for (const auto& desc : info.image_descriptors) {
            for (u32 i = 0; i < desc.count; ++i, ++image_index) {
                if (desc.is_written) {
                    texture_cache.MarkStorageWrite(views[image_index].id);
                }
            }
        }
    }

    const bool is_rescaling = !info.texture_descriptors.empty() || !info.image_descriptors.empty();
    auto bind = [this, descriptor_data, is_rescaling, descriptor_buffer_offset,
                      descriptor_buffer_chunk, bind_descriptor_buffer,
                      rescaling_data = rescaling.Data()](vk::CommandBuffer cmdbuf) {
        if (bind_descriptor_buffer) {
            const VkDescriptorBufferBindingInfoEXT binding_info{
                descriptor_buffer_ring.BindingInfo(descriptor_buffer_chunk)};
            cmdbuf.BindDescriptorBuffersEXT(binding_info);
        }
        if (!pipeline) {
            return;
        }
        cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
        if (!descriptor_set_layout) {
            return;
        }
        if (is_rescaling) {
            cmdbuf.PushConstants(pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT,
                                 RESCALING_LAYOUT_WORDS_OFFSET, sizeof(rescaling_data),
                                 rescaling_data.data());
        }
        if (uses_descriptor_buffer) {
            const u32 buffer_index{};
            cmdbuf.SetDescriptorBufferOffsetsEXT(VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout,
                                                 0, buffer_index, descriptor_buffer_offset);
        } else if (uses_push_descriptor) {
            cmdbuf.PushDescriptorSetWithTemplateKHR(*descriptor_update_template, pipeline_layout,
                                                    0, descriptor_data);
        } else {
            const VkDescriptorSet descriptor_set{descriptor_allocator.Commit()};
            const vk::Device& dev{device.GetLogical()};
            dev.UpdateDescriptorSet(descriptor_set, *descriptor_update_template, descriptor_data);
            cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout, 0,
                                      descriptor_set, nullptr);
        }
    };
    if (deferred_bind) {
        *deferred_bind = std::move(bind);
    } else {
        scheduler.Record(std::move(bind));
    }
    return ConfigureResult::Ready;
}

} // namespace Vulkan
