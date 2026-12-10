// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <random>
#include <span>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>
#if defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#endif
#include "common/cityhash.h"
#include "common/fs/file_lock.h"
#include "common/settings.h"
#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/memory_detect.h"
#include "common/scope_exit.h"
#include "common/shutdown_progress.h"
#include "common/thread.h"
#include "common/thread_worker.h"
#include "common/zstd_compression.h"
#include "common/zstd_compression.h"
#include "core/core.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "video_core/nx2_compute_writes.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/program_header.h"
#include "video_core/engines/kepler_compute.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/gpu_logging/gpu_logging.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2_perf.h"
#include "video_core/nx2_profile.h"
#include "video_core/nx2_stutter_trace.h"
#include "video_core/pipeline_cache_files.h"
#include "video_core/renderer_vulkan/async_draw_policy.h"
#include "video_core/renderer_vulkan/fixed_pipeline_state.h"
#include "video_core/renderer_vulkan/maxwell_to_vk.h"
#include "video_core/renderer_vulkan/mesh_fallback_limits.h"
#include "video_core/renderer_vulkan/pipeline_eviction_policy.h"
#include "video_core/renderer_vulkan/nx2_pipeline_stats.h"
#include "video_core/renderer_vulkan/pipeline_helper.h"
#include "video_core/renderer_vulkan/pipeline_shader_emission.h"
#include "video_core/renderer_vulkan/pipeline_statistics.h"
#include "video_core/renderer_vulkan/vertex_repack.h"
#include "video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "video_core/renderer_vulkan/vk_cooperative_hmma_test.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_pipeline_binaries.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache_data.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache_records.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache_report.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shaderwarm.h"
#include "video_core/renderer_vulkan/vk_shader_cache_v2.h"
#include "video_core/renderer_vulkan/vk_shader_pool_reuse.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/shader_cache.h"
#include "video_core/shader_cache_v2/cache_file.h"
#include "video_core/shader_cache_v2/records.h"
#include "video_core/nx2_fast_draw.h"
#include "video_core/shader_environment.h"
#include "video_core/shader_notify.h"
#include "video_core/shader_warm/shader_warm_builder.h"
#include "video_core/surface.h"
#include "video_core/vulkan_common/vk_enum_string_helper.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

#ifdef __ANDROID__
#include "../../android/app/src/main/jni/android_settings.h"
#endif

namespace Vulkan {

namespace {
using Shader::Backend::SPIRV::EmitSPIRV;
using Shader::Maxwell::ConvertLegacyToGeneric;
using Shader::Maxwell::GenerateGeometryPassthrough;
using Shader::Maxwell::MergeDualVertexPrograms;
using Shader::Maxwell::TranslateProgram;
using VideoCommon::ComputeEnvironment;
using VideoCommon::FileEnvironment;
using VideoCommon::GenericEnvironment;
using VideoCommon::GuessMissing;
using VideoCommon::GraphicsEnvironment;

constexpr u32 CACHE_VERSION = VideoCommon::VulkanPipelineCacheVersion;
size_t VulkanCacheFlushPipelines() {
    static const size_t pipelines = []() -> size_t {
        if (const char* env = std::getenv("EDEN_NX2_VULKAN_CACHE_FLUSH")) {
            const std::string_view text{env};
            size_t value = 0;
            const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
            if (ec == std::errc{} && end == text.data() + text.size() && value > 0) {
                return value;
            }
        }
        return 128;
    }();
    return pipelines;
}
constexpr size_t VULKAN_CACHE_FLUSH_MIN_SECONDS = 30;
constexpr auto& VULKAN_CACHE_MAGIC_NUMBER = VideoCommon::VulkanDriverPipelineCacheMagic;

template <typename Container>
auto MakeSpan(Container& container) {
    return std::span(container.data(), container.size());
}

Shader::OutputTopology MaxwellToOutputTopology(Maxwell::PrimitiveTopology topology) {
    switch (topology) {
    case Maxwell::PrimitiveTopology::Points:
        return Shader::OutputTopology::PointList;
    case Maxwell::PrimitiveTopology::LineStrip:
        return Shader::OutputTopology::LineStrip;
    default:
        return Shader::OutputTopology::TriangleStrip;
    }
}

Shader::CompareFunction MaxwellToCompareFunction(Maxwell::ComparisonOp comparison) {
    switch (comparison) {
    case Maxwell::ComparisonOp::Never_D3D:
    case Maxwell::ComparisonOp::Never_GL:
        return Shader::CompareFunction::Never;
    case Maxwell::ComparisonOp::Less_D3D:
    case Maxwell::ComparisonOp::Less_GL:
        return Shader::CompareFunction::Less;
    case Maxwell::ComparisonOp::Equal_D3D:
    case Maxwell::ComparisonOp::Equal_GL:
        return Shader::CompareFunction::Equal;
    case Maxwell::ComparisonOp::LessEqual_D3D:
    case Maxwell::ComparisonOp::LessEqual_GL:
        return Shader::CompareFunction::LessThanEqual;
    case Maxwell::ComparisonOp::Greater_D3D:
    case Maxwell::ComparisonOp::Greater_GL:
        return Shader::CompareFunction::Greater;
    case Maxwell::ComparisonOp::NotEqual_D3D:
    case Maxwell::ComparisonOp::NotEqual_GL:
        return Shader::CompareFunction::NotEqual;
    case Maxwell::ComparisonOp::GreaterEqual_D3D:
    case Maxwell::ComparisonOp::GreaterEqual_GL:
        return Shader::CompareFunction::GreaterThanEqual;
    case Maxwell::ComparisonOp::Always_D3D:
    case Maxwell::ComparisonOp::Always_GL:
        return Shader::CompareFunction::Always;
    }
    UNIMPLEMENTED_MSG("Unimplemented comparison op={}", comparison);
    return {};
}

Shader::AttributeType CastAttributeType(const FixedPipelineState::VertexAttribute& attr) {
    if (attr.enabled == 0) {
        return Shader::AttributeType::Disabled;
    }
    switch (attr.Type()) {
    case Maxwell::VertexAttribute::Type::UnusedEnumDoNotUseBecauseItWillGoAway:
        ASSERT_MSG(false, "Invalid vertex attribute type!");
        return Shader::AttributeType::Disabled;
    case Maxwell::VertexAttribute::Type::SNorm:
    case Maxwell::VertexAttribute::Type::UNorm:
    case Maxwell::VertexAttribute::Type::Float:
        return Shader::AttributeType::Float;
    case Maxwell::VertexAttribute::Type::SInt:
        return Shader::AttributeType::SignedInt;
    case Maxwell::VertexAttribute::Type::UInt:
        return Shader::AttributeType::UnsignedInt;
    case Maxwell::VertexAttribute::Type::UScaled:
        return Shader::AttributeType::UnsignedScaled;
    case Maxwell::VertexAttribute::Type::SScaled:
        return Shader::AttributeType::SignedScaled;
    }
    return Shader::AttributeType::Float;
}

Shader::AttributeType AttributeType(const FixedPipelineState& state, size_t index) {
    switch (state.DynamicAttributeType(index)) {
    case 0:
        return Shader::AttributeType::Disabled;
    case 1:
        return Shader::AttributeType::Float;
    case 2:
        return Shader::AttributeType::SignedInt;
    case 3:
        return Shader::AttributeType::UnsignedInt;
    }
    return Shader::AttributeType::Disabled;
}

// Switch 2 geometry shaders may write all 32 generic outputs next to Position and Layer: 133
// components where Vulkan devices allow 128 (maxGeometryOutputComponents). AMD's Windows driver
// closed the emulator compiling such a shader at the Mario Tennis Fever match start. Drop the
// outputs the fragment shader never reads; skipped where it can't tell (legacy, indexed, XFB) and
// for passthrough shaders the host runs natively (no IR writes the outputs there).
void PruneUnreadGeometryOutputs(Shader::IR::Program& geometry, const Shader::IR::Program& fragment,
                                const GraphicsPipelineCacheKey& key, bool native_passthrough) {
    const Shader::Info& fs{fragment.info};
    Shader::VaryingState& stores{geometry.info.stores};
    if (fragment.stage != Shader::Stage::Fragment || key.state.xfb_enabled ||
        (geometry.is_geometry_passthrough && native_passthrough) || fs.loads_indexed_attributes ||
        fs.loads.Legacy() || stores.Legacy()) {
        return;
    }
    for (size_t index = 0; index < Shader::IR::NUM_GENERICS; ++index) {
        if (!fs.loads.Generic(index)) {
            for (size_t element = 0; element < 4; ++element) {
                stores.Set(Shader::IR::Attribute::Generic0X + index * 4 + element, false);
            }
        }
    }
}

Shader::RuntimeInfo MakeRuntimeInfo(std::span<const Shader::IR::Program> programs,
                                    const GraphicsPipelineCacheKey& key,
                                    const Shader::IR::Program& program,
                                    const Shader::IR::Program* previous_program,
                                    const Vulkan::Device& device) {
    Shader::RuntimeInfo info;
    if (previous_program) {
        info.previous_stage_stores = previous_program->info.stores;
        info.previous_stage_legacy_stores_mapping = previous_program->info.legacy_stores_mapping;
        if (previous_program->is_geometry_passthrough) {
            info.previous_stage_stores.mask |= previous_program->info.passthrough.mask;
        }
    } else {
        info.previous_stage_stores.mask.set();
    }
    if (previous_program && previous_program->stage == Shader::Stage::Mesh) {
        for (const u32 line : previous_program->mesh.primitive_lines) {
            const auto attribute{static_cast<Shader::IR::Attribute>(line)};
            if (Shader::IR::IsGeneric(attribute)) {
                info.per_primitive_generics.set(Shader::IR::GenericAttributeIndex(attribute));
            }
        }
    }
    const Shader::Stage stage{program.stage};
    const bool has_geometry{key.unique_hashes[4] != 0 && !programs[4].is_geometry_passthrough};
    const bool gl_ndc{key.state.ndc_minus_one_to_one != 0};
    const float point_size{std::bit_cast<float>(key.state.point_size)};
    switch (stage) {
    case Shader::Stage::VertexB:
        if (!has_geometry) {
            if (key.state.topology == Maxwell::PrimitiveTopology::Points) {
                info.fixed_state_point_size = point_size;
            }
            if (key.state.xfb_enabled) {
                if (device.IsExtTransformFeedbackSupported()) {
                    auto [varyings, count] =
                        VideoCommon::MakeTransformFeedbackVaryings(key.state.xfb_state);
                    info.xfb_varyings = varyings;
                    info.xfb_count = count;
                } else {
                    LOG_WARNING(Render_Vulkan, "XFB requested in pipeline key but device lacks VK_EXT_transform_feedback; ignoring XFB decorations");
                }
            }
            info.convert_depth_mode = gl_ndc;
        }
        if (key.state.dynamic_vertex_input) {
            for (size_t index = 0; index < Maxwell::NumVertexAttributes; ++index) {
                info.generic_input_types[index] = AttributeType(key.state, index);
            }
        } else {
            std::ranges::transform(key.state.attributes, info.generic_input_types.begin(),
                                   &CastAttributeType);
        }
        break;
    case Shader::Stage::TessellationEval:
        info.tess_clockwise = key.state.tessellation_clockwise != 0;
        info.tess_primitive = [&key] {
            const u32 raw{key.state.tessellation_primitive.Value()};
            switch (static_cast<Maxwell::Tessellation::DomainType>(raw)) {
            case Maxwell::Tessellation::DomainType::Isolines:
                return Shader::TessPrimitive::Isolines;
            case Maxwell::Tessellation::DomainType::Triangles:
                return Shader::TessPrimitive::Triangles;
            case Maxwell::Tessellation::DomainType::Quads:
                return Shader::TessPrimitive::Quads;
            }
            ASSERT(false);
            return Shader::TessPrimitive::Triangles;
        }();
        info.tess_spacing = [&] {
            const u32 raw{key.state.tessellation_spacing};
            switch (static_cast<Maxwell::Tessellation::Spacing>(raw)) {
            case Maxwell::Tessellation::Spacing::Integer:
                return Shader::TessSpacing::Equal;
            case Maxwell::Tessellation::Spacing::FractionalOdd:
                return Shader::TessSpacing::FractionalOdd;
            case Maxwell::Tessellation::Spacing::FractionalEven:
                return Shader::TessSpacing::FractionalEven;
            }
            ASSERT(false);
            return Shader::TessSpacing::Equal;
        }();
        break;
    case Shader::Stage::Mesh:
        info.convert_depth_mode = gl_ndc;
        if (program.mesh.topology == 0) {
            info.fixed_state_point_size = point_size;
        }
        break;
    case Shader::Stage::Geometry:
        if (program.output_topology == Shader::OutputTopology::PointList) {
            info.fixed_state_point_size = point_size;
        }
        if (key.state.xfb_enabled != 0) {
            if (device.IsExtTransformFeedbackSupported()) {
                auto [varyings, count] =
                    VideoCommon::MakeTransformFeedbackVaryings(key.state.xfb_state);
                info.xfb_varyings = varyings;
                info.xfb_count = count;
            } else {
                LOG_WARNING(Render_Vulkan, "XFB requested in pipeline key but device lacks VK_EXT_transform_feedback; ignoring XFB decorations");
            }
        }
        info.convert_depth_mode = gl_ndc;
        break;
    case Shader::Stage::Fragment: {
        info.alpha_test_func = MaxwellToCompareFunction(
            key.state.UnpackComparisonOp(key.state.alpha_test_func.Value()));
        info.alpha_test_reference = std::bit_cast<float>(key.state.alpha_test_ref);

        info.dual_source_blend = key.state.attachment0_dual_source_blend != 0;

        const auto zeta_format{static_cast<Tegra::DepthFormat>(key.state.depth_format.Value())};
        info.quantize_frag_depth_d24 = key.state.depth_enabled != 0 &&
                                       !device.SupportsD24DepthBuffer() &&
                                       (zeta_format == Tegra::DepthFormat::Z24_UNORM_S8_UINT ||
                                        zeta_format == Tegra::DepthFormat::X8Z24_UNORM ||
                                        zeta_format == Tegra::DepthFormat::S8Z24_UNORM ||
                                        zeta_format == Tegra::DepthFormat::V8Z24_UNORM);

        if (device.IsMoltenVK()) {
            for (size_t i = 0; i < 8; ++i) {
                const auto format = static_cast<Tegra::RenderTargetFormat>(key.state.color_formats[i]);
                if (format == Tegra::RenderTargetFormat::NONE) {
                    info.color_output_types[i] = Shader::AttributeType::Float;
                    continue;
                }
                const auto pixel_format = VideoCore::Surface::PixelFormatFromRenderTargetFormat(format);
                if (VideoCore::Surface::IsPixelFormatInteger(pixel_format)) {
                    if (VideoCore::Surface::IsPixelFormatSignedInteger(pixel_format)) {
                        info.color_output_types[i] = Shader::AttributeType::SignedInt;
                    } else {
                        info.color_output_types[i] = Shader::AttributeType::UnsignedInt;
                    }
                } else {
                    info.color_output_types[i] = Shader::AttributeType::Float;
                }
            }
        }
        break;
    }
    default:
        break;
    }
    switch (key.state.topology) {
    case Maxwell::PrimitiveTopology::Points:
        info.input_topology = Shader::InputTopology::Points;
        break;
    case Maxwell::PrimitiveTopology::Lines:
    case Maxwell::PrimitiveTopology::LineLoop:
    case Maxwell::PrimitiveTopology::LineStrip:
        info.input_topology = Shader::InputTopology::Lines;
        break;
    case Maxwell::PrimitiveTopology::Triangles:
    case Maxwell::PrimitiveTopology::TriangleStrip:
    case Maxwell::PrimitiveTopology::TriangleFan:
    case Maxwell::PrimitiveTopology::Quads:
    case Maxwell::PrimitiveTopology::QuadStrip:
    case Maxwell::PrimitiveTopology::Polygon:
    case Maxwell::PrimitiveTopology::Patches:
        info.input_topology = Shader::InputTopology::Triangles;
        break;
    case Maxwell::PrimitiveTopology::LinesAdjacency:
    case Maxwell::PrimitiveTopology::LineStripAdjacency:
        info.input_topology = Shader::InputTopology::LinesAdjacency;
        break;
    case Maxwell::PrimitiveTopology::TrianglesAdjacency:
    case Maxwell::PrimitiveTopology::TriangleStripAdjacency:
        info.input_topology = Shader::InputTopology::TrianglesAdjacency;
        break;
    }
    info.force_early_z = key.state.early_z != 0;
    info.y_negate = key.state.y_negate != 0;
    // Transform feedback would capture the scaled values, a passthrough geometry shader doesn't
    // scale the outputs it writes itself, and indexed attribute reads in the fragment stage don't
    // undo the scaling, so all three keep native noperspective interpolation.
    const bool geometry_passthrough{key.unique_hashes[4] != 0 &&
                                    programs[4].is_geometry_passthrough};
    if (key.unique_hashes[5] != 0 && !geometry_passthrough && key.state.xfb_enabled == 0 &&
        !programs[5].info.loads_indexed_attributes) {
        const bool has_tess{key.unique_hashes[3] != 0};
        const bool last_pre_raster{
            (stage == Shader::Stage::VertexB && !has_tess && !has_geometry) ||
            (stage == Shader::Stage::TessellationEval && !has_geometry) ||
            (stage == Shader::Stage::Geometry && has_geometry)};
        if (stage == Shader::Stage::Fragment) {
            info.scaled_noperspective_inputs =
                previous_program && (previous_program->stage == Shader::Stage::VertexB ||
                                     previous_program->stage == Shader::Stage::TessellationEval ||
                                     previous_program->stage == Shader::Stage::Geometry);
        }
        if (last_pre_raster) {
            const auto& fragment_info{programs[5].info};
            for (size_t index = 0; index < 32; ++index) {
                if (fragment_info.interpolation[index] == Shader::Interpolation::NoPerspective) {
                    info.noperspective_outputs.set(index);
                }
            }
        }
    }
    return info;
}

/// SPIR-V emission of run-time pipelines: graphics on the GPU thread, graphics on workers and
/// compute on workers (shader cache v2)
std::array<std::atomic<std::chrono::nanoseconds::rep>, 3> runtime_spirv_ns{};

void AddRuntimeSpirvTime(size_t thread, std::chrono::steady_clock::time_point begin) {
    const auto elapsed = std::chrono::steady_clock::now() - begin;
    runtime_spirv_ns[thread].fetch_add(
        std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count(),
        std::memory_order::relaxed);
}

std::vector<u32> EmitStageSpirv(const Device& device, const Shader::Profile& profile,
                                const Shader::RuntimeInfo& runtime_info,
                                Shader::IR::Program& program, Shader::Backend::Bindings& binding,
                                u64 shader_hash, size_t stage_index,
                                std::span<const u32> reference = {}) {
    auto code = EmitPipelineShader(profile, runtime_info, program, binding, shader_hash, reference);
    device.SaveShader(code);

    // Text log + .spv dump. Text log is gated by gpu_log_level != Off; .spv dump
    // is independent and gated only by gpu_log_shader_dumps.
    const bool should_log = GPU::Logging::IsActive();
    const bool should_dump = Settings::values.gpu_log_shader_dumps.GetValue();
    if (should_log || should_dump) {
        static constexpr std::array stage_names{"vertex", "tess_control", "tess_eval", "geometry",
                                               "fragment"};
        const std::string shader_name =
            fmt::format("shader_{:016x}_{}", shader_hash, stage_names[stage_index]);
        if (should_log) {
            const std::string shader_info = fmt::format(
                "SPIR-V size: {} bytes, hash: {:016x}", code.size() * sizeof(u32), shader_hash);
            GPU::Logging::GPULogger::GetInstance().LogShaderCompilation(shader_name, shader_info);
        }
        if (should_dump) {
            GPU::Logging::DumpSpirvShader(shader_hash,
                                         std::span<const u32>(code.data(), code.size()));
        }
    }
    return code;
}

/// Also keeps the SPIR-V, compressed, for frame dumps.
vk::ShaderModule MakeComputeModule(const Device& device, std::span<const u32> code, u64 shader_hash,
                                   std::vector<u8>& kept_spirv) {
    kept_spirv = Common::Compression::CompressDataZSTD(reinterpret_cast<const u8*>(code.data()),
                                                       code.size() * sizeof(u32), 1);
    device.SaveShader(code);
    vk::ShaderModule spv_module{BuildGuestShader(device, code, shader_hash)};

    // Text log + .spv dump. Same split as the graphics path.
    const bool should_log = GPU::Logging::IsActive();
    const bool should_dump = Settings::values.gpu_log_shader_dumps.GetValue();
    if (should_log || should_dump) {
        const std::string shader_name = fmt::format("shader_{:016x}_compute", shader_hash);
        if (should_log) {
            const std::string shader_info = fmt::format("SPIR-V size: {} bytes, hash: {:016x}",
                code.size() * sizeof(u32), shader_hash);
            GPU::Logging::GPULogger::GetInstance().LogShaderCompilation(shader_name, shader_info);
        }
        if (should_dump) {
            GPU::Logging::DumpSpirvShader(shader_hash,
                                          std::span<const u32>(code.data(), code.size()));
        }
    }
    return spv_module;
}

vk::ShaderModule EmitComputeModule(const Device& device, const Shader::Profile& profile,
                                   Shader::IR::Program& program, u64 shader_hash,
                                   std::vector<u8>& kept_spirv) {
    const std::vector<u32> code{EmitComputeShader(profile, program, shader_hash)};
    return MakeComputeModule(device, code, shader_hash, kept_spirv);
}

/// A compute program whose SPIR-V the CPU stage of its pipeline's job emits (shader cache v2)
struct DeferredCompute {
    std::unique_ptr<QueuedIrBudget::Reservation> reservation;
    std::shared_ptr<ShaderPools> pools;
    Shader::IR::Program program;
    std::vector<u32> reference_spirv;
    /// The program's info as the reference emission left it, which goes with reference_spirv
    std::optional<Shader::Info> reference_info;
};

struct DeferredStages {
    std::unique_ptr<QueuedIrBudget::Reservation> reservation;
    std::shared_ptr<ShaderPools> pools;
    /// Pools of the stages translated on workers (ParallelTranslation)
    std::vector<std::shared_ptr<ShaderPools>> stage_pools;
    std::array<Shader::IR::Program, Maxwell::MaxShaderProgram> programs;
    std::array<std::optional<Shader::RuntimeInfo>, Maxwell::MaxShaderStage> runtime_infos;
    std::array<std::vector<u32>, Maxwell::MaxShaderStage> reference_spirv;
};

size_t GetTotalPipelineWorkers() {
    const size_t max_core_threads =
        std::max<size_t>(static_cast<size_t>(std::thread::hardware_concurrency()), 2ULL) - 1ULL;
#ifdef __ANDROID__
    const int configured = AndroidSettings::values.pipeline_worker_count.GetValue();
    const int clamped = std::clamp(configured, 2, 8);
    const size_t desired = static_cast<size_t>(clamped);
    if (desired == 0) {
        return 1ULL;
    }
    return std::min(max_core_threads, desired);
#else
    return max_core_threads;
#endif
}

} // Anonymous namespace

// nx2 shaderwarm: the runtime info a pipeline's stage is emitted with, for vk_shaderwarm.cpp.
Shader::RuntimeInfo Nx2::MakeRuntimeInfo(std::span<const Shader::IR::Program> programs,
                                         const GraphicsPipelineCacheKey& key,
                                         const Shader::IR::Program& program,
                                         const Shader::IR::Program* previous_program,
                                         const Device& device) {
    return Vulkan::MakeRuntimeInfo(programs, key, program, previous_program, device);
}

size_t ComputePipelineCacheKey::Hash() const noexcept {
    const u64 hash = Common::CityHash64(reinterpret_cast<const char*>(this), sizeof *this);
    return static_cast<size_t>(hash);
}

bool ComputePipelineCacheKey::operator==(const ComputePipelineCacheKey& rhs) const noexcept {
    return std::memcmp(&rhs, this, sizeof *this) == 0;
}

size_t ComputePipelineLookupKey::Hash() const noexcept {
    const u64 hash = Common::CityHash64(reinterpret_cast<const char*>(this), sizeof *this);
    return static_cast<size_t>(hash);
}

u64 ComputePipelineLookupKey::DriverBinaryKey() const noexcept {
    return local_memory_size == AnyLocalMemory ? key.Hash() : Hash();
}

bool ComputePipelineLookupKey::operator==(const ComputePipelineLookupKey& rhs) const noexcept {
    return std::memcmp(&rhs, this, sizeof *this) == 0;
}

ComputePipelineLookupKey RecordLookupKey(const ComputePipelineCacheKey& key,
                                         const VideoCommon::FileEnvironment& env) {
    return {key, env.LocalMemorySize(), env.RecordedLocalMemoryHighSize().value_or(0U)};
}

size_t GraphicsPipelineCacheKey::Hash() const noexcept {
    const u64 hash = Common::CityHash64(reinterpret_cast<const char*>(this), Size());
    return static_cast<size_t>(hash);
}

bool GraphicsPipelineCacheKey::operator==(const GraphicsPipelineCacheKey& rhs) const noexcept {
#if defined(_M_X64) || defined(__x86_64__)
    static_assert(sizeof(unique_hashes) == 48);
    const char* const ua = reinterpret_cast<const char*>(unique_hashes.data());
    const char* const ub = reinterpret_cast<const char*>(rhs.unique_hashes.data());
    const __m128i u0 = _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(ua)),
                                      _mm_loadu_si128(reinterpret_cast<const __m128i*>(ub)));
    const __m128i u1 = _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(ua + 16)),
                                      _mm_loadu_si128(reinterpret_cast<const __m128i*>(ub + 16)));
    const __m128i u2 = _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(ua + 32)),
                                      _mm_loadu_si128(reinterpret_cast<const __m128i*>(ub + 32)));
    if (_mm_movemask_epi8(_mm_and_si128(_mm_and_si128(u0, u1), u2)) != 0xFFFF) {
        return false;
    }
#else
    if (unique_hashes != rhs.unique_hashes) {
        return false;
    }
#endif
    const char* const a = reinterpret_cast<const char*>(this) + sizeof(unique_hashes);
    const char* const b = reinterpret_cast<const char*>(&rhs) + sizeof(unique_hashes);
    const size_t size = state.Size();
    size_t offset = 0;
#if defined(_M_X64) || defined(__x86_64__)
    while (offset + 32 <= size) {
        const __m128i va0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + offset));
        const __m128i vb0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + offset));
        const __m128i va1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + offset + 16));
        const __m128i vb1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + offset + 16));
        const __m128i eq = _mm_and_si128(_mm_cmpeq_epi8(va0, vb0), _mm_cmpeq_epi8(va1, vb1));
        if (_mm_movemask_epi8(eq) != 0xFFFF) {
            return false;
        }
        offset += 32;
    }
    if (offset + 16 <= size) {
        const __m128i va = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + offset));
        const __m128i vb = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + offset));
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(va, vb)) != 0xFFFF) {
            return false;
        }
        offset += 16;
    }
#endif
    while (offset + sizeof(u64) <= size) {
        u64 va, vb;
        std::memcpy(&va, a + offset, sizeof(u64));
        std::memcpy(&vb, b + offset, sizeof(u64));
        if (va != vb) {
            return false;
        }
        offset += sizeof(u64);
    }
    if (offset + sizeof(u32) <= size) {
        u32 va, vb;
        std::memcpy(&va, a + offset, sizeof(u32));
        std::memcpy(&vb, b + offset, sizeof(u32));
        if (va != vb) {
            return false;
        }
        offset += sizeof(u32);
    }
    while (offset < size) {
        if (a[offset] != b[offset]) {
            return false;
        }
        ++offset;
    }
    return true;
}

PipelineCache::PipelineCache(Tegra::MaxwellDeviceMemoryManager& device_memory_,
                             const Device& device_, Scheduler& scheduler_,
                             DescriptorPool& descriptor_pool_,
                             GuestDescriptorQueue& guest_descriptor_queue_,
                             DescriptorBufferRing& descriptor_buffer_ring_,
                             RenderPassCache& render_pass_cache_, BufferCache& buffer_cache_,
                             TextureCache& texture_cache_, VideoCore::ShaderNotify& shader_notify_)
    : VideoCommon::ShaderCache{device_memory_}, gpl_libraries{device_}, device{device_}, scheduler{scheduler_},
      descriptor_pool{descriptor_pool_}, guest_descriptor_queue{guest_descriptor_queue_},
      descriptor_buffer_ring{descriptor_buffer_ring_}, render_pass_cache{render_pass_cache_},
      buffer_cache{buffer_cache_}, texture_cache{texture_cache_}, shader_notify{shader_notify_},
      // EDEN_NX2_ASYNC_SHADERS=0/1 overrides the setting (sandbox measurements).
      use_asynchronous_shaders{std::getenv("EDEN_NX2_ASYNC_SHADERS")
                                   ? std::getenv("EDEN_NX2_ASYNC_SHADERS")[0] == '1'
                                   : Settings::values.use_asynchronous_shaders.GetValue()},
      use_vulkan_pipeline_cache{Settings::values.use_vulkan_driver_pipeline_cache.GetValue() &&
                                !device_.DriverCachesPipelines()},
      serialization_thread(1, "VkPipelineSerialization", {}, Common::ThreadPlacement::Background) {
    // A sixty-fourth of the RAM (16 GB: 256 MB), about 25 KB per evicted pipeline
    const u64 ram = Common::GetMemInfo().TotalPhysicalMemory;
    kept_stages = decltype(kept_stages){ram != 0 ? ram / 64 : u64{256} << 20};
    if (Settings::values.use_vulkan_driver_pipeline_cache.GetValue() && !use_vulkan_pipeline_cache) {
        LOG_INFO(Render_Vulkan, "Driver keeps its own pipeline cache, not saving a Vulkan one");
    }
    const auto& float_control{device.FloatControlProperties()};
    const VkDriverId driver_id{device.GetDriverID()};
#if defined(__unix__) && !defined(__APPLE__) && !defined(__ANDROID__)
    if (driver_id == VK_DRIVER_ID_NVIDIA_PROPRIETARY) {
        // The driver's disk cache is the only one kept on NVIDIA (DriverCachesPipelines). The Qt
        // frontend sets both variables at startup unless the user did.
        const char* const path = std::getenv("__GL_SHADER_DISK_CACHE_PATH");
        const char* const size = std::getenv("__GL_SHADER_DISK_CACHE_SIZE");
        LOG_INFO(Render_Vulkan,
                 "NVIDIA shader disk cache: __GL_SHADER_DISK_CACHE_PATH={}, "
                 "__GL_SHADER_DISK_CACHE_SIZE={}",
                 path != nullptr ? path : "unset", size != nullptr ? size : "unset");
    }
#endif
    const VkShaderStageFlags subgroup_stages{device.GetSubgroupSupportedStages()};
    const auto subgroup_stage_bit{[subgroup_stages](VkShaderStageFlags flag, Shader::Stage stage) {
        return (subgroup_stages & flag) != 0 ? (1u << static_cast<u32>(stage)) : 0u;
    }};
    u32 supported_subgroup_stages{
        subgroup_stage_bit(VK_SHADER_STAGE_VERTEX_BIT, Shader::Stage::VertexA) |
        subgroup_stage_bit(VK_SHADER_STAGE_VERTEX_BIT, Shader::Stage::VertexB) |
        subgroup_stage_bit(VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT,
                           Shader::Stage::TessellationControl) |
        subgroup_stage_bit(VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT,
                           Shader::Stage::TessellationEval) |
        subgroup_stage_bit(VK_SHADER_STAGE_GEOMETRY_BIT, Shader::Stage::Geometry) |
        subgroup_stage_bit(VK_SHADER_STAGE_FRAGMENT_BIT, Shader::Stage::Fragment) |
        subgroup_stage_bit(VK_SHADER_STAGE_COMPUTE_BIT, Shader::Stage::Compute) |
        subgroup_stage_bit(VK_SHADER_STAGE_TASK_BIT_EXT, Shader::Stage::Task) |
        subgroup_stage_bit(VK_SHADER_STAGE_MESH_BIT_EXT, Shader::Stage::Mesh)};
    if (driver_id == VK_DRIVER_ID_MESA_TURNIP) {
        supported_subgroup_stages &= ~(1u << static_cast<u32>(Shader::Stage::Geometry));
    }
    const bool formatless_reads{device.IsFormatlessImageLoadSupported()};
    if (!formatless_reads) {
        LOG_INFO(Render_Vulkan, "No formatless storage image reads: typeless reads declare the "
                                "format of the image bound at translation");
    }
    const auto guest_float16 = [&]() {
        if (device.IsFloat16Supported()) {
            return true;
        }
        if (device.IsHostFloat16Supported() &&
            device.GetDriverID() == VK_DRIVER_ID_NVIDIA_PROPRIETARY &&
            Settings::CurrentProgramIsSwitch2()) {
            const char* env = std::getenv("EDEN_NX2_NVIDIA_FP16");
            if (env != nullptr && env[0] == '1') {
                LOG_INFO(Render_Vulkan,
                         "Enabling experimental native shaderFloat16 for Switch 2 on NVIDIA "
                         "Ampere+ (EDEN_NX2_NVIDIA_FP16=1)");
                return true;
            }
        }
        return false;
    }();
    profile = Shader::Profile{
        .supported_spirv = device.SupportedSpirvVersion(),
        .unified_descriptor_binding = true,
        .separate_texture_arrays = UsesSeparateTextureArrays(device),
        .support_descriptor_aliasing = device.IsDescriptorAliasingSupported(),
        .support_int8 = device.IsInt8Supported(),
        .support_uniform_and_storage_buffer_8bit =
            device.IsUniformAndStorageBuffer8BitAccessSupported(),
        .support_storage_buffer_8bit = device.IsStorageBuffer8BitAccessSupported(),
        .support_int16 = device.IsShaderInt16Supported(),
        .support_uniform_and_storage_buffer_16bit =
            device.IsUniformAndStorageBuffer16BitAccessSupported(),
        .support_storage_buffer_16bit = device.IsStorageBuffer16BitAccessSupported(),
        .support_int64 = device.IsShaderInt64Supported(),
        .support_vertex_instance_id = false,
        .support_float_controls = device.IsKhrShaderFloatControlsSupported(),
        .support_separate_denorm_behavior =
            float_control.denormBehaviorIndependence == VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_ALL,
        .support_separate_rounding_mode =
            float_control.roundingModeIndependence == VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_ALL,
        .support_fp16_denorm_preserve = float_control.shaderDenormPreserveFloat16 != VK_FALSE,
        .support_fp16_rounding_rte =
            guest_float16 && float_control.shaderRoundingModeRTEFloat16 != VK_FALSE,
        .fp16_float_controls_shared_with_fp64 =
            float_control.denormBehaviorIndependence ==
                VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_32_BIT_ONLY ||
            float_control.roundingModeIndependence ==
                VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_32_BIT_ONLY,
        .fp16_float_controls_independent_of_fp32 =
            float_control.denormBehaviorIndependence != VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_NONE &&
            float_control.roundingModeIndependence != VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_NONE,
        .support_fp64_rounding_rte = float_control.shaderRoundingModeRTEFloat64 != VK_FALSE,
        .support_fp64_denorm_preserve = float_control.shaderDenormPreserveFloat64 != VK_FALSE,
        .support_fp32_denorm_preserve = float_control.shaderDenormPreserveFloat32 != VK_FALSE,
        .support_fp16_denorm_flush = float_control.shaderDenormFlushToZeroFloat16 != VK_FALSE,
        .support_fp32_denorm_flush = float_control.shaderDenormFlushToZeroFloat32 != VK_FALSE,
        .support_fp16_signed_zero_nan_preserve =
            float_control.shaderSignedZeroInfNanPreserveFloat16 != VK_FALSE,
        .support_fp32_signed_zero_nan_preserve =
            float_control.shaderSignedZeroInfNanPreserveFloat32 != VK_FALSE,
        .support_fp64_signed_zero_nan_preserve =
            float_control.shaderSignedZeroInfNanPreserveFloat64 != VK_FALSE,
        .support_explicit_workgroup_layout = device.IsKhrWorkgroupMemoryExplicitLayoutSupported(),
        .support_workgroup_layout_8bit_access =
            device.IsWorkgroupMemoryExplicitLayout8BitAccessSupported(),
        .support_workgroup_layout_16bit_access =
            device.IsWorkgroupMemoryExplicitLayout16BitAccessSupported(),
        .support_shader_quad_control = device.IsKhrShaderQuadControlSupported(),
        .support_maximal_reconvergence = device.IsKhrShaderMaximalReconvergenceSupported(),
        .support_quad_shuffles = device.IsSubgroupFeatureSupported(VK_SUBGROUP_FEATURE_QUAD_BIT),
        .support_vote = device.IsSubgroupFeatureSupported(VK_SUBGROUP_FEATURE_VOTE_BIT),
        .support_shuffle_relative =
            device.IsSubgroupFeatureSupported(VK_SUBGROUP_FEATURE_SHUFFLE_RELATIVE_BIT),
        .supported_subgroup_stages = supported_subgroup_stages,
        .support_viewport_index_layer_non_geometry =
            device.IsExtShaderViewportIndexLayerSupported(),
        .support_viewport_mask = device.IsNvViewportArray2Supported(),
        .support_typeless_image_loads = formatless_reads,
        .support_demote_to_helper_invocation =
            device.IsExtShaderDemoteToHelperInvocationSupported(),
        .support_int64_atomics = device.IsExtShaderAtomicInt64Supported(),
        .support_shared_int64_atomics = device.IsSharedInt64AtomicsSupported(),
        .support_derivative_control = true,
        .support_geometry_shader_passthrough = device.IsNvGeometryShaderPassthroughSupported(),
        .support_native_ndc = device.IsExtDepthClipControlSupported(),
        .support_scaled_attributes = !device.MustEmulateScaledFormats(),
        .support_multi_viewport = device.SupportsMultiViewport(),
        .support_geometry_streams = device.AreTransformFeedbackGeometryStreamsSupported(),
        .support_sampled_image_array_nonuniform_indexing =
            device.IsSampledImageArrayNonUniformIndexingSupported(),
        .support_storage_image_array_nonuniform_indexing =
            device.IsStorageImageArrayNonUniformIndexingSupported(),
        .support_uniform_texel_buffer_array_nonuniform_indexing =
            device.IsUniformTexelBufferArrayNonUniformIndexingSupported(),
        .support_storage_texel_buffer_array_nonuniform_indexing =
            device.IsStorageTexelBufferArrayNonUniformIndexingSupported(),
        .select_global_memory_buffer = driver_id == VK_DRIVER_ID_NVIDIA_PROPRIETARY &&
                                       device.IsNonUniformStorageBufferPointerSupported(),

        .warp_size_potentially_larger_than_guest = device.IsWarpSizePotentiallyBiggerThanGuest(),

        .lower_left_origin_mode = false,
        .need_declared_frag_colors = false,
        .need_gather_subpixel_offset = driver_id == VK_DRIVER_ID_AMD_PROPRIETARY ||
                                       driver_id == VK_DRIVER_ID_AMD_OPEN_SOURCE ||
                                       driver_id == VK_DRIVER_ID_MESA_RADV ||
                                       driver_id == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS ||
                                       driver_id == VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA ||
                                       driver_id == VK_DRIVER_ID_QUALCOMM_PROPRIETARY ||
                                       driver_id == VK_DRIVER_ID_MESA_TURNIP,

        .has_broken_spirv_clamp = driver_id == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS,
        .has_broken_spirv_position_input = driver_id == VK_DRIVER_ID_QUALCOMM_PROPRIETARY,
        .has_broken_unsigned_image_offsets = false,
        .has_broken_signed_operations = false,
        .has_broken_fp16_float_controls = driver_id == VK_DRIVER_ID_NVIDIA_PROPRIETARY,
        .max_compute_shared_memory_size = device.GetMaxComputeSharedMemorySize(),
        .has_broken_fp32_denorm_flush = driver_id == VK_DRIVER_ID_QUALCOMM_PROPRIETARY,
        .ignore_nan_fp_comparisons = false,
        .has_broken_spirv_subgroup_mask_vector_extract_dynamic =
            driver_id == VK_DRIVER_ID_QUALCOMM_PROPRIETARY &&
            device.GetDriverVersion() < VK_MAKE_VERSION(512, 672, 0),
        .has_broken_spirv_subgroup_shuffle = driver_id == VK_DRIVER_ID_QUALCOMM_PROPRIETARY,
        .has_broken_spirv_fragment_shuffle = driver_id == VK_DRIVER_ID_AMD_PROPRIETARY,
        .max_subgroup_size = device.GetMaxSubgroupSize(),
        .has_broken_robust =
            device.IsNvidia() && device.GetNvidiaArch() <= NvidiaArchitecture::Arch_Pascal,
        .has_broken_global_memory_search_call =
            driver_id == VK_DRIVER_ID_NVIDIA_PROPRIETARY &&
            device.GetNvidiaArch() <= NvidiaArchitecture::Arch_Pascal,
        // Mesa MR 45092 ("radv: Clear stale vertex user SGPR state when binding mesh shaders"),
        // in 26.2.5. Only GFX11+ is affected, but the workaround costs one SGPR read anywhere.
        .has_broken_mesh_user_sgprs = driver_id == VK_DRIVER_ID_MESA_RADV &&
                                      device.GetDriverVersion() < VK_MAKE_VERSION(26, 2, 5),
        .min_ssbo_alignment = device.GetStorageBufferAlignment(),
        .max_user_clip_distances = device.GetMaxUserClipDistances()
    };
    profile.support_cooperative_hmma =
        device.IsCooperativeHmmaSupported() && TestCooperativeHmma(device);
    profile.support_cooperative_hmma_16x16x16 =
        !profile.support_cooperative_hmma && device.IsCooperativeHmma16x16x16Supported();
    if (profile.support_cooperative_hmma_16x16x16) {
        LOG_INFO(Render_Vulkan, "Guest tensor operations run on 16x16x16 cooperative matrices");
    }
    // Apple GPUs run compute in 32-lane SIMD groups, the tiles' and the staging's granularity,
    // though MoltenVK reports a minimum subgroup size of 4; other MoltenVK hosts may run smaller
    // subgroups.
    constexpr u32 APPLE_VENDOR_ID = 0x106B;
    profile.support_cooperative_hmma_8x8x8 =
        !profile.support_cooperative_hmma && !profile.support_cooperative_hmma_16x16x16 &&
        device.GetVendorID() == APPLE_VENDOR_ID && device.IsCooperativeHmma8x8x8Supported() &&
        TestCooperativeHmmaTiles(device);
    // Ocarina's output network (145 HMMAs a thread): 47 ms a dispatch on an M4 Pro through
    // shuffles, 8 ms through shared memory.
    profile.software_hmma_through_shared_memory = device.IsMoltenVK() &&
                                                  device.GetVendorID() == APPLE_VENDOR_ID &&
                                                  !profile.support_cooperative_hmma &&
                                                  !profile.support_cooperative_hmma_16x16x16 &&
                                                  !profile.support_cooperative_hmma_8x8x8;
    if (profile.software_hmma_through_shared_memory) {
        LOG_INFO(Render_Vulkan, "Software guest tensor operations read shared memory");
    }
    if (profile.has_broken_mesh_user_sgprs) {
        LOG_INFO(Render_Vulkan, "RADV before 26.2.5: native mesh shaders read the grid size to "
                                "avoid the stale mesh user SGPR hang");
    }
    if (profile.select_global_memory_buffer) {
        constexpr std::array arch_names{"Kepler or older", "Maxwell", "Pascal", "Volta", "Turing",
                                        "Ampere or newer"};
        LOG_INFO(Render_Vulkan, "NVIDIA {}: global memory accesses search the bound buffers {}",
                 arch_names[static_cast<size_t>(device.GetNvidiaArch())],
                 profile.has_broken_global_memory_search_call
                     ? "inline in every stage"
                     : "through one non-inlined function outside task and mesh programs");
    }

    host_info = Shader::HostTranslateInfo{
        .min_ssbo_alignment = device.GetStorageBufferAlignment(),
        .max_per_stage_descriptor_sampled_images = device.GetMaxPerStageDescriptorSampledImages(),
        .max_per_stage_resources = device.GetMaxPerStageResources(),
        .max_per_stage_descriptor_storage_buffers = device.GetMaxPerStageDescriptorStorageBuffers(),
        .max_per_stage_descriptor_samplers = device.GetMaxPerStageDescriptorSamplers(),
        .max_descriptor_set_samplers = device.GetMaxDescriptorSetSamplers(),
        .max_descriptor_set_uniform_buffers = device.GetMaxDescriptorSetUniformBuffers(),
        .max_descriptor_set_uniform_buffers_dynamic = device.GetMaxDescriptorSetUniformBuffersDynamic(),
        .max_descriptor_set_storage_buffers = device.GetMaxDescriptorSetStorageBuffers(),
        .max_descriptor_set_storage_buffers_dynamic = device.GetMaxDescriptorSetStorageBuffersDynamic(),
        .max_descriptor_set_sampled_images = device.GetMaxDescriptorSetSampledImages(),
        .max_descriptor_set_storage_images = device.GetMaxDescriptorSetStorageImages(),
        .max_descriptor_set_input_attachements = device.GetMaxDescriptorSetInputAttachments(),
        .max_compute_shared_memory_size = device.GetMaxComputeSharedMemorySize(),
        .support_float64 = device.IsFloat64Supported(),
        .support_float16 = guest_float16,
        .support_int64 = device.IsShaderInt64Supported(),
        .needs_demote_reorder = driver_id == VK_DRIVER_ID_AMD_PROPRIETARY ||
                                driver_id == VK_DRIVER_ID_AMD_OPEN_SOURCE ||
                                driver_id == VK_DRIVER_ID_SAMSUNG_PROPRIETARY,
        .support_snorm_render_buffer = true,
        .support_viewport_index_layer = device.IsExtShaderViewportIndexLayerSupported(),
        .support_viewport_mask = device.IsNvViewportArray2Supported(),
        .support_geometry_shader_passthrough = device.IsNvGeometryShaderPassthroughSupported(),
        .support_conditional_barrier = device.SupportsConditionalBarriers(),
        .single_lane_geometry_subgroups = !profile.SupportsSubgroupStage(Shader::Stage::Geometry),
        .support_byte_addressed_r16 = true,
        // The arrays are indexed per invocation, which needs nonuniform indexing to be defined.
        .support_handle_table_arrays = device.IsSampledImageArrayNonUniformIndexingSupported(),
        .needs_lrz_disable = driver_id == VK_DRIVER_ID_QUALCOMM_PROPRIETARY,
        .needs_typeless_read_formats = !formatless_reads,
        .support_storage_image_extended_formats = device.IsStorageImageExtendedFormatsSupported(),
    };
    // MoltenVK allows 16 samplers a stage, but more in sets from update-after-bind pools, which
    // it puts in Metal argument buffers. Layouts over the core limits take such a pool
    // (DescriptorLayoutBuilder).
    if (const auto limits = device.UpdateAfterBindSampledLimits()) {
        host_info.max_per_stage_descriptor_samplers = limits->per_stage_samplers;
        host_info.max_per_stage_descriptor_sampled_images = limits->per_stage_sampled_images;
        host_info.max_per_stage_resources = limits->per_stage_resources;
        host_info.max_descriptor_set_samplers = limits->set_samplers;
        host_info.max_descriptor_set_sampled_images = limits->set_sampled_images;
        LOG_INFO(Render_Vulkan,
                 "Descriptor sets over the core limits ({} samplers a stage) use update-after-bind "
                 "pools: up to {} samplers and {} sampled images a stage",
                 device.GetMaxPerStageDescriptorSamplers(), limits->per_stage_samplers,
                 limits->per_stage_sampled_images);
    }
    host_info.ApplyDescriptorLimitPolicy();

    LOG_INFO(Render_Vulkan,
             "Bindless handle tables: sampled image arrays indexed per invocation {}, up to {} "
             "sampled images per stage",
             device.IsSampledImageArrayNonUniformIndexingSupported() ? "supported" : "unsupported",
             host_info.max_per_stage_descriptor_sampled_images);

    if (device.GetMaxVertexInputAttributes() < Maxwell::NumVertexAttributes) {
        LOG_WARNING(Render_Vulkan, "maxVertexInputAttributes is too low: {} < {}",
                    device.GetMaxVertexInputAttributes(), Maxwell::NumVertexAttributes);
    }
    if (device.GetMaxVertexInputBindings() < Maxwell::NumVertexArrays) {
        LOG_WARNING(Render_Vulkan, "maxVertexInputBindings is too low: {} < {}",
                    device.GetMaxVertexInputBindings(), Maxwell::NumVertexArrays);
    }

    LOG_INFO(Render_Vulkan, "DynamicState setting value: {}", u32(Settings::values.dyna_state.GetValue()));

    dynamic_features = {};
    // Keys without the driver, so that a driver update keeps the recorded pipelines
    dynamic_features.driver_id = 0;
    dynamic_features.driver_version = 0;

    // User granularity enforced in vulkan_device.cpp switch statement:
    //   Level 0: Core Dynamic States only
    //   Level 1: Core + EDS1
    //   Level 2: Core + EDS1 + EDS2 (accumulative)
    //   Level 3: Core + EDS1 + EDS2 + EDS3 (accumulative)
    // Here we only verify if extensions were successfully loaded by the device

    dynamic_features.has_extended_dynamic_state =
        device.IsExtExtendedDynamicStateSupported();

    dynamic_features.has_extended_dynamic_state_2 =
        device.IsExtExtendedDynamicState2Supported();
    dynamic_features.has_extended_dynamic_state_2_logic_op =
        device.IsExtExtendedDynamicState2ExtrasSupported();
    dynamic_features.has_extended_dynamic_state_2_patch_control_points = false;

    dynamic_features.has_extended_dynamic_state_3_blend =
        device.IsExtExtendedDynamicState3BlendingSupported();
    dynamic_features.has_extended_dynamic_state_3_enables =
        device.IsExtExtendedDynamicState3EnablesSupported();
    dynamic_features.has_color_write_enable =
        device.IsExtColorWriteEnableSupported();
    dynamic_features.has_dynamic_state3_depth_clamp_enable =
        dynamic_features.has_extended_dynamic_state_3_enables &&
        device.SupportsDynamicState3DepthClampEnable();
    dynamic_features.has_dynamic_state3_logic_op_enable =
        dynamic_features.has_extended_dynamic_state_3_enables &&
        device.SupportsDynamicState3LogicOpEnable();
    dynamic_features.has_dynamic_state3_line_stipple_enable =
        dynamic_features.has_extended_dynamic_state_3_enables &&
        device.SupportsDynamicState3LineStippleEnable();

    // VIDS: Independent toggle (not affected by dyna_state levels)
    dynamic_features.has_dynamic_vertex_input =
        device.IsExtVertexInputDynamicStateSupported() &&
        Settings::values.vertex_input_dynamic_state.GetValue();
    dynamic_features.has_static_vertex_repack =
        StaticVertexRepackEnabled(device.GetMinVertexInputBindingStrideAlignment());
    VideoCommon::Nx2FastDraw::g_dynamic_vertex_input.store(
        dynamic_features.has_dynamic_vertex_input, std::memory_order_relaxed);
    VideoCommon::Nx2FastDraw::g_dynamic_vertex_streams.store(
        dynamic_features.has_dynamic_vertex_input && dynamic_features.has_extended_dynamic_state,
        std::memory_order_relaxed);
    {
        using Bit = VideoCommon::Nx2FastDraw::DynamicStateBit;
        u8 dynamic_mask = Bit::Core;
        if (dynamic_features.has_extended_dynamic_state) {
            dynamic_mask |= Bit::Ext1;
        }
        if (dynamic_features.has_extended_dynamic_state_2) {
            dynamic_mask |= Bit::Ext2;
        }
        if (dynamic_features.has_extended_dynamic_state_3_blend) {
            dynamic_mask |= Bit::Ext3Blend;
        }
        VideoCommon::Nx2FastDraw::g_dynamic_state_mask.store(dynamic_mask,
                                                             std::memory_order_relaxed);
    }

    dynamic_features.has_provoking_vertex = device.IsExtProvokingVertexSupported();
    dynamic_features.has_provoking_vertex_first_mode =
        device.SupportsProvokingVertexFirstMode();
    dynamic_features.has_provoking_vertex_last_mode =
        device.SupportsProvokingVertexLastMode();
    dynamic_features.has_provoking_vertex_tf_preserve =
        device.SupportsTransformFeedbackProvokingVertexPreservation();

    const size_t cpu_threads = GetTotalPipelineWorkers();
    const size_t driver_threads =
        device.HasBrokenParallelShaderCompiling()
            ? 1
            : std::min(cpu_threads, std::max<size_t>(std::thread::hardware_concurrency() / 2, 2));
    if (device.IsExtGraphicsPipelineLibraryEnabled() &&
        !device.HasBrokenParallelShaderCompiling() &&
        !device.IsKhrPipelineExecutablePropertiesEnabled()) {
        fragment_library_workers.reset(new Common::ThreadWorker{
            driver_threads, "VkFragmentBuilder", {}, Common::ThreadPlacement::Background});
        LOG_INFO(Render_Vulkan, "Fast-linked graphics pipeline libraries enabled");
    }
    shader_jobs.emplace(VideoCommon::ShaderJobConfig{
        .cpu_threads = cpu_threads,
        .driver_threads = device.IsAmdLegacyGcn() ? std::min<size_t>(driver_threads, 2)
                                                  : driver_threads,
        .name = "VkShader",
    });
    Nx2InitGpl(); // nx2 shaderwarm: library pipelines' optimized links
}

namespace {
// Pipelines the last two sessions used are built at boot. Each holds ~0.45 MB of driver memory:
// title 1 built 4,800 from eight sessions, 1.5 GB more than building them on first use (but that
// stalled frames 4x as often), while one session of its title screen uses ~1,500.
// MoltenVK keeps the previous eight sessions: a pipeline built while playing goes through
// SPIR-V -> MSL -> Metal, far more than the 2-3 ms the shorter window assumes, so each one
// built at boot is a stutter avoided.
// Ocarina still built pipelines for 1-2 s of every 10 s early in play with two sessions kept:
// keep sixteen (#161).
constexpr u8 UsedPipelinesMaxAge = 16;
constexpr u8 UsedPipelinesMaxAgeMoltenVK = 8;

// Loading Shaders always waits for the pipelines the last two sessions used. Those of older
// sessions go first in the background prebuild, and the load waits for them only while it has
// run less than OlderUsedPipelinesWait: where the driver's cache misses
// (AMD's Windows driver after a new build or driver changed the SPIR-V: ~70 ms a pipeline, an
// Ocarina used list of 14,687 took ~18 min) the game starts and they keep building.
constexpr u8 AwaitedUsedSessions = 2;
constexpr std::chrono::seconds OlderUsedPipelinesWait{60};

u8 MaxUsedPipelineAge(const Device& device) {
    if (device.IsMoltenVK()) {
        return UsedPipelinesMaxAgeMoltenVK;
    }
    return UsedPipelinesMaxAge;
}

// Without a list of the pipelines recent sessions used (the first boot with this cache, or a session
// that ended before saving it), this many cached graphics pipelines at most are built at boot and the
// rest when first needed. A cache that grew over many builds held 48k pipelines, ~21 GB of driver
// memory built before the game started; the list is only saved at exit or after two minutes, so a
// boot that ran out of memory never saved one and the next boot did the same.
constexpr size_t MaxPipelinesWithoutUsedList = 3000;

// Shader cache v2: bytes a job's stage is taken to hold for the scheduler's budget. EGLA-80
// measured ~100 MiB of commit per driver compile in flight (24 at once held ~2.5 GB more than
// idle). A translation's IR pools grow with the program; first guesses until measured.
constexpr u64 DriverCompileBytes = u64{96} << 20;

u64 TranslationBytes(u64 record_bytes) {
    return std::clamp<u64>(record_bytes * 512, u64{8} << 20, u64{512} << 20);
}

u64 IrBytes(std::span<const Shader::IR::Program> programs) {
    u64 bytes{};
    for (const Shader::IR::Program& program : programs) {
        for (const Shader::IR::Block* const block : program.blocks) {
            bytes += sizeof(Shader::IR::Block) + block->Instructions().size() * sizeof(Shader::IR::Inst);
        }
    }
    return bytes;
}

// A graphics pipeline unused for this many frames (~2.5 min at 60 FPS) may be destroyed.
constexpr u64 EvictAfterFrames = 9000;

/// Built graphics pipelines kept before unused ones are destroyed (KeptPipelinesForMemory). 0 on
/// Android, where driver memory is short: every pipeline unused for EvictAfterFrames is destroyed
/// there, except up to MaxUnusedPrebuiltPipelines prebuilt ones no draw has used.
size_t KeptPipelines() {
#ifdef __ANDROID__
    return 0;
#else
    static const size_t kept = KeptPipelinesForMemory(Common::GetMemInfo().TotalPhysicalMemory);
    return kept;
#endif
}

/// Destroys the pipelines of `pipelines` (a map or a deque of pairs holding unique_ptrs), telling
/// the frontend every few hundred that the teardown still moves: tens of thousands of them took
/// longer than the frontend waited for the emulation thread.
template <typename Container>
void DestroyPipelinesWithProgress(Container& pipelines) {
    constexpr size_t ProgressEvery = 256;
    size_t destroyed = 0;
    for (auto& entry : pipelines) {
        entry.second.reset();
        if (++destroyed % ProgressEvery == 0) {
            Common::NoteShutdownProgress();
        }
    }
    pipelines.clear();
    Common::NoteShutdownProgress();
}

/// Why a draw or dispatch built its pipeline at run time
enum class RuntimeBuild : size_t {
    Recorded, ///< Graphics, recorded on disk but not built at boot: translated from live state
    New,      ///< Graphics, in no record
    Evicted,  ///< Graphics, translated again after eviction
    Compute,
    Kept,     ///< Graphics, rebuilt from the SPIR-V kept at eviction, compiled on workers
    Prebuild, ///< Graphics, from the background prebuild while queued (built here) or building
};

void ReportRuntimePipeline(RuntimeBuild kind, std::chrono::steady_clock::duration elapsed,
                           std::string_view shaders = {},
                           std::chrono::nanoseconds translation_wait = {},
                           std::chrono::nanoseconds stage_translation = {});
void LogRuntimePipelineTotals();
} // Anonymous namespace

PipelineCache::~PipelineCache() {
    Nx2StopPrecompile(); // nx2 shaderwarm
    serialization_stop.request_stop();
    StopBackgroundJobs();
    // The pipelines' builds end before the driver pipeline cache they build into goes.
    shader_jobs->Shutdown();
    Common::NoteShutdownProgress();
    serialization_thread.WaitForRequests();
    Common::NoteShutdownProgress();
    Nx2Stats::FinalReport();
    SaveUsedPipelines();
    if (use_vulkan_pipeline_cache && !vulkan_pipeline_cache_filename.empty()) {
        SerializeVulkanPipelineCache(vulkan_pipeline_cache_filename, vulkan_pipeline_cache,
                                     CACHE_VERSION);
    }
    Common::NoteShutdownProgress();
    LogRuntimePipelineTotals();
    // After the records the serialization thread queued: its writer drains on destruction
    shader_cache_v2 = nullptr;
    cache_v2.reset();
    Common::NoteShutdownProgress();
    DestroyPipelinesWithProgress(graphics_cache);
    DestroyPipelinesWithProgress(evicted_pipelines);
    if (pipeline_binaries) {
        pipeline_binaries->LogCounts("at the end of the session");
        pipeline_binaries.reset();
    }
}

void PipelineCache::SaveUsedPipelines() {
    used_pipelines_saved = std::chrono::steady_clock::now();
    // A session too short to say what the game uses (a boot to the menu) keeps the old list.
    constexpr size_t MinimumUsed = 64;
    if (!cache_v2 || used_this_session.size() + used_and_evicted.size() < MinimumUsed) {
        return;
    }
    // This session's record, written by the cache's thread; older sessions keep theirs.
    VideoCommon::ShaderCacheV2::UsedRecord record{.session_time = used_session_time};
    for (const auto& [key, pipeline] : graphics_cache) {
        if (used_this_session.contains(pipeline.get())) {
            record.pipelines.push_back(key.Hash());
        }
    }
    record.pipelines.insert(record.pipelines.end(), used_and_evicted.begin(),
                            used_and_evicted.end());
    std::ranges::sort(record.pipelines);
    record.pipelines.erase(std::ranges::unique(record.pipelines).begin(), record.pipelines.end());
    cache_v2->Writer().Append(VideoCommon::ShaderCacheV2::RecordKind::Used, used_session_key,
                              VideoCommon::ShaderCacheV2::EncodeUsed(record));
}

GraphicsPipeline* PipelineCache::CurrentGraphicsPipeline(bool key_unchanged) {
    VideoCommon::GpuSplit::BackOwned("PipelineCache::CurrentGraphicsPipeline");

    if (VideoCommon::GpuSplit::TracksGraphicsLookups()) {
        ++graphics_lookups;
        last_lookup_kept = false;
    }
    if (key_unchanged && current_pipeline != nullptr && !vertex_input_lent && StagesClean() &&
        !(maxwell3d->GetNativeMacroEngine().native_turing && maxwell3d->regs.IsMeshEnabled()))
        [[likely]] {
        last_lookup_kept = true;
        current_pipeline->MarkUsed(frame_count);
        if (current_pipeline->IsBuilt()) [[likely]] {
            return current_pipeline;
        }
        return BuiltPipeline(current_pipeline);
    }
    std::array<u64, 6> hashes;
    if (key_unchanged) {
        hashes = graphics_key.unique_hashes;
    }
    if (!RefreshStages(graphics_key.unique_hashes)) {
        current_pipeline = nullptr;
        return nullptr;
    }
    const bool mesh_draw =
        maxwell3d->GetNativeMacroEngine().native_turing && maxwell3d->regs.IsMeshEnabled();
    // Refresh would rebuild the key current_pipeline was found with: same registers, programs and
    // topology (its parts kept behind dirty flags come from the same registers).
    if (key_unchanged && current_pipeline != nullptr && !mesh_draw && !vertex_input_lent &&
        hashes == graphics_key.unique_hashes) {
        last_lookup_kept = true;
        current_pipeline->MarkUsed(frame_count);
        if (current_pipeline->IsBuilt()) [[likely]] {
            return current_pipeline;
        }
        return BuiltPipeline(current_pipeline);
    }
    if (vertex_input_lent && !mesh_draw) {
        // Refresh keeps the key's vertex input until the registers change it.
        vertex_input_lent = false;
        maxwell3d->dirty.flags[Dirty::VertexInput] = true;
    }
    graphics_key.state.Refresh(*maxwell3d, dynamic_features);
    if (mesh_draw) {
        // Before the transitions, which hold the lender's key
        if (!mesh_vertex_inputs_seeded) {
            mesh_vertex_inputs_seeded = true;
            for (const auto& [key, pipeline] : graphics_cache) {
                if (CanSeedMeshVertexInput(pipeline.get())) {
                    mesh_vertex_inputs.Add(key);
                }
            }
        }
        vertex_input_lent |= mesh_vertex_inputs.Lend(graphics_key);
    }

    if (current_pipeline) {
        GraphicsPipeline* const next{current_pipeline->Next(graphics_key)};
        if (next) {
            current_pipeline = next;
            current_pipeline->MarkUsed(frame_count);
            if (current_pipeline->IsBuilt()) [[likely]] {
                return current_pipeline;
            }
            return BuiltPipeline(current_pipeline);
        }
    }
    return CurrentGraphicsPipelineSlowPath();
}

ComputePipeline* ComputePipelineCacheEntry::Get(bool native, GPUVAddr address,
                                                const ComputePipelineCacheKey& key) const {
    if (!pipeline && native) {
        throw Shader::RuntimeError(
            "Native compute pipeline unavailable: address={:#x} shader={:#016x} pipeline={:#016x}: {}",
            address, key.unique_hash, key.Hash(),
            failure.empty() ? "No compiler diagnostic was recorded" : failure);
    }
    return pipeline.get();
}

constexpr u32 MaxComputeRebuilds = 4;

bool PipelineCache::StaleNullPointerSlot(const ComputePipelineCacheEntry& entry) const {
    const auto& qmd{kepler_compute->launch_description};
    for (const auto& [index, offset] : entry.null_pointer_slots) {
        if (index >= qmd.const_buffer_config.size() ||
            ((qmd.const_buffer_enable_mask >> index) & 1) == 0) {
            continue;
        }
        const auto& cbuf{qmd.const_buffer_config[index]};
        if (offset + sizeof(u64) > cbuf.size) {
            continue; // The translator reads past the bound size as zero, too
        }
        const GPUVAddr slot{cbuf.Address() + offset};
        if (!gpu_memory->IsFullyMappedRange(slot, sizeof(u64))) {
            continue;
        }
        const GPUVAddr address{gpu_memory->Read<u64>(slot)};
        if (address != 0 && gpu_memory->IsWithinGPUAddressRange(address) &&
            gpu_memory->IsFullyMappedRange(address, 1)) {
            LOG_INFO(Render_Vulkan,
                     "Rebuilding compute program {:#x}: c{}[{:#x}] was null at translation and "
                     "now points to {:#x}",
                     kepler_compute->regs.code_loc.Address() + qmd.program_start, index, offset, address);
            return true;
        }
    }
    return false;
}

ComputePipelineLookupKey PipelineCache::DispatchLookupKey(
    const ComputePipelineCacheKey& key) const {
    const auto& qmd{kepler_compute->launch_description};
    const u32 high{kepler_compute->IsNativeMode() ? static_cast<u32>(qmd.local_crs_alloc.Value())
                                                  : 0U};
    return {key, qmd.local_pos_alloc + qmd.local_crs_alloc, high};
}

ComputePipeline* PipelineCache::CurrentComputePipeline(u64& native_key) {
    VideoCommon::GpuSplit::BackOwned("PipelineCache::CurrentComputePipeline");

    const ShaderInfo* const shader{ComputeShader()};
    if (!shader) {
        return nullptr;
    }
    native_key = shader->lowered_native ? shader->lowered_native->native_program_key : 0;
    const auto& qmd{kepler_compute->launch_description};
    const ComputePipelineCacheKey key{
        .unique_hash = shader->unique_hash,
        .shared_memory_size = qmd.shared_alloc,
        .workgroup_size{qmd.block_dim_x, qmd.block_dim_y, qmd.block_dim_z},
    };
    const ComputePipelineLookupKey lookup{DispatchLookupKey(key)};
    auto it{FindComputePipeline(compute_cache, lookup)};
    const bool is_new{it == compute_cache.end()};
    if (is_new) {
        auto created{CreateComputePipeline(key, shader)};
        const auto stored_key =
            created.pipeline ? TranslatedComputeKey(lookup, created.depends_on_local_memory_layout)
                             : lookup;
        it = compute_cache.try_emplace(stored_key).first;
        it->second = std::move(created);
    }
    ComputePipelineCacheEntry* entry{&it->second};
    const auto replace = [&](ComputePipelineCacheEntry&& rebuilt) {
        it = PublishComputeRebuild(compute_cache, it, std::move(rebuilt),
                                   [&](std::unique_ptr<ComputePipeline>&& pipeline) {
                                       retired_compute_pipelines.emplace_back(
                                           scheduler.CurrentTick(), std::move(pipeline));
                                   });
        entry = &it->second;
    };
    if (is_new) {
        // Built above
    } else if (entry->pending_rebuild) {
        if (entry->pending_rebuild->pipeline->IsBuilt()) {
            auto rebuilt{std::move(*entry->pending_rebuild)};
            entry->pending_rebuild.reset();
            if (rebuilt.pipeline->IsBound()) {
                replace(std::move(rebuilt));
            } else {
                LOG_WARNING(Render_Vulkan, "Keeping compute shader {:016x}: rebuild failed to compile",
                            key.unique_hash);
                retired_compute_pipelines.emplace_back(scheduler.CurrentTick(),
                                                       std::move(rebuilt.pipeline));
                entry->rebuilds = MaxComputeRebuilds;
            }
        }
    } else if (!entry->null_pointer_slots.empty() && entry->rebuilds < MaxComputeRebuilds &&
               StaleNullPointerSlot(*entry)) {
        // The translation dropped accesses through a pointer that was null back then. Which slots
        // the game fills depends on the area, so the new one keeps binding every pointer this one
        // binds, null now or not: a null pointer binds nothing.
        auto rebuilt{CreateComputePipeline(key, shader, entry->mapped_pointers)};
        // The current translation keeps running until the new one's driver compile is done.
        if (rebuilt.pipeline && entry->pipeline && !rebuilt.pipeline->IsBuilt()) {
            entry->pending_rebuild =
                std::make_unique<ComputePipelineCacheEntry>(std::move(rebuilt));
        } else if (rebuilt.pipeline && (!entry->pipeline || rebuilt.pipeline->IsBound())) {
            replace(std::move(rebuilt));
        } else {
            // Keep the working translation when the new one cannot be built (for example a
            // narrow access that now stays global across two buffers) or its driver compile
            // already failed, and stop retrying.
            LOG_WARNING(Render_Vulkan, "Keeping compute shader {:016x}: rebuild failed: {}",
                        key.unique_hash,
                        rebuilt.pipeline ? std::string{"driver compile failed"} : rebuilt.failure);
            if (rebuilt.pipeline) {
                retired_compute_pipelines.emplace_back(scheduler.CurrentTick(),
                                                       std::move(rebuilt.pipeline));
            }
            entry->rebuilds = MaxComputeRebuilds;
        }
    }
    if (!ServesLookup(it->first, lookup)) {
        // A rebuild for another dispatch's layout finished: this one needs its own.
        return CurrentComputePipeline(native_key);
    }
    if (VideoCommon::StutterTrace::Enabled() && !std::exchange(entry->used, true)) {
        VideoCommon::StutterTrace::CountLookup(
            is_new ? VideoCommon::StutterTrace::Lookup::ComputeNew
                   : VideoCommon::StutterTrace::Lookup::ComputePrebuilt);
    }
    ComputePipeline* const result =
        entry->Get(kepler_compute->IsNativeMode(),
                   kepler_compute->regs.code_loc.Address() + qmd.program_start, key);
    if (result != nullptr && kepler_compute->IsNativeMode()) {
        const u64 schema_gen = VideoCommon::Nx2ComputeWrites::Generation();
        const u64 code_addr = kepler_compute->regs.code_loc.Address() + qmd.program_start;
        const u64 as_id = gpu_memory->GetID();
        if (entry->write_schema_generation != schema_gen || entry->write_schema_addr != code_addr ||
            entry->write_schema_as != as_id) {
            VideoCommon::Nx2ComputeWrites::Publish(as_id, code_addr, result->ShaderInfo(),
                                                   entry->null_pointer_slots);
            entry->write_schema_generation = schema_gen;
            entry->write_schema_addr = code_addr;
            entry->write_schema_as = as_id;
        }
    }
    return result;
}

ComputePipeline* PipelineCache::UnlentComputePipeline(u64& native_key) {
    VideoCommon::GpuSplit::BackOwned("PipelineCache::UnlentComputePipeline");
    const ShaderInfo* const shader{KnownComputeShader()};
    if (!shader) {
        return nullptr;
    }
    const auto& qmd{kepler_compute->launch_description};
    const ComputePipelineCacheKey key{
        .unique_hash = shader->unique_hash,
        .shared_memory_size = qmd.shared_alloc,
        .workgroup_size{qmd.block_dim_x, qmd.block_dim_y, qmd.block_dim_z},
    };
    const auto it{FindComputePipeline(compute_cache, DispatchLookupKey(key))};
    if (it == compute_cache.end()) {
        return nullptr;
    }
    ComputePipelineCacheEntry& entry{it->second};
    if (!entry.pipeline || entry.pending_rebuild ||
        (!entry.null_pointer_slots.empty() && entry.rebuilds < MaxComputeRebuilds &&
         StaleNullPointerSlot(entry)) ||
        !KnownComputeShaderChecks(shader)) {
        return nullptr;
    }
    native_key = shader->lowered_native ? shader->lowered_native->native_program_key : 0;
    if (VideoCommon::StutterTrace::Enabled() && !std::exchange(entry.used, true)) {
        VideoCommon::StutterTrace::CountLookup(VideoCommon::StutterTrace::Lookup::ComputePrebuilt);
    }
    ComputePipeline* const result = entry.pipeline.get();
    if (result != nullptr && kepler_compute->IsNativeMode()) {
        const u64 schema_gen = VideoCommon::Nx2ComputeWrites::Generation();
        const u64 code_addr = kepler_compute->regs.code_loc.Address() + qmd.program_start;
        const u64 as_id = gpu_memory->GetID();
        if (entry.write_schema_generation != schema_gen || entry.write_schema_addr != code_addr ||
            entry.write_schema_as != as_id) {
            VideoCommon::Nx2ComputeWrites::Publish(as_id, code_addr, result->ShaderInfo(),
                                                   entry.null_pointer_slots);
            entry.write_schema_generation = schema_gen;
            entry.write_schema_addr = code_addr;
            entry.write_schema_as = as_id;
        }
    }
    return result;
}

void PipelineCache::LoadDiskResources(u64 title_id, std::stop_token stop_loading,
                                      const VideoCore::DiskResourceLoadCallback& callback) {
    if (title_id == 0) {
        return;
    }
    if (!pipeline_cache_filename.empty()) {
        StopBackgroundJobs();
        serialization_thread.WaitForRequests();
        if (use_vulkan_pipeline_cache && !vulkan_pipeline_cache_filename.empty()) {
            SerializeVulkanPipelineCache(vulkan_pipeline_cache_filename, vulkan_pipeline_cache,
                                         CACHE_VERSION);
        }
        shader_cache_v2 = nullptr;
        cache_v2.reset();
        pipeline_binaries.reset();
    }

    namespace StutterTrace = VideoCommon::StutterTrace;
    const auto load_begin = std::chrono::steady_clock::now();
    StutterTrace::BootMarker("shader_load_begin");
    const auto shader_dir{Common::FS::GetEdenPath(Common::FS::EdenPath::ShaderDir)};
    const auto base_dir{shader_dir / fmt::format("{:016x}", title_id)};
    if (!Common::FS::CreateDir(shader_dir) || !Common::FS::CreateDir(base_dir)) {
        LOG_ERROR(Common_Filesystem, "Failed to create pipeline cache directories");
        return;
    }
    namespace CacheV2 = VideoCommon::ShaderCacheV2;
    pipeline_cache_filename = base_dir / CacheV2::FileName;
    // Left by a boot load that never finished (a driver crash, abort or hang): this boot builds
    // nothing from the cache. The lock is held for as long as the marker may be there, so while
    // another emulator holds it, its load is running (or its crash dump is being written).
    auto boot_marker = pipeline_cache_filename;
    boot_marker += ".booting";
    auto boot_lock_path = boot_marker;
    boot_lock_path += ".lock";
    const Common::FS::FileLock boot_lock{boot_lock_path};
    const bool build_at_boot =
        boot_lock.Held() ? !Common::FS::Exists(boot_marker) : !boot_lock.Busy();
    if (boot_lock.Busy()) {
        LOG_WARNING(Render_Vulkan, "Shader cache v2: another emulator is loading this title's "
                                   "cache; building none at boot this time");
    } else if (!build_at_boot) {
        LOG_WARNING(Render_Vulkan, "Shader cache v2: the last boot ended while building cached "
                                   "pipelines; building none at boot this time");
    }
    const auto migration =
        MigrateLegacyPipelineCache(base_dir, pipeline_cache_filename, MaxUsedPipelineAge(device));
    if (migration.version) {
        LOG_INFO(Render_Vulkan,
                 "Shader cache v2 started from the version {} cache: {} graphics and {} "
                 "compute pipelines ({} records collapsed), {} used-list entries",
                 *migration.version, migration.graphics, migration.compute, migration.collapsed,
                 migration.used);
    } else if (migration.failed) {
        LOG_WARNING(Render_Vulkan, "Couldn't start shader cache v2 from the older cache");
    }
    Nx2OpenStageCache(base_dir); // nx2 shaderwarm: vulkan_ir.bin, EDEN_NX2_PRECOMPILE
    cache_v2 = std::make_unique<CacheV2::Cache>(pipeline_cache_filename);
    if (!build_at_boot) {
        cache_v2->KeepStalePrograms();
    }
    shader_cache_v2 = cache_v2.get();
    pipeline_binaries = PipelineBinaries::Open(device, base_dir);
    // Without the lock: another emulator's appends are complete records or a cut-off tail.
    // The payload hashes are checked on the shader job workers.
    auto log_v2 = std::make_shared<CacheV2::LogFile>(CacheV2::ReadLogFile(
        pipeline_cache_filename, [this](size_t count, const std::function<void(size_t)>& task) {
            VideoCommon::ParallelFor(*shader_jobs, count, task);
        }));
    cache_v2->LoadPrograms(log_v2->parsed.live);
    const CacheV2::LogStats& stats = log_v2->parsed.stats;
    LOG_INFO(Render_Vulkan,
             "Shader cache v2: {} bytes, {} live records, {} superseded, {} tombstones, {} "
             "damaged headers, {} damaged records, {} bytes skipped, {} bytes cut off",
             stats.file_size, stats.live, stats.superseded, stats.tombstones, stats.bad_headers,
             stats.bad_payloads, stats.skipped_bytes, stats.torn_tail_bytes);
    std::vector<u64> expired_sessions;
    used_pipelines =
        UsedPipelinesFromLog(log_v2->parsed.live, MaxUsedPipelineAge(device), expired_sessions);
    for (const u64 session : expired_sessions) {
        cache_v2->Writer().Append(CacheV2::RecordKind::Tombstone, session,
                                  CacheV2::TombstonePayload(CacheV2::RecordKind::Used));
    }
    used_session_time = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                             std::chrono::system_clock::now().time_since_epoch())
                                             .count());
    used_session_key = used_session_time ^ std::random_device{}();
    used_pipelines_saved = std::chrono::steady_clock::now();

    namespace ShaderWarm = VideoCommon::ShaderWarm;
    const bool precache =
        ShaderWarm::PrecacheBeforeStart(
            Settings::values.precache_shaders.GetValue(), ShaderWarm::TakeWarmBeforeStart(),
            ShaderWarm::WarmRequested(ShaderWarm::ComputeWarmPath(title_id))) &&
        build_at_boot;
    if (use_vulkan_pipeline_cache) {
        vulkan_pipeline_cache_filename =
            VideoCommon::VersionedPipelineCachePath(base_dir, "vulkan_pipelines", CACHE_VERSION);
        if (VideoCommon::CarryOverPipelineCache(
                base_dir, "vulkan_pipelines", VULKAN_CACHE_MAGIC_NUMBER,
                VideoCommon::CompatibleVulkanPipelineCacheVersions, CACHE_VERSION)
                .failed) {
            LOG_WARNING(Render_Vulkan,
                        "Couldn't copy the older driver pipeline cache; this one starts empty");
        }
        vulkan_pipeline_cache =
            LoadVulkanPipelineCache(vulkan_pipeline_cache_filename, CACHE_VERSION);
        if (!vulkan_pipeline_cache_restored) {
            // The precache progress names builds the lost cache held. Dropped before the empty
            // cache is saved, which would make the progress readable again at the next boot.
            std::error_code ec;
            std::filesystem::remove(
                ShaderWarm::WarmProgressPath(ShaderWarm::ComputeWarmPath(title_id)), ec);
        }
    }
    if (boot_lock.Held() && !Common::FS::NewFile(boot_marker)) {
        LOG_WARNING(Common_Filesystem, "Couldn't create {}",
                    Common::FS::PathToUTF8String(boot_marker));
    }
    LoadPipelinesV2(title_id, std::move(log_v2), stop_loading, callback, load_begin, precache,
                    build_at_boot);
    if (boot_lock.Held()) {
        Common::FS::RemoveFile(boot_marker);
    }
}

bool PipelineCache::KeyFitsDevice(const GraphicsPipelineCacheKey& key) const {
    if ((key.state.extended_dynamic_state != 0) != dynamic_features.has_extended_dynamic_state ||
        (key.state.extended_dynamic_state_2 != 0) !=
            dynamic_features.has_extended_dynamic_state_2 ||
        (key.state.extended_dynamic_state_2_logic_op != 0) !=
            dynamic_features.has_extended_dynamic_state_2_logic_op ||
        (key.state.extended_dynamic_state_3_blend != 0) !=
            dynamic_features.has_extended_dynamic_state_3_blend ||
        (key.state.extended_dynamic_state_3_enables != 0) !=
            dynamic_features.has_extended_dynamic_state_3_enables ||
        (key.state.color_write_enable_dynamic != 0) != dynamic_features.has_color_write_enable ||
        (key.state.dynamic_vertex_input != 0) != dynamic_features.has_dynamic_vertex_input) {
        return false;
    }
    const bool key_requests_provoking_last = key.state.provoking_vertex_last != 0;
    if (key_requests_provoking_last && !dynamic_features.has_provoking_vertex_last_mode) {
        return false;
    }
    const bool key_uses_transform_feedback = key.state.xfb_enabled != 0;
    return !key_uses_transform_feedback || !key_requests_provoking_last ||
           dynamic_features.has_provoking_vertex_tf_preserve;
}

PipelineBuildQueue PipelineCache::BuildQueue(bool build_in_parallel, u64 cpu_bytes) {
    if (!build_in_parallel) {
        return {.owner_builds = true};
    }
    return {.jobs = &*shader_jobs, .cpu_bytes = cpu_bytes, .driver_bytes = DriverCompileBytes};
}

std::shared_ptr<ShaderPools> PipelineCache::TakeSparePools() {
    {
        std::scoped_lock lock{spare_pools_mutex};
        if (!spare_pools.empty()) {
            auto pools = std::move(spare_pools.back());
            spare_pools.pop_back();
            return pools;
        }
    }
    return std::make_shared<ShaderPools>();
}

void PipelineCache::ReturnPools(std::shared_ptr<ShaderPools> pools) {
    ReturnShaderPools(std::move(pools), spare_pools_mutex, spare_pools);
}

void PipelineCache::StopBackgroundJobs() {
    scheduled_prebuild.reset();
}

// Set while this thread translates a cached graphics record: CreateGraphicsPipeline drops one
// that binds a pointer word its capture saw unmapped (Shader::Info::binds_unmapped_pointer_word)
// before it constructs the pipeline, and sets the flag
static thread_local bool* t_dropped_unmapped_pointer_word{};

std::unique_ptr<GraphicsPipeline> PipelineCache::TranslateCachedGraphics(
    std::span<const u8> payload, const GraphicsPipelineCacheKey& key,
    PipelineStatistics* statistics, bool& incomplete) {
    std::vector<FileEnvironment> envs;
    Common::UniqueFunction<void, std::istream&, FileEnvironment> read_compute{
        [](std::istream&, FileEnvironment) {
            throw std::ios_base::failure("Compute pipeline in another kind of record");
        }};
    Common::UniqueFunction<void, std::istream&, std::vector<FileEnvironment>> read_graphics{
        [&](std::istream& file, std::vector<FileEnvironment> read) {
            GraphicsPipelineCacheKey read_key;
            file.read(reinterpret_cast<char*>(&read_key), sizeof(read_key));
            VideoCommon::CheckGraphicsRecord(read_key.unique_hashes, read.size());
            envs = std::move(read);
        }};
    VideoCommon::ReadPipelinePayload(payload, read_compute, read_graphics);
    ShaderPools pools;
    boost::container::static_vector<Shader::Environment*, Maxwell::MaxShaderProgram> env_ptrs;
    for (auto& env : envs) {
        env_ptrs.push_back(&env);
    }
    bool dropped{};
    t_dropped_unmapped_pointer_word = &dropped;
    SCOPE_EXIT {
        t_dropped_unmapped_pointer_word = nullptr;
    };
    auto pipeline{CreateGraphicsPipeline(pools, key, MakeSpan(env_ptrs), statistics, false)};
    if (dropped) {
        // The record froze a storage pointer the capture saw null (graphics translations aren't
        // rebuilt when it fills, compute ones are): captured again when the game draws it.
        LOG_INFO(Render_Vulkan,
                 "Pipeline record {:016x} binds a pointer as a texture handle; capturing it again",
                 key.Hash());
        incomplete = true;
        return nullptr;
    }
    const u32 read_properties = host_info.EnvironmentReadProperties();
    incomplete = std::ranges::any_of(envs, [read_properties](const FileEnvironment& env) {
        return env.LacksRecordedValue(read_properties);
    });
    if (incomplete) {
        return nullptr;
    }
    return pipeline;
}

void PipelineCache::LoadPipelinesV2(u64 title_id,
                                    std::shared_ptr<const VideoCommon::ShaderCacheV2::LogFile> log,
                                    std::stop_token stop_loading,
                                    const VideoCore::DiskResourceLoadCallback& callback,
                                    std::chrono::steady_clock::time_point load_begin, bool precache,
                                    bool build_at_boot) {
    namespace CacheV2 = VideoCommon::ShaderCacheV2;
    namespace StutterTrace = VideoCommon::StutterTrace;
    using CacheV2::RecordKind;
    using VideoCommon::ShaderJobPriority;
    auto& jobs = *shader_jobs;
    const u32 read_properties = host_info.EnvironmentReadProperties();

    // The boot builds (Soon), which Loading Shaders waits for, and the background prebuild. A
    // stopped load cancels both; the workers stay for the game.
    const VideoCommon::ShaderJobBatch boot = jobs.CreateBatch();
    scheduled_prebuild.emplace(jobs);
    prebuild_load_begin.reset();
    const std::stop_callback cancel_load{
        stop_loading, [&jobs, boot, prebuild = scheduled_prebuild->Batch()] {
            jobs.Cancel(boot);
            jobs.Cancel(prebuild);
        }};

    struct {
        std::mutex mutex;
        size_t total{};
        size_t built{};
        size_t compute_layouts{};
        size_t compute_built{};
        size_t graphics_built{};
        /// Older sessions' used pipelines in the prebuild, shown in the load's progress
        size_t older_used{};
        bool has_loaded{};
        DriverBuildTimes driver_builds;
        std::unique_ptr<PipelineStatistics> statistics;
        /// Records the load never chooses, as in the old cache; begin is the index in records
        std::vector<VideoCommon::PipelineRecord> incomplete;
        std::vector<std::pair<u64, VideoCommon::PipelineRecord>> incomplete_graphics;
        std::vector<VideoCommon::PipelineRecord> copies;
    } state;
    if (device.IsKhrPipelineExecutablePropertiesEnabled()) {
        state.statistics = std::make_unique<PipelineStatistics>(device);
    }
    // Under state.mutex
    const auto built_one = [&state, &callback] {
        ++state.built;
        if (state.has_loaded) {
            callback(VideoCore::LoadCallbackStage::Build, state.built,
                     state.total + state.older_used);
        }
    };
    // The graphics and compute records read, by the index a PipelineRecord's begin stands for
    std::vector<const CacheV2::LogRecord*> records;
    const auto pipeline_record = [&records](size_t index) {
        return VideoCommon::PipelineRecord{.begin = index, .end = index + 1, .hash = records[index]->key};
    };
    // Intact, but not a record this build reads: it goes.
    const auto unreadable = [this](const CacheV2::LogRecord& record, const char* reason) {
        LOG_ERROR(Common_Filesystem, "Shader cache v2 record {:016x}: {}", record.key, reason);
        cache_v2->Writer().Append(RecordKind::Tombstone, record.key,
                                  CacheV2::TombstonePayload(record.kind));
    };

    // One pass over the records without reading them, which the jobs do in parallel: all
    // translations of a compute key go to one job, which selects candidates by layout.
    ::Common::unordered_map<ComputePipelineCacheKey, std::vector<size_t>> compute_keys;
    std::vector<std::pair<size_t, GraphicsPipelineCacheKey>> boot_graphics;
    std::vector<std::pair<size_t, GraphicsPipelineCacheKey>> skipped_graphics;
    struct OlderUsed {
        size_t index;
        GraphicsPipelineCacheKey key;
        u8 age;
    };
    std::vector<OlderUsed> older_used;
    std::vector<CacheV2::ProgramRecord> stale_programs;
    for (const CacheV2::LogRecord& record : log->parsed.live) {
        if (record.kind != RecordKind::Program) {
            continue;
        }
        const auto stamp = CacheV2::ProgramStamp(record.payload);
        if (!stamp) {
            continue;
        }
        cache_v2->AddProgram(record.key, *stamp);
        if (*stamp != CacheV2::LoweringStamp()) {
            if (auto program = CacheV2::DecodeProgram(record.payload);
                program && CacheV2::ProgramKey(*program) == record.key) {
                stale_programs.push_back(std::move(*program));
            }
        }
    }
    // Programs another build recorded are lowered again before any of their pipelines is built:
    // the records of those whose code or texture bound buffer changed move to this build's code
    // (a pipeline key holds the code's hash alone, so one built from the old record would be hit
    // with the new texture bound buffer). Their own records follow last, so that a load cut short
    // does this again at the next boot.
    std::vector<CacheV2::LogAppend> relinked_appends;
    std::vector<CacheV2::LogRecord> relinked_records;
    std::unordered_set<u64> replaced_records;
    if (build_at_boot && !stale_programs.empty() && !stop_loading.stop_requested()) {
        const size_t stale_count = stale_programs.size();
        CacheV2::ForEach for_each = [&jobs](size_t count, const std::function<void(size_t)>& task) {
            VideoCommon::ParallelFor(jobs, count, task);
        };
        RevalidatedPrograms revalidated =
            RevalidateProgramRecords(std::move(stale_programs), for_each);
        relinked_appends =
            RelinkPipelineRecords(log->parsed.live, revalidated.relinked,
                                  [&stop_loading] { return stop_loading.stop_requested(); });
        if (!stop_loading.stop_requested()) {
            for (const CacheV2::LogAppend& append : relinked_appends) {
                cache_v2->Writer().Append(append.kind, append.key, append.payload);
                replaced_records.insert(append.key);
                if (append.kind == RecordKind::Tombstone) {
                    continue;
                }
                relinked_records.push_back({.kind = append.kind,
                                            .flags = 0,
                                            .key = append.key,
                                            .offset = 0,
                                            .payload = append.payload});
            }
            for (const CacheV2::LogAppend& append :
                 RelinkUsedPipelines(log->parsed.live, relinked_appends, MaxUsedPipelineAge(device),
                                     used_pipelines)) {
                cache_v2->Writer().Append(append.kind, append.key, append.payload);
            }
            for (const CacheV2::ProgramRecord& program : revalidated.unchanged) {
                cache_v2->RecordProgram(program);
            }
            for (const auto& [hash, relinked] : revalidated.relinked) {
                cache_v2->RecordProgram(relinked.program);
            }
            for (const u64 key : revalidated.superseded_program_keys) {
                cache_v2->Writer().Append(RecordKind::Tombstone, key,
                                          CacheV2::TombstonePayload(RecordKind::Program));
            }
            LOG_INFO(Render_Vulkan,
                     "Shader cache v2: {} programs of another build lowered again, {} to other "
                     "code or texture bound buffer, {} pipeline records moved to it",
                     stale_count, revalidated.relinked.size(), relinked_records.size());
        }
    }
    std::vector<const CacheV2::LogRecord*> plan;
    plan.reserve(log->parsed.live.size() + relinked_records.size());
    for (const CacheV2::LogRecord& record : log->parsed.live) {
        if (record.kind == RecordKind::Program ||
            ((record.kind == RecordKind::Graphics || record.kind == RecordKind::Compute) &&
             replaced_records.contains(record.key))) {
            continue;
        }
        plan.push_back(&record);
    }
    for (const CacheV2::LogRecord& record : relinked_records) {
        plan.push_back(&record);
    }

    size_t graphics_records = 0;
    size_t compute_records = 0;
    size_t skipped_pipelines = 0;
    size_t queued_graphics = 0;
    // build_all_cached_shaders, or a game whose shaders the user asked to precompile: the rest
    // too, in the room the recent sessions' pipelines leave under the pipelines kept built
    const bool build_all =
        Settings::values.build_all_cached_shaders.GetValue() ||
        VideoCommon::ShaderWarm::WarmRequested(VideoCommon::ShaderWarm::ComputeWarmPath(title_id));
    const size_t kept_pipelines = KeptPipelines();
    const size_t boot_used =
        used_pipelines.empty() ? MaxPipelinesWithoutUsedList : used_pipelines.size();
    const size_t spare_pipelines = kept_pipelines == 0
                                       ? std::numeric_limits<size_t>::max()
                                       : kept_pipelines - std::min(kept_pipelines, boot_used);
    size_t queued_spare = 0;
    for (const CacheV2::LogRecord* const planned : plan) {
        const CacheV2::LogRecord& record = *planned;
        if (stop_loading.stop_requested()) {
            break;
        }
        if (record.kind == RecordKind::Compute) {
            ++compute_records;
            const auto key = PipelineRecordKey<ComputePipelineCacheKey>(record.payload);
            if (!key) {
                unreadable(record, "Compute pipeline record without a key");
                continue;
            }
            if (!build_at_boot) {
                continue;
            }
            compute_keys[*key].push_back(records.size());
            records.push_back(&record);
            continue;
        }
        if (record.kind != RecordKind::Graphics) {
            continue;
        }
        ++graphics_records;
        const auto key = PipelineRecordKey<GraphicsPipelineCacheKey>(record.payload);
        if (!key) {
            unreadable(record, "Graphics pipeline record without a key");
            continue;
        }
        const size_t index = records.size();
        records.push_back(&record);
        if (!KeyFitsDevice(*key)) {
            continue;
        }
        const u64 hash = key->Hash();
        if (!disk_pipelines.insert(hash).second) {
            continue;
        }
        if (!build_at_boot) {
            ++skipped_pipelines;
            continue;
        }
        const auto used_age = used_pipelines.find(hash);
        if (!build_all && used_age != used_pipelines.end() &&
            used_age->second >= AwaitedUsedSessions) {
            older_used.push_back({index, *key, used_age->second});
            continue;
        }
        const bool used = used_pipelines.empty() ? queued_graphics < MaxPipelinesWithoutUsedList
                                                 : used_age != used_pipelines.end();
        const bool spare = !used && build_all && queued_spare < spare_pipelines;
        if (used || spare) {
            queued_spare += spare ? 1 : 0;
            ++queued_graphics;
            boot_graphics.emplace_back(index, *key);
            continue;
        }
        ++skipped_pipelines;
        skipped_graphics.emplace_back(index, *key);
    }

    // Older sessions' used pipelines and the skipped records go to the background prebuild, which
    // holds each built until a draw takes it: as many as the kept limit leaves past the boot
    // builds, the used ones first (most recent session first), the rest left for their first draw.
    // A job reads its record again from the file, except one this boot wrote again (relinked),
    // which isn't there yet (offset 0).
    struct PrebuildRecord {
        GraphicsPipelineCacheKey key;
        u64 record_key;
        u64 offset;
        u64 payload_size;
        std::vector<u8> payload;
    };
    const auto prebuild_record = [&records](size_t index, const GraphicsPipelineCacheKey& key) {
        const CacheV2::LogRecord& record = *records[index];
        return PrebuildRecord{
            .key = key,
            .record_key = record.key,
            .offset = record.offset,
            .payload_size = record.payload.size(),
            .payload = record.offset == 0 ? std::vector<u8>(record.payload.begin(),
                                                            record.payload.end())
                                          : std::vector<u8>{},
        };
    };
    std::ranges::reverse(older_used);
    std::ranges::stable_sort(older_used, {}, &OlderUsed::age);
    const size_t prebuild_limit = PrebuildLimit(kept_pipelines, queued_graphics);
    const size_t older_admitted = std::min(older_used.size(), prebuild_limit);
    const size_t older_left = older_used.size() - older_admitted;
    std::vector<PrebuildRecord> prebuild;
    for (size_t older = 0; older < older_admitted; ++older) {
        prebuild.push_back(prebuild_record(older_used[older].index, older_used[older].key));
    }
    older_used.clear();
    for (const auto& [index, key] :
         NewestFirst(std::move(skipped_graphics), prebuild_limit - older_admitted)) {
        prebuild.push_back(prebuild_record(index, key));
    }

    for (auto& [key, indices] : compute_keys) {
        ++state.total;
        u64 largest_payload = 0;
        u64 payload_bytes = 0;
        for (const size_t index : indices) {
            const u64 size = records[index]->payload.size();
            largest_payload = std::max(largest_payload, size);
            payload_bytes += size;
        }
        jobs.Submit(
            {
                .priority = ShaderJobPriority::Soon,
                .cpu_bytes = TranslationBytes(largest_payload) + payload_bytes,
                .driver_bytes = DriverCompileBytes,
                .cpu = [this, &state, &built_one, &records, &pipeline_record, &unreadable, key,
                        job_indices = std::move(indices), stop_loading,
                        read_properties](VideoCommon::ShaderJobContext& context)
                    -> VideoCommon::ShaderDriverStage {
                    std::vector<CachedComputeTranslation> candidates;
                    candidates.reserve(job_indices.size());
                    for (const size_t index : job_indices) {
                        const CacheV2::LogRecord& record = *records[index];
                        try {
                            candidates.push_back(ReadCachedComputeTranslation(
                                record.payload, pipeline_record(index), key));
                        } catch (const std::ios_base::failure& e) {
                            unreadable(record, e.what());
                        }
                    }
                    ShaderPools pools;
                    std::vector<std::pair<ComputePipelineLookupKey, ComputePipelineCacheEntry>> entries;
                    auto load = RestoreCachedComputeLayouts(
                        key, std::move(candidates), read_properties,
                        [&](const ComputePipelineLookupKey& lookup, FileEnvironment& env,
                            CachedComputeScope scope) {
                            if (context.StopRequested()) {
                                return CachedComputeResult::Cancelled;
                            }
                            pools.ReleaseContents();
                            const bool probe = scope == CachedComputeScope::AnyLayoutOnly;
                            auto entry = CreateComputePipeline(pools, lookup, env,
                                                               state.statistics.get(), false,
                                                               nullptr, probe);
                            if (!entry.pipeline) {
                                return entry.depends_on_local_memory_layout
                                           ? CachedComputeResult::ExactLayout
                                           : CachedComputeResult::Failed;
                            }
                            const bool layout_dependent = scope == CachedComputeScope::ExactLayoutOnly ||
                                                          entry.depends_on_local_memory_layout;
                            entries.emplace_back(TranslatedComputeKey(lookup, layout_dependent),
                                                 std::move(entry));
                            return layout_dependent ? CachedComputeResult::ExactLayout
                                                    : CachedComputeResult::AnyLayout;
                        });
                    std::scoped_lock lock{state.mutex};
                    state.compute_layouts += std::max<size_t>(1, load.layouts);
                    state.incomplete.insert(state.incomplete.end(), load.incomplete.begin(),
                                            load.incomplete.end());
                    state.copies.insert(state.copies.end(), load.copies.begin(), load.copies.end());
                    if (entries.empty()) {
                        built_one();
                        return {};
                    }
                    return [this, &state, &built_one, stop_loading,
                            entries = std::move(entries)]() mutable {
                        for (auto& [lookup, entry] : entries) {
                            if (stop_loading.stop_requested()) {
                                break;
                            }
                            const auto begin = std::chrono::steady_clock::now();
                            entry.pipeline->Build();
                            const auto elapsed = std::chrono::steady_clock::now() - begin;
                            std::scoped_lock driver_lock{state.mutex};
                            state.driver_builds.Add(elapsed);
                            if (CacheBuiltComputePipeline(compute_cache, lookup,
                                                          std::move(entry))) {
                                ++state.compute_built;
                            }
                        }
                        std::scoped_lock driver_lock{state.mutex};
                        built_one();
                    };
                },
            },
            &boot);
    }
    compute_keys.clear();
    for (const auto& [index, key] : boot_graphics) {
        ++state.total;
        const CacheV2::LogRecord& record = *records[index];
        jobs.Submit(
            {
                .priority = ShaderJobPriority::Soon,
                .cpu_bytes = TranslationBytes(record.payload.size()),
                .driver_bytes = DriverCompileBytes,
                .cpu = [this, &state, &built_one, &pipeline_record, &unreadable, &record, index,
                        key](VideoCommon::ShaderJobContext& context)
                    -> VideoCommon::ShaderDriverStage {
                    std::unique_ptr<GraphicsPipeline> pipeline;
                    bool incomplete{};
                    if (!context.StopRequested()) {
                        try {
                            pipeline = TranslateCachedGraphics(record.payload, key,
                                                               state.statistics.get(), incomplete);
                        } catch (const std::ios_base::failure& e) {
                            unreadable(record, e.what());
                        }
                    }
                    if (!pipeline) {
                        std::scoped_lock lock{state.mutex};
                        if (incomplete) {
                            state.incomplete_graphics.emplace_back(key.Hash(),
                                                                   pipeline_record(index));
                        }
                        built_one();
                        return {};
                    }
                    return [this, &state, &built_one, key,
                            pipeline = std::move(pipeline)]() mutable {
                        const auto begin = std::chrono::steady_clock::now();
                        pipeline->Build();
                        const auto elapsed = std::chrono::steady_clock::now() - begin;
                        std::scoped_lock lock{state.mutex};
                        state.driver_builds.Add(elapsed);
                        state.graphics_built += pipeline->Failed() ? 0 : 1;
                        graphics_cache.emplace(key, std::move(pipeline));
                        built_one();
                    };
                },
            },
            &boot);
    }
    boot_graphics.clear();

    const auto add_to_prebuild = [this](PrebuildRecord& record,
                                        VideoCommon::ShaderJobHandle* job = nullptr) {
        const GraphicsPipelineCacheKey key = record.key;
        const u64 cpu_bytes = TranslationBytes(record.payload_size);
        scheduled_prebuild->Add(
            key, cpu_bytes, DriverCompileBytes,
            [this, record = std::move(record)]() mutable {
                if (record.payload.empty()) {
                    auto read = CacheV2::ReadRecordPayload(cache_v2->Writer().File(),
                                                           RecordKind::Graphics, record.record_key,
                                                           record.offset, record.payload_size);
                    if (!read) {
                        return std::unique_ptr<GraphicsPipeline>{};
                    }
                    record.payload = std::move(*read);
                }
                bool incomplete{};
                try {
                    auto pipeline = TranslateCachedGraphics(record.payload, record.key, nullptr,
                                                            incomplete);
                    if (incomplete) {
                        std::scoped_lock lock{incomplete_prebuilds_mutex};
                        incomplete_prebuilds.insert(record.key.Hash());
                    }
                    return pipeline;
                } catch (const std::ios_base::failure&) {
                    return std::unique_ptr<GraphicsPipeline>{};
                }
            },
            job);
    };
    // See PrebuildStartsWithBootBuilds. The older sessions' pipelines come first.
    const bool prebuild_with_boot = PrebuildStartsWithBootBuilds(
        precache, use_vulkan_pipeline_cache && !device.CanReadPipelineCacheDuringBuilds());
    const size_t deferred_pipelines = prebuild.size();
    std::vector<VideoCommon::ShaderJobHandle> older_jobs;
    const auto start_prebuild = [&] {
        for (size_t index = 0; index < prebuild.size(); ++index) {
            VideoCommon::ShaderJobHandle job;
            add_to_prebuild(prebuild[index], index < older_admitted ? &job : nullptr);
            if (job) {
                older_jobs.push_back(std::move(job));
            }
        }
        prebuild.clear();
        if (deferred_pipelines != 0) {
            prebuild_load_begin = load_begin;
        }
    };
    // Loading Shaders goes on while the older sessions' pipelines build, until the load has run
    // OlderUsedPipelinesWait.
    const auto await_older = [&] {
        if (older_jobs.empty()) {
            return;
        }
        size_t older_built = 0;
        while (!stop_loading.stop_requested()) {
            older_built = static_cast<size_t>(std::ranges::count_if(
                older_jobs, [](const VideoCommon::ShaderJobHandle& job) { return job.Ready(); }));
            callback(VideoCore::LoadCallbackStage::Build, state.built + older_built,
                     state.total + older_jobs.size());
            if (older_built == older_jobs.size() ||
                std::chrono::steady_clock::now() - load_begin >= OlderUsedPipelinesWait) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{100});
        }
        LOG_INFO(Render_Vulkan,
                 "Shader cache v2: {} of the {} pipelines only older sessions used built before "
                 "the game started, {:.1f} s into the load; the rest keep building in the "
                 "background",
                 older_built, older_jobs.size(),
                 std::chrono::duration<double>(std::chrono::steady_clock::now() - load_begin)
                     .count());
    };
    if (prebuild_with_boot) {
        start_prebuild();
    }

    LOG_INFO(Render_Vulkan, "Total Pipeline Count: {}", state.total);
    if (kept_pipelines != 0) {
        LOG_INFO(Render_Vulkan,
                 "Unused graphics pipelines are destroyed only past {} built{}", kept_pipelines,
                 build_all ? "; all cached ones are built at boot up to that" : "");
    }
    {
        std::scoped_lock lock{state.mutex};
        state.older_used = older_jobs.size();
        callback(VideoCore::LoadCallbackStage::Build, state.built, state.total + state.older_used);
        state.has_loaded = true;
    }
    boot.Wait();
    if (prebuild_with_boot) {
        await_older();
    }
    {
        const size_t used_sessions = std::min<size_t>(
            static_cast<size_t>(std::ranges::count_if(
                log->parsed.live,
                [](const CacheV2::LogRecord& record) { return record.kind == RecordKind::Used; })),
            MaxUsedPipelineAge(device));
        const std::string chosen =
            used_pipelines.empty() ? fmt::format("no used list: the first {} graphics records",
                                                 MaxPipelinesWithoutUsedList)
                                   : fmt::format("the used list of {} pipelines from {} sessions",
                                                 used_pipelines.size(), used_sessions);
        LOG_INFO(
            Render_Vulkan,
            "Shader cache v2 boot load{}: {:.1f} s, {} of {} compute and {} of {} graphics "
            "pipelines built ({}{}), {} only older sessions used and {} more cached graphics "
            "pipelines skipped at boot, {} admitted for background prebuild (older sessions' "
            "first, then newest first), {} left for their first draw (prebuild limit {}); driver "
            "build times: {}",
            stop_loading.stop_requested() ? " stopped" : "",
            std::chrono::duration<double>(std::chrono::steady_clock::now() - load_begin).count(),
            state.compute_built, state.compute_layouts, state.graphics_built,
            queued_graphics, chosen,
            build_all ? fmt::format(", {} more by build_all_cached_shaders", queued_spare) : "",
            older_admitted + older_left, skipped_pipelines, deferred_pipelines,
            older_left + skipped_pipelines - (deferred_pipelines - older_admitted),
            prebuild_limit, state.driver_builds.Summary());
    }

    std::vector<DuplicateGraphicsRecord> no_duplicates;
    AddIncompleteGraphics(state.incomplete_graphics, no_duplicates, disk_pipelines,
                          state.incomplete);
    // The records the load never chooses go by tombstones, and the log is compacted once a
    // quarter of it is records no load reads: once the prebuild read its records by offset.
    bool compact = false;
    if (!stop_loading.stop_requested()) {
        for (const auto* removed : {&state.incomplete, &state.copies}) {
            for (const VideoCommon::PipelineRecord& record : *removed) {
                const CacheV2::LogRecord& read = *records[record.begin];
                cache_v2->Writer().Append(RecordKind::Tombstone, read.key,
                                          CacheV2::TombstonePayload(read.kind));
            }
        }
        const CacheV2::LogStats& stats = log->parsed.stats;
        compact = stats.dead_bytes != 0 && stats.dead_bytes >= stats.file_size / 4;
    }
    records.clear();
    log.reset();

    // The boot builds have all ended (boot.Wait), and where reading the driver cache during a
    // build crashes the prebuild has not started yet (see PrebuildStartsWithBootBuilds).
    if (use_vulkan_pipeline_cache) {
        SerializeVulkanPipelineCache(vulkan_pipeline_cache_filename, vulkan_pipeline_cache,
                                     CACHE_VERSION);
        size_t size = 0;
        vulkan_pipeline_cache.Read(&size, nullptr);
        last_cache_size.store(size, std::memory_order_relaxed);
        last_flush = std::chrono::steady_clock::now();
    }
    if (state.statistics) {
        state.statistics->Report();
    }
    if (StutterTrace::Enabled()) {
        const auto bytes = [](const std::filesystem::path& path) {
            std::error_code error;
            const auto size = std::filesystem::file_size(path, error);
            return error ? std::uintmax_t{0} : size;
        };
        StutterTrace::SetCacheFile(Common::FS::PathToUTF8String(pipeline_cache_filename));
        StutterTrace::BootMarker(
            "shader_load_end",
            fmt::format("seconds={:.3f} graphics_records={} compute_records={} queued={} skipped={} "
                        "deferred={} older_used={} cache_bytes={} driver_cache_bytes={}",
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - load_begin)
                            .count(),
                        graphics_records, compute_records, state.total, skipped_pipelines,
                        deferred_pipelines, older_admitted + older_left,
                        bytes(pipeline_cache_filename), bytes(vulkan_pipeline_cache_filename)));
    }
    if (precache && !stop_loading.stop_requested()) {
        PrecacheShaders(title_id, stop_loading, callback);
    }
    if (stop_loading.stop_requested()) {
        scheduled_prebuild.reset();
        return;
    }
    if (!prebuild_with_boot) {
        start_prebuild();
        await_older();
    }
    if (compact) {
        scheduled_prebuild->AfterTranslations([this] { cache_v2->Writer().Compact(); });
    }
}

namespace {
/// The precache marker's variant: the build's SPIR-V emission stamp and the settings that change
/// what the driver gets for a precache build. Resolution scaling bakes the scale into the
/// rescaling code of the shaders; the loop safety checks and the bloom fix change the SPIR-V; the
/// debug setting adds a create flag. `persisted`: whether the builds outlive the run, so neither
/// the marker nor the progress of a run whose builds were dropped is taken by one that keeps them.
u64 WarmVariant(bool persisted) {
    const auto& resolution = Settings::values.resolution_info;
    const std::array<u64, 8> inputs{
        VideoCommon::ShaderWarm::EmissionStamp(),
        resolution.active ? 1ULL : 0ULL,
        resolution.up_scale,
        resolution.down_shift,
        Settings::values.disable_shader_loop_safety_checks.GetValue() ? 1ULL : 0ULL,
        Settings::values.fix_bloom_effects.GetValue() ? 1ULL : 0ULL,
        Settings::values.renderer_debug.GetValue() ? 1ULL : 0ULL,
        persisted ? 1ULL : 0ULL,
    };
    return Common::CityHash64(reinterpret_cast<const char*>(inputs.data()), sizeof(inputs));
}
} // Anonymous namespace

void PipelineCache::PrecacheShaders(u64 title_id, std::stop_token stop_loading,
                                    const VideoCore::DiskResourceLoadCallback& callback) {
    namespace ShaderWarm = VideoCommon::ShaderWarm;
    std::vector<PrecacheJob> jobs;
    std::atomic<size_t> no_layout{};
    const std::filesystem::path warm_file = ShaderWarm::ComputeWarmPath(title_id);
    const std::string path = Common::FS::PathToUTF8String(warm_file);
    // The pipelines built here outlive the run only in the driver's own cache or in the Vulkan
    // pipeline cache saved below; progress is recorded and reused only then. Progress kept in the
    // Vulkan pipeline cache is written once that cache is saved, and read only when this boot's
    // cache was read back from the file.
    const bool driver_cache = device.DriverCachesPipelines();
    const bool vulkan_cache = use_vulkan_pipeline_cache && !vulkan_pipeline_cache_filename.empty();
    const bool persisted = driver_cache || vulkan_cache;
    const bool progress_kept = driver_cache || (vulkan_cache && vulkan_pipeline_cache_restored);
    const auto stamp = [&](u64 entries) {
        return ShaderWarm::CurrentWarmStamp(warm_file, entries, device.GetDriverVersion(),
                                            device.GetDeviceID(), CACHE_VERSION,
                                            WarmVariant(persisted));
    };
    // Compute programs of the precache file, unless a matching marker says they were built.
    size_t file_entries = 0;
    bool compute_pending = false;
    std::error_code ec;
    const auto current = stamp(0);
    const auto marker = ShaderWarm::ReadWarmMarker(warm_file);
    // Built by a precache of the same file and driver that was skipped or stopped
    std::unordered_set<u64> built_before;
    std::vector<u64> job_keys;
    // Entries whose exact key the title's cache already holds: the warm hits of earlier play
    size_t in_cache = 0;
    if (!std::filesystem::exists(warm_file, ec)) {
        LOG_INFO(Render_Vulkan, "Shader precache: no precache file at {}", path);
    } else if (current && marker && marker->Matches(*current)) {
        LOG_INFO(Render_Vulkan, "Shader precache: compute programs already done for this driver");
    } else {
        if (current && progress_kept) {
            built_before = ShaderWarm::ReadWarmProgress(warm_file, *current);
        }
        // Read the whole file here (its own reader: the disk cache loader deletes files it rejects).
        try {
            std::ifstream file(warm_file, std::ios::binary | std::ios::ate);
            file.exceptions(std::ifstream::failbit);
            const auto end{file.tellg()};
            file.seekg(0, std::ios::beg);
            std::array<char, 8> magic;
            u32 version{};
            file.read(magic.data(), magic.size())
                .read(reinterpret_cast<char*>(&version), sizeof(version));
            constexpr std::array<char, 8> expected_magic{'y', 'u', 'z', 'u', 'c', 'a', 'c', 'h'};
            // The file holds environments only, which read the same in every compatible version:
            // one from an older version is built again under this one (the marker carries it).
            const auto& compatible = VideoCommon::CompatibleVulkanPipelineCacheVersions;
            if (magic != expected_magic ||
                (version != CACHE_VERSION &&
                 std::ranges::find(compatible, version) == compatible.end())) {
                LOG_WARNING(Render_Vulkan,
                            "Shader precache: {} is a version {} file, not {} or a compatible "
                            "one; pre-compile the game's shaders again",
                            path, version, CACHE_VERSION);
                throw std::runtime_error("wrong version");
            }
            while (file.tellg() != end) {
                u32 num_envs{};
                file.read(reinterpret_cast<char*>(&num_envs), sizeof(num_envs));
                FileEnvironment env;
                env.Deserialize(file, end);
                if (num_envs != 1 || env.ShaderStage() != Shader::Stage::Compute) {
                    LOG_WARNING(Render_Vulkan, "Shader precache: unexpected entry in {}", path);
                    throw std::runtime_error("unexpected entry");
                }
                ComputePipelineCacheKey key;
                file.read(reinterpret_cast<char*>(&key), sizeof(key));
                ++file_entries;
                // Programs already in the disk cache were built above, and those an earlier
                // precache built before it was skipped are in the driver's cache; leave them out.
                const auto lookup = RecordLookupKey(key, env);
                if (FindComputePipeline(compute_cache, lookup) != compute_cache.end()) {
                    ++in_cache;
                    continue;
                }
                // Two layouts of one key are two programs (old progress entries match neither)
                const u64 progress_key{lookup.Hash()};
                if (built_before.contains(progress_key)) {
                    continue;
                }
                job_keys.push_back(progress_key);
                const u64 cpu_bytes = TranslationBytes(env.MemorySize());
                jobs.push_back({
                    .translate = [this, lookup, &no_layout,
                                  env = std::move(env)]() mutable -> Common::UniqueFunction<bool> {
                        static const GuessMissing guess{};
                        env.SetGuessMissing(&guess);
                        ShaderPools pools;
                        auto pipeline =
                            CreateComputePipeline(pools, lookup, env, nullptr, false).pipeline;
                        if (!pipeline) {
                            no_layout += env.LacksLocalMemoryLayout() ? 1 : 0;
                            return {};
                        }
                        return [pipeline = std::move(pipeline)] {
                            pipeline->Build();
                            return pipeline->IsBound();
                        };
                    },
                    .cpu_bytes = cpu_bytes,
                });
            }
            compute_pending = true;
        } catch (const std::exception& e) {
            LOG_WARNING(Render_Vulkan, "Shader precache: reading {} failed: {}", path, e.what());
            jobs.clear();
            job_keys.clear();
            file_entries = 0;
        }
    }
    if (jobs.empty() && !compute_pending) {
        LOG_INFO(Render_Vulkan, "Shader precache: nothing to precache");
        return;
    }

    const auto begin = std::chrono::steady_clock::now();
    const size_t num_threads = GetTotalPipelineWorkers();
    std::vector<u8> built(jobs.size());
    std::atomic<size_t> done{};
    bool skipped = false;
    LOG_INFO(Render_Vulkan,
             "Shader precache: {} of {} compute programs to build on {} threads ({} of the "
             "title's {} cached compute pipelines in the file, {} built by an earlier precache)",
             jobs.size(), file_entries, num_threads, in_cache, compute_cache.size(),
             built_before.size());
    VideoCommon::StutterTrace::BootMarker("precache_begin", fmt::format("jobs={}", jobs.size()));
    if (!jobs.empty()) {
        // Background jobs of the shader workers, each built and destroyed: only the driver's
        // cache keeps it.
        const VideoCommon::ShaderJobBatch batch = shader_jobs->CreateBatch();
        for (size_t index = 0; index < jobs.size(); ++index) {
            shader_jobs->Submit(
                {
                    .priority = VideoCommon::ShaderJobPriority::Background,
                    .cpu_bytes = jobs[index].cpu_bytes,
                    .driver_bytes = DriverCompileBytes,
                    .cpu = [&built, &done, index, translate = std::move(jobs[index].translate)](
                               VideoCommon::ShaderJobContext& context) mutable
                    -> VideoCommon::ShaderDriverStage {
                        Common::UniqueFunction<bool> build;
                        if (!context.StopRequested()) {
                            try {
                                build = translate();
                            } catch (const std::exception& e) {
                                LOG_DEBUG(Render_Vulkan, "Shader precache: {}", e.what());
                            }
                        }
                        translate = {};
                        if (!build) {
                            done.fetch_add(1);
                            return {};
                        }
                        return [&built, &done, index, build = std::move(build)]() mutable {
                            try {
                                built[index] = build();
                            } catch (const std::exception& e) {
                                LOG_DEBUG(Render_Vulkan, "Shader precache: {}", e.what());
                            }
                            done.fetch_add(1);
                        };
                    },
                },
                &batch);
        }
        while (!batch.Idle()) {
            if (stop_loading.stop_requested() || ShaderWarm::TakeSkipWarm()) {
                // The builds not started are dropped; the running ones end first.
                shader_jobs->Cancel(batch);
                skipped = true;
                break;
            }
            if (callback) {
                callback(VideoCore::LoadCallbackStage::Warm, done, jobs.size());
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{100});
        }
        batch.Wait();
    }
    const size_t total_built = static_cast<size_t>(std::count(built.begin(), built.end(), u8{1}));
    if (compute_pending && !skipped) {
        // Programs without a local memory layout count as done: the file records none, so no
        // later precache translates them either.
        if (const auto stamp_done = stamp(file_entries)) {
            ShaderWarm::WriteWarmMarker(warm_file, *stamp_done);
        }
        std::filesystem::remove(ShaderWarm::WarmProgressPath(warm_file), ec);
    }
    std::function<void()> commit_progress;
    if (compute_pending && skipped && current && persisted && total_built != 0 &&
        !stop_loading.stop_requested()) {
        // A closed load saves no Vulkan pipeline cache below.
        for (size_t index = 0; index < jobs.size(); ++index) {
            if (built[index]) {
                built_before.insert(job_keys[index]);
            }
        }
        commit_progress = [warm_file, at = *current, keys = std::move(built_before)] {
            ShaderWarm::WriteWarmProgress(warm_file, at, keys);
        };
        if (!vulkan_cache) {
            commit_progress();
            commit_progress = {};
        }
    }
    if (!stop_loading.stop_requested() && total_built != 0) {
        // Without this, the builds reach the file only at the next boot, game change or clean
        // close, and are lost if the app ends otherwise.
        QueueVulkanPipelineCacheSave(std::move(commit_progress));
    }
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
    LOG_INFO(Render_Vulkan,
             "Shader precache: {}, {} built, {} failed ({} without a local memory layout, left "
             "for their first dispatch), {} not reached, {:.1f} s",
             stop_loading.stop_requested() ? "stopped" : (skipped ? "skipped" : "finished"),
             total_built, done - total_built, no_layout.load(),
             jobs.size() - std::min(jobs.size(), done.load()), seconds);
    VideoCommon::StutterTrace::BootMarker(
        "precache_end", fmt::format("built={} seconds={:.3f}", total_built, seconds));
}

void PipelineCache::QueueVulkanPipelineCacheFlush() {
    if (!use_vulkan_pipeline_cache || vulkan_pipeline_cache_filename.empty() ||
        !device.CanReadPipelineCacheDuringBuilds()) {
        return;
    }
    if (++pipelines_since_flush < VulkanCacheFlushPipelines()) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const auto megabytes = last_cache_size.load(std::memory_order_relaxed) / (1024 * 1024);
    const std::chrono::seconds interval{
        std::max<size_t>(VULKAN_CACHE_FLUSH_MIN_SECONDS, megabytes)};
    if (last_flush.time_since_epoch().count() != 0 && now - last_flush < interval) {
        return;
    }
    if (flush_in_flight.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    pipelines_since_flush = 0;
    last_flush = now;
    serialization_thread.QueueWork([this] {
        SerializeVulkanPipelineCache(vulkan_pipeline_cache_filename, vulkan_pipeline_cache,
                                     CACHE_VERSION);
        size_t size = 0;
        vulkan_pipeline_cache.Read(&size, nullptr);
        last_cache_size.store(size, std::memory_order_relaxed);
        flush_in_flight.store(false, std::memory_order_release);
    });
}

void PipelineCache::QueueVulkanPipelineCacheSave(std::function<void()> after_save) {
    if (!use_vulkan_pipeline_cache || vulkan_pipeline_cache_filename.empty()) {
        return;
    }
    const auto save = [this, after_save = std::move(after_save)] {
        bool whole = false;
        if (!SerializeVulkanPipelineCache(vulkan_pipeline_cache_filename, vulkan_pipeline_cache,
                                          CACHE_VERSION, &whole)) {
            return;
        }
        // What the precache recorded vouches for its builds: only a whole save holds them all.
        if (after_save && whole) {
            after_save();
        }
        size_t size = 0;
        vulkan_pipeline_cache.Read(&size, nullptr);
        last_cache_size.store(size, std::memory_order_relaxed);
        LOG_INFO(Render_Vulkan, "Driver pipeline cache saved after the shader precache, {} bytes",
                 size);
    };
    // Here the precache's builds have ended and the prebuild has not started (see
    // PrebuildStartsWithBootBuilds), so no build runs while this thread reads the cache.
    if (!device.CanReadPipelineCacheDuringBuilds()) {
        save();
        return;
    }
    // Not skipped when a timed flush is in flight: that one may have read the cache before the
    // stage's last builds. The serialization thread runs the two one after the other.
    serialization_thread.QueueWork(save);
}

namespace {
// EDEN_NX2_PIPELINE_DIFF=1: for a new graphics pipeline whose shaders an earlier one uses too,
// log which parts of the fixed state differ from that one (finds state that splits the same
// draws into many pipelines, each translated on the GPU thread).
void ReportNewPipelineKey(const GraphicsPipelineCacheKey& key) {
    static const bool enabled = std::getenv("EDEN_NX2_PIPELINE_DIFF") != nullptr;
    if (!enabled) {
        return;
    }
    static std::mutex mutex;
    std::scoped_lock lock{mutex};
    static std::unordered_map<u64, GraphicsPipelineCacheKey> last_by_shaders;
    static u32 logged{};
    const u64 shaders = Common::CityHash64(reinterpret_cast<const char*>(key.unique_hashes.data()),
                                           sizeof(key.unique_hashes));
    const auto [it, first] = last_by_shaders.try_emplace(shaders, key);
    if (first) {
        return;
    }
    const FixedPipelineState& now = key.state;
    const FixedPipelineState& before = it->second.state;
    std::string diffs;
    if (now.raw1 != before.raw1) diffs += fmt::format(" raw1^{:#x}", now.raw1 ^ before.raw1);
    if (now.raw2 != before.raw2) diffs += fmt::format(" raw2^{:#x}", now.raw2 ^ before.raw2);
    if (now.color_formats != before.color_formats) {
        diffs += fmt::format(" color_formats {:02x} -> {:02x}", fmt::join(before.color_formats, ""),
                             fmt::join(now.color_formats, ""));
    }
    if (now.alpha_test_ref != before.alpha_test_ref) {
        diffs += fmt::format(" alpha_test_ref {:#x} -> {:#x} (func {})", before.alpha_test_ref,
                             now.alpha_test_ref, now.alpha_test_func.Value());
    }
    if (now.point_size != before.point_size) {
        diffs += fmt::format(" point_size {:#x} -> {:#x}", before.point_size, now.point_size);
    }
    if (now.viewport_swizzles != before.viewport_swizzles) diffs += " viewport_swizzles";
    if (now.attribute_types != before.attribute_types) {
        diffs += fmt::format(" attribute_types^{:#x}", now.attribute_types ^ before.attribute_types);
    }
    if (std::memcmp(&now.dynamic_state, &before.dynamic_state, sizeof(now.dynamic_state)) != 0) {
        diffs += " dynamic_state";
    }
    if (now.driver_id != before.driver_id || now.driver_version != before.driver_version) {
        diffs += " driver";
    }
    const size_t size = now.Size();
    if (diffs.empty() && size > offsetof(FixedPipelineState, attachments)) {
        diffs = fmt::format(" past attachments (key size {})", size);
    }
    it->second = key;
    if (logged++ < 400) {
        LOG_INFO(Render_Vulkan, "New pipeline for known shaders {:016x} differs in:{}", shaders,
                 diffs.empty() ? std::string{" nothing in the key prefix"} : diffs);
    }
}

// Without VK_EXT_mesh_shader: logs, once per shader set, what a skipped task/mesh pipeline would
// need from an emulation (task stage, per-primitive outputs, topology, output sizes).
template <typename Programs>
void ReportUnsupportedMeshPipeline(const GraphicsPipelineCacheKey& key, const Programs& programs) {
    static std::mutex mutex;
    static std::unordered_set<u64> seen;
    static u32 with_task{}, per_primitive{}, non_triangle{}, total{};
    u64 shaders{};
    for (const u64 hash : key.unique_hashes) {
        shaders = shaders * 31 + hash;
    }
    std::scoped_lock lock{mutex};
    if (!seen.insert(shaders).second) {
        return;
    }
    const Shader::IR::Program* task{};
    const Shader::IR::Program* mesh{};
    bool has_pixel{};
    for (size_t index = 0; index < programs.size(); ++index) {
        if (key.unique_hashes[index] == 0) {
            continue;
        }
        const auto& program{programs[index]};
        if (program.stage == Shader::Stage::Task) {
            task = &program;
        } else if (program.stage == Shader::Stage::Mesh) {
            mesh = &program;
        } else if (program.stage == Shader::Stage::Fragment) {
            has_pixel = true;
        }
    }
    ++total;
    if (mesh == nullptr) {
        LOG_WARNING(Render_Vulkan, "Mesh emulation survey: pipeline {:016x} without a mesh stage",
                    shaders);
        return;
    }
    const auto& info{mesh->mesh};
    u32 position{}, generic{}, other{};
    std::string others;
    for (const u32 line : info.vertex_lines) {
        const auto attribute{static_cast<Shader::IR::Attribute>(line)};
        if (attribute >= Shader::IR::Attribute::PositionX &&
            attribute <= Shader::IR::Attribute::PositionW) {
            ++position;
        } else if (Shader::IR::IsGeneric(attribute)) {
            ++generic;
        } else {
            ++other;
            others += fmt::format(" {}", line);
        }
    }
    std::string primitive_attributes;
    for (const u32 line : info.primitive_lines) {
        primitive_attributes += fmt::format(" {}", line);
    }
    with_task += task != nullptr;
    per_primitive += !info.primitive_lines.empty();
    non_triangle += info.topology != 4;
    LOG_WARNING(Render_Vulkan,
                "Mesh emulation survey #{}: task={} (payload {} words, wg {}x{}x{}) mesh wg "
                "{}x{}x{} max_vertices={} max_primitives={} topology={} vertex_lines={} "
                "(position {} generic {} other {}:{}) primitive_lines={}:{} pixel={} | totals: "
                "task {} per-primitive {} non-triangle {}",
                total, task != nullptr, info.payload_words, task ? task->workgroup_size[0] : 0,
                task ? task->workgroup_size[1] : 0, task ? task->workgroup_size[2] : 0,
                mesh->workgroup_size[0], mesh->workgroup_size[1], mesh->workgroup_size[2],
                info.max_vertices, info.max_primitives, info.topology, info.vertex_lines.size(),
                position, generic, other, others, info.primitive_lines.size(), primitive_attributes,
                has_pixel, with_task, per_primitive, non_triangle);
}

void LogSkippedPipelineLookup(bool mesh) {
    if (mesh) {
        static std::atomic<u64> mesh_skipped{};
        if ((mesh_skipped.fetch_add(1, std::memory_order_relaxed) & 255) == 0) {
            LOG_INFO(Render_Vulkan, "Async shaders: {} mesh pipeline lookups skipped",
                     mesh_skipped.load(std::memory_order_relaxed));
        }
    }
    static std::atomic<u64> skipped{};
    if ((skipped.fetch_add(1, std::memory_order_relaxed) & 255) == 0) {
        // Counts lookups, not draws: a draw state can look its pipeline up more than once.
        LOG_INFO(Render_Vulkan, "Async shaders: {} pipeline lookups skipped for unbuilt pipelines",
                 skipped.load(std::memory_order_relaxed));
    }
}
} // Anonymous namespace

GraphicsPipeline* PipelineCache::CurrentGraphicsPipelineSlowPath() {
    namespace StutterTrace = VideoCommon::StutterTrace;
    const auto [pair, is_new]{graphics_cache.try_emplace(graphics_key)};
    auto& pipeline{pair->second};
    if (is_new) {
        const bool skip_mesh = scheduled_prebuild && SkipPendingMeshDraw();
        if (skip_mesh) {
            auto prebuilt = scheduled_prebuild->TryTakeReady(graphics_key);
            if (!prebuilt) {
                graphics_cache.erase(pair);
                LogSkippedPipelineLookup(true);
                return nullptr;
            }
            pipeline = std::move(*prebuilt);
        }
        ReportNewPipelineKey(graphics_key);
        if (scheduled_prebuild && !skip_mesh) {
            std::optional<std::chrono::steady_clock::duration> waited;
            pipeline = scheduled_prebuild->Take(graphics_key, &waited);
            if (waited) {
                ReportRuntimePipeline(RuntimeBuild::Prebuild, *waited);
            }
        }
        if (StutterTrace::Enabled()) {
            StutterTrace::CountLookup(pipeline ? StutterTrace::Lookup::GraphicsBackground
                                      : disk_pipelines.contains(graphics_key.Hash())
                                          ? StutterTrace::Lookup::GraphicsRecorded
                                          : StutterTrace::Lookup::GraphicsNew);
        }
        if (!pipeline) {
            const auto keep = evicted_pointer_slots.Take(graphics_key.Hash());
            const bool evicted = evicted_hashes.erase(graphics_key.Hash()) != 0;
            if (auto kept = kept_stages.Take(graphics_key)) {
                const auto begin = std::chrono::steady_clock::now();
                pipeline = RebuildGraphicsPipeline(std::move(*kept));
                ReportRuntimePipeline(RuntimeBuild::Kept, std::chrono::steady_clock::now() - begin);
                ++rebuilt_from_kept;
            } else {
                translated_again += evicted ? 1 : 0;
                pipeline = CreateGraphicsPipeline(keep ? &*keep : nullptr, evicted);
            }
        }
    } else if (StutterTrace::Enabled() && pipeline && !pipeline->WasUsed()) {
        StutterTrace::CountLookup(StutterTrace::Lookup::GraphicsPrebuilt);
    }
    if (!pipeline) {
        return nullptr;
    }
    constexpr auto save_interval = std::chrono::seconds{15};
    if (used_this_session.insert(pipeline.get()).second &&
        std::chrono::steady_clock::now() - used_pipelines_saved > save_interval) {
        SaveUsedPipelines();
    }
    if (current_pipeline) {
        current_pipeline->AddTransition(pipeline.get());
    }
    current_pipeline = pipeline.get();
    current_pipeline->MarkUsed(frame_count);
    return BuiltPipeline(current_pipeline);
}

void PipelineCache::TickFrame(bool allow_evict) {
    ++frame_count;
    native_wait_budget_us =
        static_cast<s64>(Settings::values.native_pipeline_wait_ms.GetValue()) * 1000;
    Nx2Stats::MaybeReport();
    while (!evicted_pipelines.empty() && scheduler.IsFree(evicted_pipelines.front().first)) {
        evicted_pipelines.pop_front();
    }
    while (!retired_compute_pipelines.empty() &&
           scheduler.IsFree(retired_compute_pipelines.front().first) &&
           retired_compute_pipelines.front().second->IsBuildTaskDone()) {
        retired_compute_pipelines.pop_front();
    }
    constexpr u64 EvictCheckFrames = 600;
    if (allow_evict && frame_count % EvictCheckFrames == 0) {
        EvictUnusedPipelines();
    }
    constexpr u64 PrebuildCheckFrames = 60;
    if (prebuild_load_begin && scheduled_prebuild && frame_count % PrebuildCheckFrames == 0) {
        if (const auto outcome = scheduled_prebuild->Finished()) {
            LOG_INFO(Render_Vulkan,
                     "Background prebuild done {:.1f} s after the boot load began: {} built, {} "
                     "failed, {} taken by draws before they finished, {} built ones no draw has "
                     "taken yet; driver build times: {}",
                     std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                                   *prebuild_load_begin)
                         .count(),
                     outcome->built, outcome->failed, outcome->taken_unfinished,
                     outcome->unclaimed, outcome->driver_builds.Summary());
            prebuild_load_begin.reset();
        }
    }
}

void PipelineCache::EvictUnusedPipelines() {
    // Building a pipeline again on MoltenVK means a Metal compile mid-game, far dearer than the
    // rebuild cost below, so none are evicted there.
    if (device.IsMoltenVK() || frame_count <= EvictAfterFrames) {
        return;
    }
    // An evicted pipeline used again is translated again on the GPU thread (~8.5 ms) and built
    // from the driver's pipeline cache (2-3 ms on NVIDIA, a full compile on some AMD drivers), and
    // a place visited again after a few minutes needs hundreds of them at once (OoT: 8,158
    // rebuilt in 80 min, multi-second freezes). So they go only past the kept limit, least
    // recently used first; a prebuilt one no draw has used counts as used at boot.
    const u64 cutoff = frame_count - EvictAfterFrames;
    std::vector<GraphicsPipelineCacheKey> evict;
    if (const size_t kept = KeptPipelines(); kept != 0) {
        const size_t built = static_cast<size_t>(
            std::ranges::count_if(graphics_cache, [](const auto& entry) {
                return entry.second != nullptr && entry.second->IsBuilt();
            }));
        if (built <= kept) {
            return;
        }
        std::vector<GraphicsPipelineCacheKey> keys;
        std::vector<u64> last_uses;
        for (const auto& [key, pipeline] : graphics_cache) {
            if (pipeline != nullptr && pipeline.get() != current_pipeline && pipeline->IsBuilt() &&
                pipeline->LastUse() < cutoff) {
                keys.push_back(key);
                last_uses.push_back(pipeline->WasUsed() ? pipeline->LastUse() : 0);
            }
        }
        for (const size_t index : PipelinesToEvict(last_uses, built, kept)) {
            evict.push_back(keys[index]);
        }
    } else if (!Settings::values.build_all_cached_shaders.GetValue()) {
        size_t kept_prebuilt = 0;
        for (const auto& [key, pipeline] : graphics_cache) {
            if (pipeline == nullptr || pipeline.get() == current_pipeline ||
                !pipeline->IsBuilt() || pipeline->LastUse() >= cutoff) {
                continue;
            }
            if (!pipeline->WasUsed() && kept_prebuilt < MaxUnusedPrebuiltPipelines) {
                ++kept_prebuilt;
                continue;
            }
            evict.push_back(key);
        }
    }
    if (evict.empty()) {
        return;
    }
    const u64 tick = scheduler.CurrentTick();
    for (const GraphicsPipelineCacheKey& key : evict) {
        const auto it = graphics_cache.find(key);
        if (used_this_session.erase(it->second.get()) != 0) {
            used_and_evicted.insert(it->first.Hash());
        }
        evicted_hashes.insert(it->first.Hash());
        evicted_pointer_slots.Remember(it->first.Hash(), it->second->MappedPointers());
        // nx2 shaderwarm: a library pipeline's stages are library SPIR-V (a set per stage), which
        // RebuildGraphicsPipeline can't build as one pipeline: it is translated again instead.
        if (!it->second->IsLibraryPipeline()) {
            KeptGraphicsStages kept = it->second->TakeKeptStages();
            const u64 bytes = kept.Bytes();
            kept_stages.Add(it->first, std::move(kept), bytes);
        }
        evicted_pipelines.emplace_back(tick, std::move(it->second));
        graphics_cache.erase(it);
    }
    for (auto& [key, pipeline] : graphics_cache) {
        if (pipeline) {
            pipeline->ClearTransitions();
        }
    }
    LOG_INFO(Render_Vulkan,
             "Evicted {} graphics pipelines unused for {} frames, {} left; {} evicted ones kept "
             "for a rebuild ({} KiB), {} rebuilt from them and {} translated again since the last",
             evict.size(), EvictAfterFrames, graphics_cache.size(), kept_stages.Size(),
             kept_stages.Bytes() >> 10, rebuilt_from_kept, translated_again);
    rebuilt_from_kept = 0;
    translated_again = 0;
}

NativePendingMode PipelineCache::NativeMode() const {
    // EDEN_NX2_ASYNC_DISCARD=1: skip native work whose pipeline is still building instead of
    // waiting for it (experimental; the draw may be missing for a frame or more).
    /// Reads EDEN_NX2_ASYNC_DISCARD once and logs when it is on.
    static const bool discard_native = [] {
        const char* value = std::getenv("EDEN_NX2_ASYNC_DISCARD");
        const bool enabled = value != nullptr && value[0] == '1';
        if (enabled) {
            LOG_INFO(Render_Vulkan, "EDEN_NX2_ASYNC_DISCARD: native draws skip unbuilt pipelines");
        }
        return enabled;
    }();
    // The environment variable wins over the setting; the setting is read per call.
    if (discard_native) {
        return NativePendingMode::Skip;
    }
    switch (Settings::values.native_async_draws.GetValue()) {
    case Settings::NativeAsyncDraws::Bounded:
        return NativePendingMode::Bounded;
    case Settings::NativeAsyncDraws::Skip:
        return NativePendingMode::Skip;
    default:
        return NativePendingMode::Wait;
    }
}

void PipelineCache::LogBoundedWaits() {
    static auto window = std::chrono::steady_clock::now();
    if (std::chrono::steady_clock::now() - window <= std::chrono::seconds{10}) {
        return;
    }
    LOG_INFO(Render_Vulkan,
             "Bounded pipeline wait: {:.1f} ms spent in the last 10 s (budget {} ms per frame)",
             static_cast<double>(native_wait_used_us) / 1000.0,
             Settings::values.native_pipeline_wait_ms.GetValue());
    native_wait_used_us = 0;
    window = std::chrono::steady_clock::now();
}

bool PipelineCache::SkipPendingMeshDraw() const {
    return use_asynchronous_shaders && Settings::values.skip_unbuilt_mesh_draws.GetValue() &&
           maxwell3d->GetNativeMacroEngine().native_turing && maxwell3d->regs.IsMeshEnabled();
}

/// Returns `pipeline` when it is built or the current draw must wait for it, and nullptr when the
/// draw may be skipped while it builds. Each nullptr returned for an unbuilt pipeline is counted
/// for the log.
GraphicsPipeline* PipelineCache::BuiltPipeline(GraphicsPipeline* pipeline) noexcept {
    if (pipeline->IsBuilt()) {
        return pipeline;
    }
    if (!use_asynchronous_shaders) {
        return pipeline;
    }
    if (SkipPendingMeshDraw()) {
        LogSkippedPipelineLookup(true);
        return nullptr;
    }
    const auto& draw_state = maxwell3d->draw_manager.draw_state;
    const bool native = maxwell3d->GetNativeMacroEngine().native_turing;
    const NativePendingMode mode = native ? NativeMode() : NativePendingMode::Wait;
    const auto& regs = maxwell3d->regs;
    const bool mesh = regs.IsMeshEnabled();
    if (native && mesh && mode != NativePendingMode::Wait) {
        const bool emulated_mesh = pipeline->IsEmulatedMesh();
        const bool writes_storage = pipeline->WritesStorage();
        const bool counts_samples = regs.zpass_pixel_count_enable != 0;
        if (!NativeMeshAllowsSkip(emulated_mesh, writes_storage, counts_samples)) {
            if (!emulated_mesh) {
                static std::atomic<u32> logged{};
                if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
                    LOG_INFO(Render_Vulkan,
                             "Mesh pipeline {:016x} is still building and {}: its draw waits",
                             pipeline->Key().Hash(),
                             writes_storage ? "writes storage" : "the Z-pass counter is on");
                }
            }
            return pipeline;
        }
    }
    // A native draw counts as depth-tested only when every render target it writes color into
    // was first written in an earlier frame, which the title redraws every frame: Mario Kart World
    // bakes terrain once with depth-tested draws (b7980efd7), and a bound depth buffer alone
    // doesn't test (Eglantine #874).
    const auto writes_color = [&regs](u32 rt_index) {
        return rt_index < Maxwell::NumRenderTargets &&
               regs.rt[rt_index].format != Tegra::RenderTargetFormat::NONE &&
               regs.color_mask[regs.color_mask_common ? 0 : rt_index].raw != 0;
    };
    const bool depth_tested =
        native
            ? mode != NativePendingMode::Wait && regs.zeta_enable != 0 &&
                  regs.depth_test_enable != 0 &&
                  ColorWritesHaveHistory(
                      std::min<u32>(regs.rt_control.count,
                                    static_cast<u32>(Maxwell::NumRenderTargets)),
                      [&regs](u32 i) { return regs.rt_control.Map(i); }, writes_color,
                      [this](u32 rt_index) {
                          if (!VideoCommon::GpuSplit::LendsToRender()) {
                              return texture_cache.ColorTargetWrittenBeforeThisFrame(rt_index);
                          }
                          // An unlent draw's lookup asks GPURender's texture cache.
                          auto& split = VideoCommon::GpuSplit::Get();
                          split.NoteLookupLend();
                          bool written{};
                          split.LendRender([&] {
                              written = texture_cache.ColorTargetWrittenBeforeThisFrame(rt_index);
                          });
                          return written;
                      })
            : regs.zeta_enable != 0;
    // Native draws are judged by the heuristic only when a mode other than Wait is chosen.
    const bool can_discard = CanDiscardPendingDraw(
        native, depth_tested, draw_state.draw_element_count, draw_state.draw_element_count,
        native && mode != NativePendingMode::Wait);
    bool discard = can_discard;
    if (native) {
        switch (DecideNativePending(mode, can_discard, native_wait_budget_us)) {
        case NativeDrawAction::Wait:
            discard = false;
            break;
        case NativeDrawAction::Skip:
            discard = true;
            break;
        case NativeDrawAction::WaitTimed: {
            const bool built =
                WaitWithinBudget(native_wait_budget_us, native_wait_used_us,
                                 [&](std::chrono::microseconds timeout) {
                                     return pipeline->WaitBuilt(timeout);
                                 });
            LogBoundedWaits();
            if (built) {
                return pipeline;
            }
            discard = true;
            break;
        }
        }
    }
    if (discard) {
        if (Nx2Stats::Enabled()) { // nx2 shaderwarm: EDEN_NX2_PIPELINE_STATS
            Nx2Stats::Get().async_skipped_draws.fetch_add(1, std::memory_order_relaxed);
        }
        LogSkippedPipelineLookup(mesh);
        return nullptr;
    }
    return pipeline;
}

bool PipelineCache::SkipUnbuiltDispatch(ComputePipeline& pipeline, bool outputs_hold_gpu_data) {
    if (!use_asynchronous_shaders) {
        return false;
    }
    const NativePendingMode mode = NativeMode();
    switch (DecideNativePending(mode, outputs_hold_gpu_data, native_wait_budget_us)) {
    case NativeDrawAction::Wait:
        if (mode != NativePendingMode::Wait && pipeline.FirstWaitForBuild()) {
            LOG_INFO(Render_Vulkan,
                     "Compute pipeline {:016x} is still building: its dispatch waits, its outputs "
                     "hold no earlier shader results",
                     pipeline.ShaderHash());
        }
        return false;
    case NativeDrawAction::WaitTimed: {
        const bool built = WaitWithinBudget(native_wait_budget_us, native_wait_used_us,
                                            [&](std::chrono::microseconds timeout) {
                                                return pipeline.WaitBuilt(timeout);
                                            });
        LogBoundedWaits();
        if (built) {
            return false;
        }
        break;
    }
    case NativeDrawAction::Skip:
        break;
    }
    static std::atomic<u64> skipped{};
    if ((skipped.fetch_add(1, std::memory_order_relaxed) & 255) == 0) {
        LOG_INFO(Render_Vulkan, "Async shaders: {} compute dispatches skipped for unbuilt pipelines",
                 skipped.load(std::memory_order_relaxed));
    }
    return true;
}

std::unique_ptr<GraphicsPipeline> PipelineCache::RebuildGraphicsPipeline(KeptGraphicsStages kept) {
    std::array<const Shader::Info*, Maxwell::MaxShaderStage> infos{};
    for (size_t stage = 0; stage < infos.size(); ++stage) {
        infos[stage] = kept.infos[stage].get();
    }
    const u64 bytes = kept.Bytes();
    auto emit = [spirv = std::move(kept.spirv)] {
        std::array<std::vector<u32>, Maxwell::MaxShaderStage> code;
        for (size_t stage = 0; stage < code.size(); ++stage) {
            if (spirv[stage].empty()) {
                continue;
            }
            const std::vector<u8> data = Common::Compression::DecompressDataZSTD(spirv[stage]);
            code[stage].resize(data.size() / sizeof(u32));
            std::memcpy(code[stage].data(), data.data(), code[stage].size() * sizeof(u32));
        }
        return code;
    };
    auto pipeline = std::make_unique<GraphicsPipeline>(
        scheduler, buffer_cache, texture_cache, vulkan_pipeline_cache, pipeline_binaries.get(),
        &shader_notify, device, descriptor_pool, guest_descriptor_queue, descriptor_buffer_ring,
        BuildQueue(true, bytes), fragment_library_workers.get(), nullptr, render_pass_cache,
        graphics_key,
        std::array<std::vector<u32>, Maxwell::MaxShaderStage>{}, infos, std::move(emit), nullptr,
        std::move(kept.mesh_emulation));
    pipeline->SetMappedPointers(std::move(kept.mapped_pointers));
    return pipeline;
}

std::unique_ptr<GraphicsPipeline> PipelineCache::CreateGraphicsPipeline(
    ShaderPools& pools, const GraphicsPipelineCacheKey& key,
    std::span<Shader::Environment* const> envs, PipelineStatistics* statistics,
    bool build_in_parallel, std::shared_ptr<ShaderPools> emit_pools,
    ParallelTranslation* parallel) try {
    auto hash = key.Hash();
    LOG_DEBUG(Render_Vulkan, "{:#016x}", hash);
    auto& times = Nx2Stats::build_times;
    times = {};
    auto phase_begin = Nx2Stats::Clock::now();
    // Declared before the programs, whose IR they hold
    std::vector<std::shared_ptr<ShaderPools>> stage_pools;
    SCOPE_EXIT {
        for (std::shared_ptr<ShaderPools>& stage : stage_pools) {
            ReturnPools(std::move(stage));
        }
    };
    std::vector<VideoCommon::StageTranslation> translations;
    std::array<VideoCommon::StageTranslation*, Maxwell::MaxShaderProgram> translated{};
    if (parallel) {
        translations.reserve(envs.size());
        size_t stage_env{};
        for (size_t index = 0; index < Maxwell::MaxShaderProgram; ++index) {
            if (key.unique_hashes[index] == 0) {
                continue;
            }
            Shader::Environment& env{*envs[stage_env++]};
            if (index == static_cast<size_t>(Maxwell::ShaderType::Geometry) &&
                !device.IsGeometryShaderSupported() && env.IsNativeProgram()) {
                continue; // The pipeline is skipped below before this stage is needed
            }
            // nx2 shaderwarm: a stage the per-stage cache serves (vulkan_ir.bin) or learns
            // (EDEN_NX2_IR_LEARN logs the environment's queries during the translation) stays on
            // this thread, in the loop below.
            if (Nx2CacheableStage(index, env, key.unique_hashes[0] != 0)) {
                continue;
            }
            translations.push_back({
                .env = &env,
                .pools = stage_pools.emplace_back(TakeSparePools()).get(),
                .cfg_offset = static_cast<u32>(env.StartAddress() + sizeof(Shader::ProgramHeader)),
                .exits_to_dispatcher = index == 0,
            });
            translated[index] = &translations.back();
        }
        const auto begin = std::chrono::steady_clock::now();
        if (!translations.empty()) {
            VideoCommon::TranslateStages(*shader_jobs, translations, host_info);
        }
        parallel->wait += std::chrono::steady_clock::now() - begin;
        for (const VideoCommon::StageTranslation& translation : translations) {
            parallel->stages += translation.time;
        }
        parallel->count = translations.size();
    }
    size_t env_index{0};
    std::array<Shader::IR::Program, Maxwell::MaxShaderProgram> programs;
    const bool uses_vertex_a{key.unique_hashes[0] != 0};
    const bool uses_vertex_b{key.unique_hashes[1] != 0};

    // Layer passthrough generation for devices without VK_EXT_shader_viewport_index_layer
    Shader::IR::Program* layer_source_program{};
    bool all_native = true;
    bool mesh_unsupported{};

    for (size_t index = 0; index < Maxwell::MaxShaderProgram; ++index) {
        const bool is_emulated_stage = layer_source_program != nullptr &&
                                       index == static_cast<u32>(Maxwell::ShaderType::Geometry);
        if (key.unique_hashes[index] == 0 && is_emulated_stage) {
            auto topology = MaxwellToOutputTopology(key.state.topology);
            programs[index] = GenerateGeometryPassthrough(pools.inst, pools.block, host_info,
                                                          *layer_source_program, topology);
            continue;
        }
        if (key.unique_hashes[index] == 0) {
            continue;
        }
        Shader::Environment& env{*envs[env_index]};
        ++env_index;
        if (index == static_cast<size_t>(Maxwell::ShaderType::Geometry) &&
            !device.IsGeometryShaderSupported() && env.IsNativeProgram()) {
            // A native (Switch 2) geometry program on a device without geometry shaders: the
            // pipeline cannot run it, so its draws are skipped.
            static std::atomic<bool> logged{};
            if (!logged.exchange(true)) {
                LOG_WARNING(Render_Vulkan, "Skipping native geometry shader pipelines: the device has no geometry shaders");
            }
            return nullptr;
        }
        all_native = all_native && env.IsNativeProgram();
        // Without VK_EXT_mesh_shader the driver cannot build a task/mesh pipeline; the draw is
        // skipped (see the pipeline check in the rasterizer). The stages are still translated
        // so the skipped pipeline's needs can be reported below.
        if ((env.ShaderStage() == Shader::Stage::Task ||
             env.ShaderStage() == Shader::Stage::Mesh) &&
            !device.IsExtMeshShaderSupported()) {
            static std::atomic<bool> logged{};
            if (!logged.exchange(true, std::memory_order_relaxed)) {
                LOG_WARNING(Render_Vulkan,
                            "{} has no VK_EXT_mesh_shader: pipelines with task/mesh shaders are "
                            "skipped, so the geometry they draw (such as foliage and props) will "
                            "be missing",
                            device.GetModelName());
            }
            mesh_unsupported = true;
        }

        const auto translate = [&] {
            if (translated[index]) {
                return translated[index]->Take();
            }
            const u32 cfg_offset{
                static_cast<u32>(env.StartAddress() + sizeof(Shader::ProgramHeader))};
            Shader::Maxwell::Flow::CFG cfg(env, pools.flow_block, cfg_offset, index == 0);
            return TranslateProgram(pools.inst, pools.block, env, cfg, host_info);
        };
        // nx2 shaderwarm: the stage's translation from the per-stage cache (vk_shaderwarm.cpp).
        const bool cacheable_stage{Nx2CacheableStage(index, env, uses_vertex_a)};
        if (cacheable_stage && Nx2TryCachedStage(pools, key, index, env, programs[index])) {
            ++times.cached_stages;
        } else if (!uses_vertex_a || index != 1) {
            // Normal path
            const bool learn{cacheable_stage && Nx2LearnArm(env)}; // nx2 shaderwarm
            programs[index] = translate();
            if (learn) {
                Nx2LearnTranslation(Nx2StageRecordHash(key, index, env), env, programs[index]);
            }
            if (cacheable_stage) {
                ++times.translated_stages;
            }
        } else {
            // VertexB path when VertexA is present.
            auto& program_va{programs[0]};
            auto program_vb{translate()};
            programs[index] = MergeDualVertexPrograms(program_va, program_vb, env, host_info);
            // Each half fit its texture arrays to the stage limits on its own; joined, they are
            // one stage.
            Shader::Optimization::LimitSampledTextureArrays(programs[index], host_info);
        }

        if (device.GetDriverID() != VK_DRIVER_ID_NVIDIA_PROPRIETARY && Shader::Optimization::HasBrokenPattern(programs[index])) {
            LOG_WARNING(Render_Vulkan, "0x{:016x}: Skipping shader with known issues", key.unique_hashes[index]);
            return nullptr;
        }

        if (Settings::values.dump_guest_shaders) {
            env.Dump(hash, key.unique_hashes[index]);
        }

        if (programs[index].info.requires_layer_emulation) {
            layer_source_program = &programs[index];
        }
    }
    {
        // Fit the set before mesh fallback chooses its auxiliary buffer bindings: cutting arrays
        // can merge descriptors, so both their element counts and their binding counts can change.
        std::array<Shader::IR::Program*, Maxwell::MaxShaderProgram> stages{};
        size_t num_stages{};
        for (size_t index = uses_vertex_a && uses_vertex_b ? 1 : 0;
             index < Maxwell::MaxShaderProgram; ++index) {
            const bool is_emulated_stage = layer_source_program != nullptr &&
                                           index == static_cast<u32>(Maxwell::ShaderType::Geometry);
            if (key.unique_hashes[index] != 0 || is_emulated_stage) {
                stages[num_stages++] = &programs[index];
            }
        }
        Shader::Optimization::LimitPipelineSampledTextureArrays(
            std::span{stages.data(), num_stages}, host_info);
    }
    // Mesh emulation without VK_EXT_mesh_shader (prototype): a mesh program, after an optional
    // task program, before a pixel program only.
    std::optional<MeshEmulationSetup> mesh_emulation;
    size_t mesh_index{};
    if (mesh_unsupported) {
        ReportUnsupportedMeshPipeline(key, programs);
        const bool has_task{key.unique_hashes[1] != 0 &&
                            programs[1].stage == Shader::Stage::Task};
        for (size_t index = 1; index < Maxwell::MaxShaderProgram; ++index) {
            if (key.unique_hashes[index] != 0 && programs[index].stage == Shader::Stage::Mesh) {
                mesh_index = index;
                break;
            }
        }
        bool eligible{mesh_index != 0 && (mesh_index == 1 || has_task) &&
                      layer_source_program == nullptr};
        const Shader::IR::Program& mesh{programs[mesh_index]};
        // Points (0), lines (1) and triangles (4).
        const u32 topology{mesh.mesh.topology};
        eligible = eligible && (topology == 0 || topology == 1 || topology == 4) &&
                   !mesh.mesh.vertex_lines.empty() && mesh.mesh.max_vertices != 0 &&
                   mesh.mesh.max_primitives != 0;
        for (size_t index = 1; index < Maxwell::MaxShaderProgram && eligible; ++index) {
            const bool emulated{index == mesh_index || (has_task && index == 1)};
            eligible = emulated || key.unique_hashes[index] == 0 ||
                       programs[index].stage == Shader::Stage::Fragment;
        }
        if (!eligible) {
            return nullptr;
        }
        // Per-primitive outputs reach the pixel program flat through the vertex shader. A vertex
        // shader writes Layer and ViewportIndex only with VK_EXT_shader_viewport_index_layer, and
        // PrimitiveId goes through a generic location nothing else uses.
        std::bitset<Shader::IR::NUM_GENERICS> vertex_generics, primitive_generics;
        for (const u32 line : mesh.mesh.vertex_lines) {
            const auto attribute{static_cast<Shader::IR::Attribute>(line)};
            if (Shader::IR::IsGeneric(attribute)) {
                vertex_generics.set(Shader::IR::GenericAttributeIndex(attribute));
            }
        }
        bool writes_primitive_id{};
        const char* primitive_reason{};
        for (const u32 line : mesh.mesh.primitive_lines) {
            const auto attribute{static_cast<Shader::IR::Attribute>(line)};
            if (Shader::IR::IsGeneric(attribute)) {
                primitive_generics.set(Shader::IR::GenericAttributeIndex(attribute));
            } else if (attribute == Shader::IR::Attribute::PrimitiveId) {
                writes_primitive_id = true;
            } else if ((attribute == Shader::IR::Attribute::Layer ||
                        attribute == Shader::IR::Attribute::ViewportIndex) &&
                       !profile.support_viewport_index_layer_non_geometry) {
                primitive_reason =
                    "Layer or ViewportIndex without VK_EXT_shader_viewport_index_layer";
            }
        }
        if ((vertex_generics & primitive_generics).any()) {
            primitive_reason = "a generic written both per vertex and per primitive";
        }
        const size_t pixel_index{static_cast<size_t>(Maxwell::ShaderType::Pixel)};
        const Shader::Info* const pixel{
            key.unique_hashes[pixel_index] != 0 ? &programs[pixel_index].info : nullptr};
        u32 primitive_id_location{~0U};
        if (writes_primitive_id && pixel && pixel->loads[Shader::IR::Attribute::PrimitiveId]) {
            const auto used{vertex_generics | primitive_generics};
            for (u32 index = 0; index < Shader::IR::NUM_GENERICS && !pixel->loads.Legacy();
                 ++index) {
                if (!used[index] && !pixel->loads.Generic(index)) {
                    primitive_id_location = index;
                    break;
                }
            }
            if (primitive_id_location == ~0U) {
                primitive_reason = "no free generic location for PrimitiveId";
            }
        }
        if (primitive_reason) {
            LOG_WARNING(Render_Vulkan, "Mesh emulation skipped for pipeline {:016x}: {}", hash,
                        primitive_reason);
            return nullptr;
        }
        // Task and mesh share the compute stage, including the fallback's storage buffers.
        // Shrink their arrays before counting resources and assigning auxiliary bindings.
        std::array<Shader::IR::Program*, 2> compute_programs{&programs[mesh_index], &programs[1]};
        Shader::Optimization::LimitSharedStageSampledTextureArrays(
            std::span{compute_programs.data(), has_task ? size_t{2} : size_t{1}}, host_info,
            has_task ? 4U : 1U);
        // Descriptor arrays occupy one binding, just as in DefineTextures and the layout builder.
        u32 output_binding{};
        u32 compute_storage_buffers{has_task ? 4U : 1U};
        u32 compute_sampled_images{};
        u32 compute_samplers{};
        u32 compute_resources{compute_storage_buffers};
        for (size_t index = 1; index < Maxwell::MaxShaderProgram; ++index) {
            if (key.unique_hashes[index] == 0) {
                continue;
            }
            const Shader::Info& info{programs[index].info};
            const bool emulated{index == mesh_index || (has_task && index == 1)};
            const auto add = [&](const auto& descriptors, u32* category) {
                const u32 count{Shader::NumDescriptors(descriptors)};
                output_binding += static_cast<u32>(descriptors.size());
                if (emulated) {
                    compute_resources += count;
                    if (category) {
                        *category += count;
                    }
                }
            };
            add(info.constant_buffer_descriptors, nullptr);
            add(info.storage_buffers_descriptors, &compute_storage_buffers);
            add(info.texture_buffer_descriptors, &compute_sampled_images);
            add(info.image_buffer_descriptors, nullptr);
            add(info.texture_descriptors, &compute_sampled_images);
            add(info.image_descriptors, nullptr);
            if (emulated) {
                compute_samplers += Shader::NumDescriptors(info.texture_descriptors);
            }
        }
        if (compute_storage_buffers > device.GetMaxPerStageDescriptorStorageBuffers() ||
            compute_sampled_images > host_info.max_per_stage_descriptor_sampled_images ||
            compute_samplers > host_info.max_per_stage_descriptor_samplers ||
            compute_resources > host_info.max_per_stage_resources) {
            LOG_WARNING(
                Render_Vulkan,
                "Mesh emulation skipped: {} storage buffers, {} sampled images, {} samplers "
                "and {} resources exceed the compute stage limits",
                compute_storage_buffers, compute_sampled_images, compute_samplers,
                compute_resources);
            return nullptr;
        }
        mesh_emulation.emplace();
        mesh_emulation->output_binding = output_binding;
        mesh_emulation->primitive_id_location = primitive_id_location;
        mesh_emulation->primitive_id_base = !has_task && !writes_primitive_id && pixel &&
                                            pixel->loads[Shader::IR::Attribute::PrimitiveId];
        if (has_task) {
            // After the output: the task payload, offset and argument buffers.
            mesh_emulation->has_task = true;
            mesh_emulation->mesh_stage = static_cast<u32>(mesh_index - 1);
            mesh_emulation->payload_stride = (std::max)(programs[1].mesh.payload_words, 2U);
            mesh_emulation->payload_binding = output_binding + 1;
            mesh_emulation->offsets_binding = output_binding + 2;
            mesh_emulation->args_binding = output_binding + 3;
            mesh_emulation->distribution_spirv =
                Shader::Backend::SPIRV::EmitMeshEmulationDistribution(profile);
        }
        mesh_emulation->block_words = Shader::Backend::SPIRV::MeshEmulationBlockWords(mesh.mesh);
        mesh_emulation->max_primitives = mesh.mesh.max_primitives;
        mesh_emulation->primitive_vertices = mesh.mesh.PrimitiveVertices();
        mesh_emulation->max_vertices = mesh.mesh.max_vertices;
        mesh_emulation->vertex_lines = static_cast<u32>(mesh.mesh.vertex_lines.size());
        for (u32 line = 0; line < mesh.mesh.vertex_lines.size(); ++line) {
            const u32 attribute{mesh.mesh.vertex_lines[line]};
            const u32 position_x{static_cast<u32>(Shader::IR::Attribute::PositionX)};
            if (attribute >= position_x && attribute < position_x + 4) {
                mesh_emulation->position_lines[attribute - position_x] = line;
            }
        }
        static std::atomic<u32> emulated{};
        if (const u32 count{++emulated}; count <= 64) {
            // The input region addresses the mesh program reads (0 is its workgroup index).
            std::string reads;
            for (const Shader::IR::Block* block : mesh.blocks) {
                for (const Shader::IR::Inst& inst : block->Instructions()) {
                    if (inst.GetOpcode() != Shader::IR::Opcode::IsbeRead) {
                        continue;
                    }
                    const Shader::IR::Value address{inst.Arg(0)};
                    reads += address.IsImmediate() ? fmt::format(" {:#x}", address.U32())
                                                   : std::string{" dynamic"};
                }
            }
            LOG_INFO(Render_Vulkan,
                     "Mesh emulation #{}: pipeline {:016x}, {} vertices x {} lines, {} triangles "
                     "per workgroup, output binding {}, task {} (payload {} words), input "
                     "reads:{}",
                     count, hash, mesh.mesh.max_vertices, mesh.mesh.vertex_lines.size(),
                     mesh.mesh.max_primitives, output_binding, has_task,
                     mesh_emulation->payload_stride, reads.empty() ? " none" : reads);
        }
    }
    // A tessellation pipeline the driver would refuse is skipped like a missing mesh pipeline:
    // the draw is dropped (see the pipeline check in the rasterizer) instead of failing the build.
    {
        const Shader::IR::Program* control{};
        const Shader::IR::Program* evaluation{};
        for (size_t index = 0; index < Maxwell::MaxShaderProgram; ++index) {
            if (key.unique_hashes[index] == 0) {
                continue;
            }
            if (programs[index].stage == Shader::Stage::TessellationControl) {
                control = &programs[index];
            } else if (programs[index].stage == Shader::Stage::TessellationEval) {
                evaluation = &programs[index];
            }
        }
        if (control != nullptr || evaluation != nullptr) {
            const u32 max_patch_size = device.GetMaxTessellationPatchSize();
            const char* reason = nullptr;
            if (!device.IsTessellationSupported()) {
                reason = "the device has no tessellation shaders";
            } else if (control == nullptr || evaluation == nullptr) {
                reason = "it has only one of the control and evaluation stages";
            } else if (control->invocations == 0 || control->invocations > max_patch_size) {
                reason = "the control shader's output vertex count is out of range";
            }
            if (reason != nullptr) {
                LOG_WARNING(Render_Vulkan,
                            "Skipping tessellation pipeline: {} (tcs={} tes={}, tcs output "
                            "vertices {}, patch control points {}, device max patch size {})",
                            reason, control != nullptr, evaluation != nullptr,
                            control != nullptr ? control->invocations : 0,
                            key.state.patch_control_points_minus_one.Value() + 1, max_patch_size);
                return nullptr;
            }
        }
    }
    // Each stage stays within the limit on its own; together they share one descriptor set.
    if (const u32 set_limit = host_info.max_descriptor_set_storage_buffers; set_limit != 0) {
        size_t storage_buffers{};
        for (size_t index = uses_vertex_a && uses_vertex_b ? 1 : 0;
             index < Maxwell::MaxShaderProgram; ++index) {
            if (key.unique_hashes[index] != 0) {
                storage_buffers +=
                    Shader::NumDescriptors(programs[index].info.storage_buffers_descriptors);
            }
        }
        // The fallback binds its output buffer (and, for task draws, payload,
        // offsets and indirect arguments) into the same descriptor set.
        const size_t auxiliary_buffers{
            mesh_emulation ? (mesh_emulation->has_task ? 4U : 1U) : 0U};
        if (!FitsStorageBufferSetLimit(storage_buffers, auxiliary_buffers, set_limit)) {
            throw Shader::NotImplementedException(
                "Binding {} storage buffers ({} for mesh fallback) to a descriptor set limited to {}",
                storage_buffers + auxiliary_buffers, auxiliary_buffers, set_limit);
        }
    }
    std::array<const Shader::Info*, Maxwell::MaxShaderStage> infos{};
    std::array<std::vector<u32>, Maxwell::MaxShaderStage> stage_spirv;
    std::array<std::optional<Shader::RuntimeInfo>, Maxwell::MaxShaderStage> deferred_runtime_infos;
    std::array<std::vector<u32>, Maxwell::MaxShaderStage> reference_spirv;
    times.translate = Nx2Stats::Clock::now() - phase_begin;
    phase_begin = Nx2Stats::Clock::now();

    const Shader::IR::Program* previous_stage{};
    Shader::Backend::Bindings binding;
    const char* const gpl_ineligible =
        device.IsGplEnabled()
            ? Nx2::GplIneligible(device, key, programs, layer_source_program != nullptr, all_native)
            : "off";
    const bool use_gpl = gpl_ineligible == nullptr;
    // A native pipeline's SPIR-V emission is deferred to the build's job, within the queued IR
    // budget; library pipelines emit their per-stage SPIR-V here (nx2 shaderwarm: the library
    // state is keyed by it).
    u64 deferred_ir_bytes = 0;
    std::unique_ptr<QueuedIrBudget::Reservation> ir_reservation;
    if (emit_pools && !use_gpl) {
        deferred_ir_bytes = IrBytes(programs);
        ir_reservation = queued_ir.TryReserve(deferred_ir_bytes);
    }
    const bool defer_emission = ir_reservation != nullptr;
    Nx2CountMonolithic(key, gpl_ineligible); // nx2 shaderwarm: EDEN_NX2_PIPELINE_STATS
    std::array<std::vector<u32>, 2> gpl_code;
    for (size_t index = uses_vertex_a && uses_vertex_b ? 1 : 0; index < Maxwell::MaxShaderProgram;
         ++index) {
        const bool is_emulated_stage = layer_source_program != nullptr &&
                                       index == static_cast<u32>(Maxwell::ShaderType::Geometry);
        if (key.unique_hashes[index] == 0 && !is_emulated_stage) {
            continue;
        }
        UNIMPLEMENTED_IF(index == 0);

        Shader::IR::Program& program{programs[index]};
        const size_t stage_index{index - 1};
        infos[stage_index] = &program.info;
        if (t_dropped_unmapped_pointer_word != nullptr &&
            program.info.binds_unmapped_pointer_word) {
            *t_dropped_unmapped_pointer_word = true;
            return nullptr;
        }

        if (program.is_geometry_passthrough && previous_stage != nullptr &&
            !host_info.support_geometry_shader_passthrough) {
            // Emulated passthrough: only the previous stage's outputs can pass through. Copying all
            // 32 generics exceeds AMD's 128 output components, and amdvlk fail-fasts instead of
            // returning an error. The previous stage's legacy outputs are generics by now, so the
            // ones they were mapped to are kept.
            Shader::Maxwell::TrimGeometryPassthrough(program, previous_stage->info.stores);
        }
        if (use_gpl) {
            // Emitted here, not deferred: the library state is keyed by the stage's SPIR-V.
            const auto begin = std::chrono::steady_clock::now();
            std::vector<u32> code{EmitGplStage(program, key)};
            Nx2GplCheck(key, program, index, code); // nx2 shaderwarm: EDEN_NX2_GPL_CHECK, _DUMP
            device.SaveShader(code);
            stage_spirv[stage_index] = code; // the pipeline builds its module from this copy
            gpl_code[index == 1 ? 0 : 1] = std::move(code);
            if (build_in_parallel) {
                AddRuntimeSpirvTime(0, begin);
            }
            previous_stage = &program;
            continue;
        }
        auto runtime_info{MakeRuntimeInfo(programs, key, program, previous_stage, device)};
        if (mesh_emulation && (program.stage == Shader::Stage::Mesh ||
                               program.stage == Shader::Stage::Task)) {
            runtime_info.mesh_as_compute = true;
            runtime_info.mesh_output_binding = mesh_emulation->output_binding;
            if (mesh_emulation->has_task) {
                runtime_info.mesh_task_payload_binding = mesh_emulation->payload_binding;
                runtime_info.mesh_task_offsets_binding = mesh_emulation->offsets_binding;
                runtime_info.mesh_task_args_binding = mesh_emulation->args_binding;
                runtime_info.mesh_task_payload_stride = mesh_emulation->payload_stride;
            }
            if (program.stage == Shader::Stage::Mesh) {
                mesh_emulation->vertex_spirv = Shader::Backend::SPIRV::EmitMeshEmulationVertex(
                    profile, program.mesh, mesh_emulation->output_binding,
                    mesh_emulation->has_task ? mesh_emulation->args_binding : ~0U,
                    runtime_info.convert_depth_mode && !profile.support_native_ndc,
                    runtime_info.fixed_state_point_size.value_or(1.0f),
                    mesh_emulation->primitive_id_location);
            }
        }
        if (mesh_emulation && program.stage == Shader::Stage::Fragment) {
            runtime_info.per_primitive_flat = true;
            runtime_info.primitive_id_location = mesh_emulation->primitive_id_location;
            runtime_info.mesh_primitive_id_base = mesh_emulation->primitive_id_base;
        }
        ConvertLegacyToGeneric(program, runtime_info);
        if (index == static_cast<size_t>(Maxwell::ShaderType::Geometry)) {
            PruneUnreadGeometryOutputs(
                program, programs[static_cast<size_t>(Maxwell::ShaderType::Pixel)], key,
                device.IsNvGeometryShaderPassthroughSupported());
        }
        // EDEN_NX2_MESH_EMULATION_DUMP=<dir>: write the emulation's vertex shader for spirv-val.
        // (Emitting the mesh program a second time here to dump its compute shader crashed the
        // build that followed, so only the vertex shader is written.)
        if (mesh_emulation && program.stage == Shader::Stage::Mesh) {
            if (const char* const dump{std::getenv("EDEN_NX2_MESH_EMULATION_DUMP")}) {
                const auto& code{mesh_emulation->vertex_spirv};
                std::ofstream file{fmt::format("{}/{:016x}.vert.spv", dump, hash),
                                   std::ios::binary};
                file.write(reinterpret_cast<const char*>(code.data()),
                           static_cast<std::streamsize>(code.size() * sizeof(u32)));
            }
        }
        if (defer_emission) {
            deferred_runtime_infos[stage_index] = runtime_info;
            if (VideoCommon::Nx2Perf::Verify()) {
                reference_spirv[stage_index] = EmitSPIRV(profile, runtime_info, program, binding);
            }
        } else {
            const auto begin = std::chrono::steady_clock::now();
            stage_spirv[stage_index] = EmitStageSpirv(device, profile, runtime_info, program,
                                                      binding, key.unique_hashes[index],
                                                      stage_index);
            if (build_in_parallel) {
                AddRuntimeSpirvTime(0, begin);
            }
        }
        previous_stage = &program;
    }
    std::function<std::array<std::vector<u32>, Maxwell::MaxShaderStage>()> emit_stages;
    if (defer_emission) {
        auto job = std::make_shared<DeferredStages>();
        job->reservation = std::move(ir_reservation);
        job->pools = emit_pools;
        job->stage_pools = std::move(stage_pools);
        stage_pools.clear();
        job->programs = std::move(programs);
        job->runtime_infos = std::move(deferred_runtime_infos);
        job->reference_spirv = std::move(reference_spirv);
        for (size_t stage = 0; stage < infos.size(); ++stage) {
            if (infos[stage]) {
                infos[stage] = &job->programs[stage + 1].info;
            }
        }
        emit_stages = [this, job = std::move(job), hashes = key.unique_hashes]() mutable {
            const auto begin = std::chrono::steady_clock::now();
            std::array<std::vector<u32>, Maxwell::MaxShaderStage> spirv;
            Shader::Backend::Bindings stage_binding;
            for (size_t stage = 0; stage < spirv.size(); ++stage) {
                if (job->runtime_infos[stage]) {
                    spirv[stage] =
                        EmitStageSpirv(device, profile, *job->runtime_infos[stage],
                                       job->programs[stage + 1], stage_binding, hashes[stage + 1],
                                       stage, job->reference_spirv[stage]);
                }
            }
            auto completed_pools = std::move(job->pools);
            auto completed_stages = std::move(job->stage_pools);
            job.reset();
            ReturnPools(std::move(completed_pools));
            for (std::shared_ptr<ShaderPools>& stage : completed_stages) {
                ReturnPools(std::move(stage));
            }
            AddRuntimeSpirvTime(1, begin);
            return spirv;
        };
    }
    // On the GPU thread: the SPIR-V of the stages not deferred to a job, with their modules.
    times.spirv = Nx2Stats::Clock::now() - phase_begin;
    phase_begin = Nx2Stats::Clock::now();
    const GplParams gpl_params{
        .libraries = &gpl_libraries,
        .lto_worker = gpl_lto_workers.get(),
        .vertex_spirv = gpl_code[0],
        .fragment_spirv = gpl_code[1],
    };
    static_assert(VideoCommon::EvictedPointerSlots::NumPrograms == Maxwell::MaxShaderProgram);
    VideoCommon::EvictedPointerSlots::Slots mapped_pointers;
    for (size_t index = 0, mapped_env = 0; index < Maxwell::MaxShaderProgram; ++index) {
        if (key.unique_hashes[index] != 0) {
            mapped_pointers[index] = envs[mapped_env++]->MappedStoragePointerKeys();
        }
    }
    auto built = std::make_unique<GraphicsPipeline>(
        scheduler, buffer_cache, texture_cache, vulkan_pipeline_cache, pipeline_binaries.get(),
        &shader_notify, device, descriptor_pool, guest_descriptor_queue, descriptor_buffer_ring,
        BuildQueue(build_in_parallel, defer_emission ? deferred_ir_bytes : 0),
        fragment_library_workers.get(), statistics, render_pass_cache, key, std::move(stage_spirv),
        infos, std::move(emit_stages), use_gpl ? &gpl_params : nullptr,
        std::move(mesh_emulation));
    built->SetMappedPointers(std::move(mapped_pointers));
    times.layout = Nx2Stats::Clock::now() - phase_begin;
    return built;

} catch (const Shader::Exception& exception) {
    auto hash = key.Hash();
    size_t env_index{0};
    for (size_t index = 0; index < Maxwell::MaxShaderProgram; ++index) {
        if (key.unique_hashes[index] == 0) {
            continue;
        }
        Shader::Environment& env{*envs[env_index]};
        ++env_index;

        const u32 cfg_offset{static_cast<u32>(env.StartAddress() + sizeof(Shader::ProgramHeader))};
        try {
            // Walks the program for the dump; the one that failed may fail here again, and an
            // exception leaving this handler would end the process.
            Shader::Maxwell::Flow::CFG cfg(env, pools.flow_block, cfg_offset, index == 0);
        } catch (const Shader::Exception&) {
        }
        env.Dump(hash, key.unique_hashes[index]);
    }
    LOG_ERROR(Render_Vulkan, "{}", exception.what());
    return nullptr;
}

namespace {
constexpr std::array RuntimeBuildNames{
    "recorded but not built at boot",  "new",
    "translated again after eviction", "compute",
    "rebuilt from kept SPIR-V",        "draws took a prebuild entry still queued or building",
};
/// The classes before it are translated on the GPU thread
constexpr size_t TranslatedBuilds = static_cast<size_t>(RuntimeBuild::Kept);

struct RuntimeBuildCounts {
    std::array<u32, RuntimeBuildNames.size()> count{};
    std::array<std::chrono::steady_clock::duration, RuntimeBuildNames.size()> time{};
};

struct {
    std::mutex mutex;
    RuntimeBuildCounts window;
    RuntimeBuildCounts session;
    std::chrono::nanoseconds translation_wait{};
    std::chrono::nanoseconds stage_translation{};
    std::chrono::steady_clock::time_point window_begin = std::chrono::steady_clock::now();
    u32 logged{};
    u32 slow{}; ///< Over 100 ms this session
    std::chrono::steady_clock::duration longest{};
} runtime_builds;

double Ms(std::chrono::steady_clock::duration duration) {
    return std::chrono::duration<double, std::milli>(duration).count();
}

std::string FormatRuntimeBuilds(const RuntimeBuildCounts& counts) {
    std::string text;
    for (size_t index = 0; index < RuntimeBuildNames.size(); ++index) {
        text += fmt::format("{}{} {} ({:.1f} ms)", index == 0 ? "" : ", ", counts.count[index],
                            RuntimeBuildNames[index], Ms(counts.time[index]));
    }
    return text;
}

// What draws and dispatches waited for on the GPU thread at run time: shader translation and the
// SPIR-V unless a worker emits it (the driver compile is on workers), a rebuild from kept SPIR-V,
// and a prebuild entry still queued (built here) or building. The first 400 translations over 2 ms
// and every one over 100 ms are logged, and the totals by class every 10 s and for the session, to
// tell what still builds mid-game and why.
void ReportRuntimePipeline(RuntimeBuild kind, std::chrono::steady_clock::duration elapsed,
                           std::string_view shaders, std::chrono::nanoseconds translation_wait,
                           std::chrono::nanoseconds stage_translation) try {
    auto& builds = runtime_builds;
    std::scoped_lock lock{builds.mutex};
    const size_t index = static_cast<size_t>(kind);
    for (RuntimeBuildCounts* const counts : {&builds.window, &builds.session}) {
        ++counts->count[index];
        counts->time[index] += elapsed;
    }
    builds.slow += elapsed > std::chrono::milliseconds{100} ? 1 : 0;
    builds.longest = std::max(builds.longest, elapsed);
    builds.translation_wait += translation_wait;
    builds.stage_translation += stage_translation;
    // Slow builds are always logged with their shaders, to find the programs that are slow to
    // translate.
    if (!shaders.empty() && (elapsed > std::chrono::milliseconds{100} ||
                             (elapsed > std::chrono::milliseconds{2} && builds.logged < 400))) {
        ++builds.logged;
        LOG_INFO(Render_Vulkan, "{} pipeline built on the GPU thread in {:.1f} ms: {}",
                 kind == RuntimeBuild::Compute ? "Compute" : "Graphics", Ms(elapsed), shaders);
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - builds.window_begin <= std::chrono::seconds{10}) {
        return;
    }
    u32 count = 0;
    std::chrono::steady_clock::duration total{};
    for (size_t translated = 0; translated < TranslatedBuilds; ++translated) {
        count += builds.window.count[translated];
        total += builds.window.time[translated];
    }
    const auto take = [](auto& counter) {
        return std::chrono::nanoseconds{counter.exchange(0, std::memory_order::relaxed)};
    };
    // Shader cache v2: the GPU thread's wait for graphics stages translated at once on
    // workers, the translation time they took together, and compute SPIR-V on workers
    const std::string v2 = fmt::format(
        ", {:.1f} ms on the GPU thread waiting for {:.1f} ms of graphics "
        "stage translation on workers, {:.1f} ms compute SPIR-V on workers",
        Ms(builds.translation_wait), Ms(builds.stage_translation), Ms(take(runtime_spirv_ns[2])));
    LOG_INFO(Render_Vulkan,
             "Runtime pipelines in the last 10 s: {} built, {:.1f} ms on the GPU thread "
             "({:.1f} ms of it graphics SPIR-V), {:.1f} ms graphics SPIR-V on workers, "
             "{:.1f} ms of draws held for unbuilt pipelines{}; by class: {}",
             count, Ms(total), Ms(take(runtime_spirv_ns[0])), Ms(take(runtime_spirv_ns[1])),
             Ms(GraphicsPipeline::TakeHoldTime()), v2, FormatRuntimeBuilds(builds.window));
    builds.window = {};
    builds.translation_wait = {};
    builds.stage_translation = {};
    builds.window_begin = now;
} catch (const std::bad_alloc&) {
}

void LogRuntimePipelineTotals() {
    auto& builds = runtime_builds;
    std::scoped_lock lock{builds.mutex};
    u32 count = 0;
    std::chrono::steady_clock::duration total{};
    for (size_t index = 0; index < RuntimeBuildNames.size(); ++index) {
        count += builds.session.count[index];
        total += builds.session.time[index];
    }
    if (count != 0) {
        LOG_INFO(Render_Vulkan,
                 "Runtime pipelines this session: {} on the GPU thread for {:.1f} ms, {} over "
                 "100 ms, the longest {:.1f} ms; by class: {}",
                 count, Ms(total), builds.slow, Ms(builds.longest),
                 FormatRuntimeBuilds(builds.session));
    }
    builds.window = {};
    builds.session = {};
    builds.translation_wait = {};
    builds.stage_translation = {};
    builds.window_begin = std::chrono::steady_clock::now();
    builds.logged = 0;
    builds.slow = 0;
    builds.longest = {};
}
} // Anonymous namespace

void PipelineCache::WarnKeptPointer(size_t program, u64 slot) const {
    if ((slot >> 63) != 0) {
        return;
    }
    const u32 index = static_cast<u32>(slot >> 32);
    const u32 offset = static_cast<u32>(slot);
    const size_t stage = program == 0 ? 0 : program - 1;
    const auto& cbufs = maxwell3d->state.shader_stages[stage].const_buffers;
    GPUVAddr value = 0;
    const char* reason = nullptr;
    if (index >= cbufs.size() || !cbufs[index].enabled ||
        offset + sizeof(u64) > cbufs[index].size ||
        !gpu_memory->IsFullyMappedRange(cbufs[index].address + offset, sizeof(u64))) {
        reason = "constant buffer not bound";
    } else {
        value = gpu_memory->Read<u64>(cbufs[index].address + offset);
        if (value == 0) {
            reason = "null";
        } else if (!gpu_memory->IsWithinGPUAddressRange(value)) {
            reason = "outside the GPU address range";
        } else if (!gpu_memory->IsFullyMappedRange(value, 1)) {
            reason = "unmapped";
        }
    }
    if (!reason) {
        return;
    }
    static std::atomic<u64> kept{};
    const u64 count = kept.fetch_add(1, std::memory_order_relaxed) + 1;
    if (count <= 32 || count % 1000 == 0) {
        LOG_WARNING(Render_Vulkan,
                    "Graphics pipeline {:016x} translated again after eviction: s{}:c{}[{:#x}] "
                    "holds {:#x} ({}), kept as the storage buffer pointer it was ({} so far)",
                    graphics_key.Hash(), program, index, offset, value, reason, count);
    }
}

std::unique_ptr<GraphicsPipeline> PipelineCache::CreateGraphicsPipeline(
    const VideoCommon::EvictedPointerSlots::Slots* keep_pointers, bool evicted) {
    // EDEN_NX2_PRECOMPILE_ONLY=1 (sandbox): build no pipeline while playing (draws are skipped),
    // so a precompile host leaves only the precompile's libraries in the driver's cache.
    static const bool precompile_only = [] {
        const char* value = std::getenv("EDEN_NX2_PRECOMPILE_ONLY");
        return value != nullptr && value[0] == '1';
    }();
    if (precompile_only) {
        return nullptr;
    }
    const VideoCommon::Nx2Profile::Scope profile_scope{
        VideoCommon::Nx2Profile::Zone::GraphicsPipelineMiss};
    const auto begin = std::chrono::steady_clock::now();
    const RuntimeBuild kind = evicted ? RuntimeBuild::Evicted
                              : disk_pipelines.contains(graphics_key.Hash())
                                  ? RuntimeBuild::Recorded
                                  : RuntimeBuild::New;
    std::optional<ParallelTranslation> parallel;
    const auto report = MakeRuntimePipelineReportGuard([&] {
        const auto elapsed = std::chrono::steady_clock::now() - begin;
        std::string shaders = fmt::format("pipeline={:016x}", graphics_key.Hash());
        for (size_t stage = 0; stage < graphics_key.unique_hashes.size(); ++stage) {
            if (graphics_key.unique_hashes[stage] != 0) {
                shaders += fmt::format(" s{}:{:016x}", stage, graphics_key.unique_hashes[stage]);
            }
        }
        if (!parallel) {
            ReportRuntimePipeline(kind, elapsed, shaders);
            return;
        }
        const auto ms = [](auto d) { return std::chrono::duration<double, std::milli>(d).count(); };
        shaders += fmt::format(" translate_wait_ms={:.1f} stage_translate_ms={:.1f} stages={}",
                               ms(parallel->wait), ms(parallel->stages), parallel->count);
        ReportRuntimePipeline(kind, elapsed, shaders, parallel->wait, parallel->stages);
    });
    GraphicsEnvironments environments;
    GetGraphicsEnvironments(environments, graphics_key.unique_hashes);
    const auto env_time = std::chrono::steady_clock::now() - begin;
    if (keep_pointers) {
        for (size_t index = 0; index < Maxwell::MaxShaderProgram; ++index) {
            if (graphics_key.unique_hashes[index] == 0) {
                continue;
            }
            environments.envs[index].KeepStoragePointers((*keep_pointers)[index]);
            for (const u64 slot : (*keep_pointers)[index]) {
                WarnKeptPointer(index, slot);
            }
        }
    }

    // Shader cache v2: two or more stages translate at once on the shader jobs' CPU workers while
    // this thread waits. Only this thread may flush guest memory, as reading a texture descriptor
    // does, so the descriptor pool is flushed here first; with this thread waiting nothing can
    // make it dirty again. A pool too large to flush on every miss translates here as before
    // (VideoCommon::MaxFlushedTexturePoolBytes), as does one running past the GPU address space,
    // which FlushRegion would skip whole.
    if (std::ranges::count_if(graphics_key.unique_hashes, [](u64 hash) { return hash != 0; }) >=
        2) {
        static_assert(sizeof(Tegra::Texture::TICEntry) == VideoCommon::TextureDescriptorBytes);
        const auto& tex_header = maxwell3d->regs.tex_header;
        const u64 pool_bytes = VideoCommon::TexturePoolBytes(tex_header.limit);
        const std::optional<u64> pool_last =
            VideoCommon::TexturePoolLastAddress(tex_header.Address(), tex_header.limit);
        if (VideoCommon::CanFlushTexturePool(tex_header.limit) && pool_last &&
            gpu_memory->IsWithinGPUAddressRange(*pool_last)) {
            gpu_memory->FlushRegion(tex_header.Address(), pool_bytes);
            for (size_t index = 0; index < Maxwell::MaxShaderProgram; ++index) {
                if (graphics_key.unique_hashes[index] != 0) {
                    environments.envs[index].SetTexturePoolFlushed();
                }
            }
            parallel.emplace();
        } else {
            static std::atomic<bool> logged{};
            if (!logged.exchange(true, std::memory_order_relaxed)) {
                LOG_INFO(Render_Vulkan,
                         "Texture descriptor pool of {} bytes: pipelines that use it translate "
                         "on the GPU thread",
                         pool_bytes);
            }
        }
    }

    // Native programs emit their SPIR-V in the pipeline's job instead of here
    std::shared_ptr<ShaderPools> emit_pools;
    if (maxwell3d->GetNativeMacroEngine().native_turing) {
        emit_pools = TakeSparePools();
    } else {
        main_pools.ReleaseContents();
    }
    ShaderPools& pools = emit_pools ? *emit_pools : main_pools;
    auto pipeline{CreateGraphicsPipeline(pools, graphics_key, environments.Span(), nullptr, true,
                                         std::move(emit_pools), parallel ? &*parallel : nullptr)};
    Nx2LogRuntimePipeline(environments, pipeline.get()); // nx2 shaderwarm: EDEN_NX2_PIPELINE_LOG
    Nx2ReportGraphicsBuild(begin, env_time); // nx2 shaderwarm: EDEN_NX2_PIPELINE_STATS
    if (!pipeline || pipeline_cache_filename.empty()) {
        return pipeline;
    }
    const bool incomplete_record = [&] {
        std::scoped_lock lock{incomplete_prebuilds_mutex};
        return incomplete_prebuilds.erase(graphics_key.Hash()) != 0;
    }();
    if (disk_pipelines.contains(graphics_key.Hash()) && !incomplete_record) {
        // In the disk cache already, only not built at boot.
        QueueVulkanPipelineCacheFlush();
        return pipeline;
    }
    disk_pipelines.insert(graphics_key.Hash());
    serialization_thread.QueueWork([this, key = graphics_key, envs = std::move(environments.envs)] {
        boost::container::static_vector<const GenericEnvironment*, Maxwell::MaxShaderProgram>
            env_ptrs;
        for (size_t index = 0; index < Maxwell::MaxShaderProgram; ++index) {
            if (key.unique_hashes[index] != 0) {
                env_ptrs.push_back(&envs[index]);
            }
        }
        const std::vector<u8> payload{VideoCommon::SerializePipelinePayload(
            std::span(reinterpret_cast<const char*>(&key), sizeof(key)), env_ptrs,
            host_info.EnvironmentReadProperties())};
        if (!payload.empty()) {
            cache_v2->Writer().Append(VideoCommon::ShaderCacheV2::RecordKind::Graphics,
                                      GraphicsRecordKey(key), payload);
        }
    });
    QueueVulkanPipelineCacheFlush();
    return pipeline;
}

ComputePipelineCacheEntry PipelineCache::CreateComputePipeline(const ComputePipelineCacheKey& key,
                                                               const ShaderInfo* shader,
                                                               std::span<const u64> keep_pointers) {
    const VideoCommon::Nx2Profile::Scope profile_scope{
        VideoCommon::Nx2Profile::Zone::ComputePipelineMiss};
    const auto begin = std::chrono::steady_clock::now();
    const auto report = MakeRuntimePipelineReportGuard([&] {
        ReportRuntimePipeline(RuntimeBuild::Compute, std::chrono::steady_clock::now() - begin,
                              fmt::format("pipeline={:016x} s6:{:016x} address={:#x}", key.Hash(),
                                          key.unique_hash,
                                          kepler_compute->regs.code_loc.Address() +
                                              kepler_compute->launch_description.program_start));
    });
    const GPUVAddr program_base{kepler_compute->regs.code_loc.Address()};
    const auto& qmd{kepler_compute->launch_description};
    ComputeEnvironment env{*kepler_compute, *gpu_memory, program_base, qmd.program_start,
                           shader->lowered_native};
    env.SetCachedSize(shader->size_bytes);
    env.KeepStoragePointers(keep_pointers);

    const bool stats = Nx2Stats::Enabled();
    if (stats) {
        Nx2Stats::Get().cs_runtime.fetch_add(1, std::memory_order_relaxed);
    }
    // The SPIR-V is emitted by the pipeline's job instead of here
    std::shared_ptr<ShaderPools> emit_pools = TakeSparePools();
    ShaderPools& pools = *emit_pools;
    const auto lookup = DispatchLookupKey(key);
    auto entry{CreateComputePipeline(pools, lookup, env, nullptr, true, std::move(emit_pools))};
    entry.dispatch_key = lookup;
    if (stats) {
        Nx2Stats::Get().cs_translated.fetch_add(1, std::memory_order_relaxed);
        Nx2Stats::Add(Nx2Stats::Phase::CsGpu, std::chrono::steady_clock::now() - begin);
    }
    if (const char* directory = std::getenv("EDEN_NX2_SHADER_DUMP");
        directory && !entry.pipeline && env.CanBeSerialized()) {
        const auto path = std::filesystem::path{directory} /
                          fmt::format("failed-compute-{:016x}-v{}.env", key.unique_hash, CACHE_VERSION);
        std::ofstream file{path, std::ios::binary};
        if (file) {
            env.Serialize(file, host_info.EnvironmentReadProperties());
            LOG_INFO(Render_Vulkan, "Captured failed compute environment: {} written={}",
                     path.string(), file.good());
        }
    }
    if (!entry.pipeline || pipeline_cache_filename.empty()) {
        return entry;
    }
    serialization_thread.QueueWork([this, key, env_ = std::move(env)] {
        const std::array<const GenericEnvironment*, 1> envs{&env_};
        const std::vector<u8> payload{VideoCommon::SerializePipelinePayload(
            std::span(reinterpret_cast<const char*>(&key), sizeof(key)), envs,
            host_info.EnvironmentReadProperties())};
        if (!payload.empty()) {
            cache_v2->Writer().Append(VideoCommon::ShaderCacheV2::RecordKind::Compute,
                                      ComputeRecordKey(payload), payload);
        }
    });
    QueueVulkanPipelineCacheFlush();
    return entry;
}

ComputePipelineCacheEntry PipelineCache::CreateComputePipeline(
    ShaderPools& pools, const ComputePipelineLookupKey& lookup, Shader::Environment& env,
    PipelineStatistics* statistics, bool build_in_parallel,
    std::shared_ptr<ShaderPools> emit_pools, bool defer_local_memory) try {
    SCOPE_EXIT {
        if (emit_pools) {
            ReturnPools(std::move(emit_pools));
        }
    };
    const auto& key = lookup.key;
    const auto hash = key.Hash();
    if (device.HasBrokenCompute()) {
        LOG_ERROR(Render_Vulkan, "Skipping {:#016x}", hash);
        return {.failure = "Device reports broken compute support"};
    }

    LOG_DEBUG(Render_Vulkan, "{:#016x}", hash);

    Shader::Maxwell::Flow::CFG cfg{env, pools.flow_block, env.StartAddress()};
    const bool depends_on_local_memory_layout = cfg.HasLocalMemoryAccesses();
    if (defer_local_memory && depends_on_local_memory_layout) {
        return {.depends_on_local_memory_layout = true};
    }
    const u64 binary_key =
        TranslatedComputeKey(lookup, depends_on_local_memory_layout).DriverBinaryKey();

    // Dump it before error.
    if (Settings::values.dump_guest_shaders) {
        env.Dump(hash, key.unique_hash);
    }

    auto program{TranslateProgram(pools.inst, pools.block, env, cfg, host_info)};
    // Compute has eight constant buffers. The Ampere lowering reads NVN2's root tables (banks
    // 24-31) from bank 17, which only the 3D engine provides.
    if (program.info.constant_buffer_mask >> Tegra::Engines::KeplerCompute::NumConstBuffers) {
        throw Shader::RuntimeError("Compute program reads constant buffer mask {:#x}",
                                   program.info.constant_buffer_mask);
    }
    // VK_DRIVER_ID_AURORA_BOREALIS (Vulkan-Docs #2841), not yet in a tagged Vulkan-Headers.
    constexpr auto driver_id_aurora_borealis = static_cast<VkDriverIdKHR>(35);
    const VkDriverIdKHR driver_id = device.GetDriverID();
    // The Apple GPU drivers have the same 32 KiB limit as MoltenVK on the same hardware.
    const bool needs_shared_mem_clamp =
        driver_id == VK_DRIVER_ID_QUALCOMM_PROPRIETARY ||
        driver_id == VK_DRIVER_ID_ARM_PROPRIETARY || driver_id == VK_DRIVER_ID_MOLTENVK ||
        driver_id == VK_DRIVER_ID_MESA_HONEYKRISP || driver_id == VK_DRIVER_ID_MESA_KOSMICKRISP ||
        driver_id == driver_id_aurora_borealis;
    const u32 max_shared_memory = device.GetMaxComputeSharedMemorySize();
    if (needs_shared_mem_clamp && program.shared_memory_size > max_shared_memory) {
        LOG_WARNING(Render_Vulkan,
                    "Compute shader {:#016x} requests {}KB shared memory but device max is {}KB - clamping",
                    key.unique_hash,
                    program.shared_memory_size / 1024,
                    max_shared_memory / 1024);
        Shader::Optimization::SharedMemoryBoundsPass(program, max_shared_memory);
        program.shared_memory_size = max_shared_memory;
    }
    std::unique_ptr<ComputePipeline> pipeline;
    const u64 ir_bytes = emit_pools ? IrBytes(std::span(&program, 1)) : 0;
    if (auto ir_reservation = emit_pools ? queued_ir.TryReserve(ir_bytes) : nullptr) {
        auto job = std::make_shared<DeferredCompute>();
        if (VideoCommon::Nx2Perf::Verify()) {
            job->reference_spirv = EmitComputeShader(profile, program, key.unique_hash);
            job->reference_info = program.info;
        }
        job->reservation = std::move(ir_reservation);
        job->pools = std::move(emit_pools);
        job->program = std::move(program);
        // Copied by the pipeline before its job can run
        const Shader::Info& info = job->program.info;
        auto emit = [this, job, shader_hash = key.unique_hash](
                        std::vector<u8>& kept_spirv, bool& uses_cooperative_matrix) mutable {
            const auto begin = std::chrono::steady_clock::now();
            const std::vector<u32> code{EmitDeferredComputeShader(
                profile, job->program, shader_hash, uses_cooperative_matrix, job->reference_spirv,
                job->reference_info ? &*job->reference_info : nullptr)};
            vk::ShaderModule module{MakeComputeModule(device, code, shader_hash, kept_spirv)};
            auto completed_pools = std::move(job->pools);
            job.reset();
            ReturnPools(std::move(completed_pools));
            AddRuntimeSpirvTime(2, begin);
            return module;
        };
        pipeline = std::make_unique<ComputePipeline>(
            device, scheduler, vulkan_pipeline_cache, pipeline_binaries.get(), binary_key,
            descriptor_pool, guest_descriptor_queue, descriptor_buffer_ring,
            BuildQueue(build_in_parallel, ir_bytes), statistics,
            &shader_notify, info, vk::ShaderModule{}, key.unique_hash, std::vector<u8>{},
            std::move(emit));
    } else {
        std::vector<u8> kept_spirv;
        vk::ShaderModule module{
            EmitComputeModule(device, profile, program, key.unique_hash, kept_spirv)};
        const Shader::Info info{std::move(program.info)};
        if (!build_in_parallel) {
            // The driver compiles on this thread. Precache and boot workers would otherwise hold their
            // IR through the compile, up to hundreds of MiB for one large shader.
            program = {};
            pools.block.Free();
            pools.inst.Free();
        }
        pipeline = std::make_unique<ComputePipeline>(
            device, scheduler, vulkan_pipeline_cache, pipeline_binaries.get(), binary_key,
            descriptor_pool, guest_descriptor_queue, descriptor_buffer_ring,
            BuildQueue(build_in_parallel), statistics, &shader_notify, info, std::move(module),
            key.unique_hash, std::move(kept_spirv));
    }
    return {.pipeline = std::move(pipeline),
            .null_pointer_slots = env.IsNativeProgram() ? env.NullStoragePointerSlots()
                                                        : std::vector<std::pair<u32, u32>>{},
            .mapped_pointers =
                env.IsNativeProgram() ? env.MappedStoragePointerKeys() : std::vector<u64>{},
            .depends_on_local_memory_layout = depends_on_local_memory_layout};

} catch (const VideoCommon::MissingLocalMemoryLayout& exception) {
    LOG_INFO(Render_Vulkan,
             "Compute pipeline record shader={:#016x} pipeline={:#016x} has no native local memory "
             "layout; the program is translated when the game dispatches it",
             lookup.key.unique_hash, lookup.key.Hash());
    return {.failure = exception.what()};
} catch (const Shader::Exception& exception) {
    LOG_ERROR(Render_Vulkan, "Compute pipeline compilation failed shader={:#016x} pipeline={:#016x}: {}",
              lookup.key.unique_hash, lookup.key.Hash(), exception.what());
    return {.failure = exception.what()};
}

bool PipelineCache::SerializeVulkanPipelineCache(const std::filesystem::path& filename,
                                                 const vk::PipelineCache& pipeline_cache,
                                                 u32 cache_version, bool* whole) {
    // Read before the file is opened: a cache read that failed, or that gave less than a cache
    // header, leaves the file as it was instead of replacing it with a cache no driver can use.
    if (whole != nullptr) {
        *whole = false;
    }
    if (!pipeline_cache) {
        // No cache to read: writing the file's header alone would replace a good one.
        return false;
    }
    size_t cache_size = 0;
    std::vector<char> cache_data;
    const VkResult result = TryReadVulkanPipelineCacheData(
        [&](size_t* size, void* data) { return pipeline_cache.Read(size, data); }, cache_size,
        cache_data);
    if (!UsableVulkanPipelineCacheData(result, cache_size)) {
        // A driver that keeps giving less than a header would say so at every timed flush: once a
        // process is enough. The message is dropped if it can't be made (as LOG_WARNING_NOTHROW in
        // common/thread.cpp does), as often as not right after the cache's own allocation failed:
        // ~PipelineCache saves through here, where an exception ends the process.
        static std::atomic_bool warned_short{};
        const bool short_read = result == VK_SUCCESS || result == VK_INCOMPLETE;
        if (!short_read || !warned_short.exchange(true, std::memory_order_relaxed)) {
            try {
                LOG_WARNING(Render_Vulkan,
                            "Vulkan driver pipeline cache not saved ({}, {} bytes{}); {} is kept "
                            "as it was",
                            string_VkResult(result), cache_size,
                            result == VK_ERROR_OUT_OF_HOST_MEMORY ? " asked for" : "",
                            Common::FS::PathToUTF8String(filename));
            } catch (...) {
            }
        }
        return false;
    }
    if (result == VK_INCOMPLETE) {
        LOG_INFO(Render_Vulkan,
                 "Saving part of the Vulkan driver pipeline cache ({} bytes): pipelines were "
                 "built into it while it was read",
                 cache_size);
    }
    Common::NoteShutdownProgress();
    // Written beside the cache and renamed over it: the emulator stopped mid-write left the cache
    // empty, and every later boot failed to read it.
    auto temporary = filename;
    temporary += ".tmp";
    std::ofstream file(temporary, std::ios::binary);
    if (!file.is_open()) {
        LOG_ERROR(Common_Filesystem, "Failed to open Vulkan driver pipeline cache file {}",
                  Common::FS::PathToUTF8String(temporary));
        return false;
    }
    const auto discard_temporary = [&] {
        file.exceptions(std::ios::goodbit);
        file.close();
        std::error_code remove_error;
        std::filesystem::remove(temporary, remove_error);
    };
    try {
        // In pieces: a cache of tens of thousands of pipelines is gigabytes, and a shutdown
        // waiting on it is told the write still moves.
        WriteVulkanPipelineCacheFile(file, VULKAN_CACHE_MAGIC_NUMBER, cache_version,
                                     std::span<const char>{cache_data.data(), cache_size},
                                     size_t{64} << 20, [] { Common::NoteShutdownProgress(); });
        file.close();
    } catch (const std::ios_base::failure& e) {
        // The cache stays as it was: only the file being written goes.
        LOG_ERROR(Common_Filesystem, "{}", e.what());
        discard_temporary();
        return false;
    }
    std::error_code error;
    std::filesystem::rename(temporary, filename, error);
    if (error) {
        LOG_ERROR(Common_Filesystem, "Failed to replace Vulkan driver pipeline cache file {}: {}",
                  Common::FS::PathToUTF8String(filename), error.message());
        std::filesystem::remove(temporary, error);
        return false;
    }

    LOG_INFO(Render_Vulkan, "Vulkan driver pipelines cached at: {}",
             Common::FS::PathToUTF8String(filename));
    if (whole != nullptr) {
        *whole = result == VK_SUCCESS;
    }
    return true;
}

vk::PipelineCache PipelineCache::LoadVulkanPipelineCache(const std::filesystem::path& filename,
                                                         u32 expected_cache_version) {
    const auto create_pipeline_cache = [this](size_t data_size, const void* data) {
        VkPipelineCacheCreateInfo pipeline_cache_ci = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .initialDataSize = data_size,
            .pInitialData = data};
        return device.GetLogical().CreatePipelineCache(pipeline_cache_ci);
    };
    vulkan_pipeline_cache_restored = false;
    try {
        std::ifstream file(filename, std::ios::binary | std::ios::ate);
        if (!file.is_open()) {
            return create_pipeline_cache(0, nullptr);
        }
        file.exceptions(std::ifstream::failbit);
        const auto end{file.tellg()};
        file.seekg(0, std::ios::beg);

        std::array<char, 8> magic_number;
        u32 cache_version;
        // A file cut short (the emulator stopped while writing it) would throw from the reads
        // below, and macOS's libc++ throws an ios_base::failure the handler doesn't match.
        if (static_cast<size_t>(end) < magic_number.size() + sizeof(cache_version)) {
            file.close();
            LOG_ERROR(Common_Filesystem, "Truncated Vulkan driver pipeline cache file, deleting it");
            Common::FS::RemoveFile(filename);
            return create_pipeline_cache(0, nullptr);
        }
        file.read(magic_number.data(), magic_number.size())
            .read(reinterpret_cast<char*>(&cache_version), sizeof(cache_version));
        if (magic_number != VULKAN_CACHE_MAGIC_NUMBER || cache_version != expected_cache_version) {
            file.close();
            if (Common::FS::RemoveFile(filename)) {
                if (magic_number != VULKAN_CACHE_MAGIC_NUMBER) {
                    LOG_ERROR(Common_Filesystem, "Invalid Vulkan driver pipeline cache file");
                }
                if (cache_version != expected_cache_version) {
                    LOG_INFO(Common_Filesystem, "Deleting old Vulkan driver pipeline cache");
                }
            } else {
                LOG_ERROR(Common_Filesystem,
                          "Invalid Vulkan pipeline cache file and failed to delete it in \"{}\"",
                          Common::FS::PathToUTF8String(filename));
            }
            return create_pipeline_cache(0, nullptr);
        }

        static constexpr size_t header_size = magic_number.size() + sizeof(cache_version);
        const size_t cache_size = static_cast<size_t>(end) - header_size;
        std::vector<char> cache_data(cache_size);
        file.read(cache_data.data(), cache_size);

        LOG_INFO(Render_Vulkan,
                 "Loaded Vulkan driver pipeline cache: {}", Common::FS::PathToUTF8String(filename));

        try {
            auto restored = create_pipeline_cache(cache_size, cache_data.data());
            vulkan_pipeline_cache_restored = true;
            return restored;
        } catch (const vk::Exception& e) {
            // The blob came from another driver or driver version (e.g. switching between
            // MoltenVK and KosmicKrisp on macOS): the driver rejects it. Start empty instead of
            // aborting, and drop the stale file so the next run doesn't retry it.
            LOG_ERROR(Render_Vulkan,
                      "Driver rejected the Vulkan pipeline cache file ({}), starting with an empty "
                      "cache and deleting it",
                      e.what());
            Common::FS::RemoveFile(filename);
            return create_pipeline_cache(0, nullptr);
        }

    } catch (const std::ios_base::failure& e) {
        LOG_ERROR(Common_Filesystem, "{}", e.what());
        if (!Common::FS::RemoveFile(filename)) {
            LOG_ERROR(Common_Filesystem, "Failed to delete Vulkan driver pipeline cache file {}",
                      Common::FS::PathToUTF8String(filename));
        }

        return create_pipeline_cache(0, nullptr);
    }
}

} // namespace Vulkan
