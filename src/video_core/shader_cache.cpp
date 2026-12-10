// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <exception>
#include <functional>
#include <string>
#include <unordered_set>
#include <fmt/ranges.h>
#include <array>
#include <vector>
#include <boost/container/small_vector.hpp>

#include "common/assert.h"
#include "common/cityhash.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/ampere/trap_guards.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/object_pool.h"
#include "video_core/control/channel_state.h"
#include "video_core/dirty_flags.h"
#include "video_core/dlss_contract.h"
#include "video_core/engines/kepler_compute.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/fire_emblem_upscale.h"
#include "video_core/nx2_compute_writes.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2_debug_control.h"
#include "video_core/nx2_fast_draw.h"
#include "video_core/nx2_profile.h"
#include "video_core/oot_network.h"
#include "video_core/shader_cache.h"
#include "video_core/shader_cache_v2/cache.h"
#include "video_core/shader_cache_v2/records.h"
#include "video_core/shader_environment.h"
#include "video_core/texture_cache/util.h"
#include "video_core/renderer_vulkan/nx2_pipeline_stats.h"

namespace VideoCommon {

void ShaderCache::InvalidateRegion(VAddr addr, size_t size) {
    std::scoped_lock lock{invalidation_mutex};
    InvalidatePagesInRegion(addr, size);
    RemovePendingShaders();
}

void ShaderCache::InvalidateRegions(std::span<const std::pair<DAddr, size_t>> sequences) {
    if (sequences.empty()) {
        return;
    }
    std::scoped_lock lock{invalidation_mutex};
    for (const auto& [addr, size] : sequences) {
        InvalidatePagesInRegion(addr, size);
    }
    RemovePendingShaders();
}

void ShaderCache::OnCacheInvalidation(VAddr addr, size_t size) {
    std::scoped_lock lock{invalidation_mutex};
    InvalidatePagesInRegion(addr, size);
}

void ShaderCache::SyncGuestHost() {
    std::scoped_lock lock{invalidation_mutex};
    RemovePendingShaders();
}

namespace {

std::vector<u8> ReadProgramBytes(Tegra::MemoryManager& gpu_memory, GPUVAddr address, size_t size) {
    std::vector<u8> bytes(size);
    gpu_memory.ReadBlockUnsafe(address, bytes.data(), bytes.size());
    return bytes;
}

} // Anonymous namespace

std::vector<CapturedProgram> ShaderCache::CaptureGraphicsPrograms(
    const std::array<u64, NUM_PROGRAMS>& unique_hashes) const {
    constexpr size_t native_header_size = 128;
    std::vector<CapturedProgram> programs;
    const auto& regs{maxwell3d->regs};
    const bool native = maxwell3d->GetNativeMacroEngine().native_turing;
    for (size_t index = 0; index < NUM_PROGRAMS; ++index) {
        const ShaderInfo* const info = shader_infos[index];
        if (unique_hashes[index] == 0 || !info || info->unique_hash != unique_hashes[index]) {
            continue;
        }
        const auto& config{regs.pipelines[index]};
        const GPUVAddr address{native ? (static_cast<u64>(config.reserved[0] & 0xff) << 32) |
                                            config.reserved[1]
                                      : regs.program_region.Address() + config.offset};
        CapturedProgram program{
            .slot = static_cast<u32>(index), .unique_hash = info->unique_hash, .address = address};
        if (const auto& lowered = info->lowered_native) {
            const size_t size = lowered->source_size;
            program.native_key = lowered->native_program_key;
            program.header =
                ReadProgramBytes(*gpu_memory, address, (std::min)(size, native_header_size));
            if (size > native_header_size) {
                program.code = ReadProgramBytes(*gpu_memory, address + native_header_size,
                                                size - native_header_size);
            }
        } else {
            program.code = ReadProgramBytes(*gpu_memory, address, info->size_bytes);
        }
        programs.push_back(std::move(program));
    }
    return programs;
}

std::optional<CapturedProgram> ShaderCache::CaptureComputeProgram() const {
    const GPUVAddr address{kepler_compute->regs.code_loc.Address() +
                           kepler_compute->launch_description.program_start};
    const std::optional<VAddr> cpu_address{gpu_memory->GpuToCpuAddress(address)};
    const ShaderInfo* const info = cpu_address ? TryGet(*cpu_address) : nullptr;
    if (!info) {
        return std::nullopt;
    }
    const auto& lowered = info->lowered_native;
    return CapturedProgram{
        .slot = static_cast<u32>(NUM_PROGRAMS),
        .unique_hash = info->unique_hash,
        .native_key = lowered ? lowered->native_program_key : 0,
        .address = address,
        .header = {},
        .code = ReadProgramBytes(*gpu_memory, address,
                                 lowered ? lowered->source_size : info->size_bytes),
    };
}

void ShaderCache::RefreshDebugRejections(bool unrejected) {
    std::vector<std::pair<VAddr, VAddr>> ranges;
    {
        std::scoped_lock lock{lookup_mutex};
        for (const auto& [addr, entry] : lookup_cache) {
            const ShaderInfo* const info = entry->data;
            if (info->lowered_native &&
                (VideoCore::Nx2Debug::IsRejected(info->unique_hash) ||
                 VideoCore::Nx2Debug::IsRejected(info->lowered_native->native_program_key))) {
                ranges.emplace_back(entry->addr_start, entry->addr_end);
            }
        }
    }
    {
        std::scoped_lock lock{invalidation_mutex};
        for (const auto& [start, end] : ranges) {
            InvalidatePagesInRegion(start, end - start);
        }
        RemovePendingShaders();
    }
    if (unrejected) {
        ClearRejections();
    }
    // shader_infos may point at removed programs: every channel must refresh its stages.
    for (const size_t id : active_channel_ids) {
        channel_storage[id].maxwell3d.dirty.flags[VideoCommon::Dirty::Shaders] = true;
    }
    LOG_INFO(HW_GPU, "Debug server rejections applied: {} cached programs dropped{}", ranges.size(),
             unrejected ? ", earlier rejections forgotten" : "");
}

ShaderCache::ShaderCache(Tegra::MaxwellDeviceMemoryManager& device_memory_)
    : device_memory{device_memory_} {}

ShaderCache::~ShaderCache() {
    ClearRejections();
}

// Task and mesh programs are translated with the mesh registers and the header of the pass-through
// geometry program (per-primitive outputs), so pipelines are keyed by them too.
u64 ShaderCache::MeshStateHash() const {
    using Regs = Tegra::Engines::Maxwell3D::Regs;
    const auto& regs{maxwell3d->regs};
    const std::array<u32, 3> registers{VideoCommon::EffectiveMeshRegisters(
        regs.reg_array[Regs::MeshShaderA], regs.reg_array[Regs::MeshShaderB],
        regs.reg_array[Regs::MeshInitShader],
        regs.IsShaderConfigEnabled(Regs::ShaderType::Tessellation))};
    Shader::ProgramHeader primitive_header;
    std::memset(&primitive_header, 0, sizeof(primitive_header));
    if (regs.IsShaderConfigEnabled(Regs::ShaderType::Geometry)) {
        const auto& geometry{regs.pipelines[static_cast<size_t>(Regs::ShaderType::Geometry)]};
        const GPUVAddr address{(static_cast<u64>(geometry.reserved[0] & 0xff) << 32) |
                               geometry.reserved[1]};
        gpu_memory->ReadBlockUnsafe(address, &primitive_header, sizeof(primitive_header));
    }
    return VideoCommon::MeshStateHash(registers, primitive_header);
}

bool ShaderCache::RefreshStages(std::array<u64, 6>& unique_hashes) try {
    auto& dirty{maxwell3d->dirty.flags};
    const u64 removals{removal_serial.load(std::memory_order_acquire)};
    const u64 map_serial{gpu_memory->HostPointerSerial()};
    const bool cache_valid =
        removals == seen_removal_serial && map_serial == seen_map_serial &&
        gpu_memory == seen_gpu_memory;
    if (!dirty[VideoCommon::Dirty::Shaders] && removals == seen_removal_serial &&
        (last_shaders_valid || map_serial == seen_map_serial)) {
        return last_shaders_valid;
    }
    if (!cache_valid) {
        stage_addr_cache = {};
    }
    seen_removal_serial = removals;
    seen_map_serial = map_serial;
    seen_gpu_memory = gpu_memory;
    dirty[VideoCommon::Dirty::Shaders] = false;

    const GPUVAddr base_addr{maxwell3d->regs.program_region.Address()};
    const bool native = maxwell3d->GetNativeMacroEngine().native_turing;
    const bool mesh{native && maxwell3d->regs.IsMeshEnabled()};
    for (size_t index = 0; index < Tegra::Engines::Maxwell3D::Regs::MaxShaderProgram; ++index) {
        if (!maxwell3d->regs.IsShaderConfigEnabled(index)) {
            unique_hashes[index] = 0;
            continue;
        }
        const auto& shader_config{maxwell3d->regs.pipelines[index]};
        const auto program{static_cast<Tegra::Engines::Maxwell3D::Regs::ShaderType>(index)};
        if (program == Tegra::Engines::Maxwell3D::Regs::ShaderType::Pixel &&
            !maxwell3d->regs.rasterize_enable) {
            unique_hashes[index] = 0;
            continue;
        }
        if (mesh && program == Tegra::Engines::Maxwell3D::Regs::ShaderType::Geometry) {
            // A header without code: the mesh program's environment reads its output map.
            unique_hashes[index] = 0;
            continue;
        }
        const GPUVAddr shader_addr{native
            ? (static_cast<u64>(shader_config.reserved[0] & 0xff) << 32) | shader_config.reserved[1]
            : base_addr + shader_config.offset};
        const size_t cache_idx =
            static_cast<size_t>(((shader_addr >> 6) * 0x9E3779B97F4A7C15ULL) >> 54);
        StageAddrEntry& cache_entry = stage_addr_cache[cache_idx];
        const ShaderInfo* shader_info =
            (cache_entry.info != nullptr && cache_entry.gpu_addr == shader_addr)
                ? cache_entry.info
                : nullptr;
        if (!shader_info) {
            const std::optional<VAddr> cpu_shader_addr{gpu_memory->GpuToCpuAddress(shader_addr)};
            if (!cpu_shader_addr) {
                LOG_ERROR(HW_GPU, "Invalid GPU address for shader {:#016x}", shader_addr);
                last_shaders_valid = false;
                return false;
            }
            shader_info = TryGet(*cpu_shader_addr);
            if (!shader_info) {
                if (const auto error = LookupRejection(*cpu_shader_addr, shader_addr, seen_map_serial)) {
                    if (!native) {
                        std::rethrow_exception(error);
                    }
                    // A rejected native program skips draws without throwing again.
                    maxwell3d->GetNativeMacroEngine().native_execution_failed = true;
                    last_shaders_valid = false;
                    return false;
                }
                const u32 start_address{native ? 0 : shader_config.offset};
                try {
                    // Native programs are lowered while the environment is built (once: the
                    // ShaderInfo keeps the result for the pipeline's environments).
                    const auto lower_begin = Vulkan::Nx2Stats::Clock::now(); // nx2 shaderwarm
                    const Nx2Profile::Scope profile_scope{Nx2Profile::Zone::ShaderCapture};
                    GraphicsEnvironment env{*maxwell3d, *gpu_memory, program,
                                            native ? shader_addr : base_addr, start_address, {},
                                            shader_cache_v2};
                    shader_info = MakeShaderInfo(env, *cpu_shader_addr);
                    if (Vulkan::Nx2Stats::Enabled()) {
                        const auto lower_time = Vulkan::Nx2Stats::Clock::now() - lower_begin;
                        Vulkan::Nx2Stats::Add(Vulkan::Nx2Stats::Phase::Lower, lower_time);
                        Vulkan::Nx2Stats::lowered_since_pipeline += lower_time;
                    }
                } catch (const Shader::Exception&) {
                    RememberRejection(*cpu_shader_addr, shader_addr, seen_map_serial);
                    // Once per program: which stage slot it is bound to, its header and the slot's
                    // registers (to tell how a pipeline with task/mesh programs is set up).
                    static std::unordered_set<GPUVAddr> described;
                    if (native && described.insert(shader_addr).second) {
                        std::array<u32, 5> header{};
                        gpu_memory->ReadBlockUnsafe(shader_addr, header.data(), sizeof(header));
                        std::array<u32, sizeof(shader_config) / sizeof(u32)> config{};
                        std::memcpy(config.data(), &shader_config, sizeof(config));
                        LOG_ERROR(HW_GPU,
                                  "Rejected program {:#x} is bound to stage {}: header {:08x}, slot {:08x}",
                                  shader_addr, index, fmt::join(header, " "), fmt::join(config, " "));
                    }
                    if (native && std::getenv("EDEN_NX2_SHADER_DUMP")) {
                        for (size_t next = index + 1; next < unique_hashes.size(); ++next) {
                            const auto next_program =
                                static_cast<Tegra::Engines::Maxwell3D::Regs::ShaderType>(next);
                            if (!maxwell3d->regs.IsShaderConfigEnabled(next) ||
                                (mesh && next_program == Tegra::Engines::Maxwell3D::Regs::ShaderType::Geometry) ||
                                (!maxwell3d->regs.rasterize_enable &&
                                 next_program == Tegra::Engines::Maxwell3D::Regs::ShaderType::Pixel)) {
                                continue;
                            }
                            const auto& next_config = maxwell3d->regs.pipelines[next];
                            const GPUVAddr next_address =
                                (static_cast<u64>(next_config.reserved[0] & 0xff) << 32) |
                                next_config.reserved[1];
                            if (!gpu_memory->IsFullyMappedRange(next_address, 128)) {
                                LOG_WARNING(HW_GPU, "Downstream native stage {} at {:#x} is unmapped",
                                            next, next_address);
                                continue;
                            }
                            try {
                                GraphicsEnvironment capture{*maxwell3d, *gpu_memory, next_program,
                                                            next_address, 0};
                                LOG_INFO(HW_GPU, "Preflighted downstream native stage {} at {:#x}",
                                         next, next_address);
                            } catch (const std::exception& error) {
                                LOG_ERROR(HW_GPU, "Downstream native stage {} at {:#x} rejected: {}",
                                          next, next_address, error.what());
                            }
                        }
                    }
                    throw;
                }
            }
            cache_entry = {shader_addr, shader_info};
        }
        shader_infos[index] = shader_info;
        unique_hashes[index] = shader_info->unique_hash;
        if (mesh && (program == Tegra::Engines::Maxwell3D::Regs::ShaderType::VertexB ||
                     program == Tegra::Engines::Maxwell3D::Regs::ShaderType::Tessellation)) {
            unique_hashes[index] ^= MeshStateHash();
        }
    }
    last_shaders_valid = true;
    return true;
} catch (const Shader::Exception& error) {
    auto& native = maxwell3d->GetNativeMacroEngine();
    if (!native.native_turing) throw;
    native.native_execution_failed = true;
    last_shaders_valid = false;
    // Each rejected program is logged once (the draws that use it keep failing quietly).
    static std::unordered_set<std::string> logged;
    if (logged.insert(error.what()).second) {
        LOG_ERROR(HW_GPU, "Native graphics shader rejected: {}", error.what());
    }
    // Once: show what the vertex stage has bound, to find where an unbound bank's data lives.
    static std::vector<std::string> dumped_errors;
    if (const std::string what{error.what()};
        what.find("constant buffer") != std::string::npos && dumped_errors.size() < 12 &&
        std::count(dumped_errors.begin(), dumped_errors.end(), what) < 3) {
        dumped_errors.push_back(what);
        LOG_INFO(HW_GPU, "VS cbuf dump for: {}", what.substr(0, 40));
        for (u32 slot = 3; slot < 8; ++slot) {
            const auto& buffer = maxwell3d->state.shader_stages[0].const_buffers[slot];
            if (!buffer.enabled) continue;
            std::array<u32, 24> words{};
            gpu_memory->ReadBlockUnsafe(buffer.address, words.data(), sizeof(words));
            LOG_INFO(HW_GPU, "VS cbuf {} at {:#x} size {:#x}: {:08x}", slot, buffer.address, buffer.size,
                     fmt::join(words, " "));
        }
    }
    return false;
}

const ShaderInfo* ShaderCache::ComputeShader() {
    const GPUVAddr program_base{kepler_compute->regs.code_loc.Address()};
    const auto& qmd{kepler_compute->launch_description};
    const GPUVAddr shader_addr{program_base + qmd.program_start};
    const std::optional<VAddr> cpu_shader_addr{gpu_memory->GpuToCpuAddress(shader_addr)};
    if (!cpu_shader_addr) {
        LOG_ERROR(HW_GPU, "Invalid GPU address for shader {:#016x}", shader_addr);
        return nullptr;
    }
    const ShaderInfo* shader = TryGet(*cpu_shader_addr);
    if (shader) {
        if (shader->lowered_native &&
            !Shader::Ampere::VerifyTrapGuards(shader->lowered_native->trap_prefix,
                                             [&](u32 bank, u32 offset) {
                                                 return ReadNativeGuardConstant(
                                                     *kepler_compute, *gpu_memory, bank, offset);
                                             }))
            throw Shader::Ampere::TrapGuardError{};
    } else {
        const u64 map_serial = gpu_memory->HostPointerSerial();
        if (const auto error = LookupRejection(*cpu_shader_addr, shader_addr, map_serial)) {
            if (!kepler_compute->IsNativeMode()) {
                std::rethrow_exception(error);
            }
            return nullptr;
        }
        try {
            const Nx2Profile::Scope profile_scope{Nx2Profile::Zone::ShaderCapture};
            ComputeEnvironment env{*kepler_compute, *gpu_memory, program_base, qmd.program_start, {},
                                   shader_cache_v2};
            shader = MakeShaderInfo(env, *cpu_shader_addr);
        } catch (const Shader::Ampere::TrapGuardError&) {
            // Constants can become valid on the next dispatch; do not cache this rejection.
            throw;
        } catch (const Shader::Exception&) {
            RememberRejection(*cpu_shader_addr, shader_addr, map_serial);
            throw;
        }
    }
    // Check both warm and cold shader paths, before selecting a disk-cached pipeline.
    // EDEN_NX2_DLSS_REPLACEMENT=native retains the native network for comparisons.
    if (kepler_compute->IsNativeMode() && shader->lowered_native &&
        DlssContract::IsFastFusionCandidate(program_id,
                                            shader->lowered_native->native_program_key)) {
        // The race passes go through ProcessGameDlss; the menu pass is still unvalidated.
        const u64 key = shader->lowered_native->native_program_key;
        kepler_compute->TraceDlssContract(key, key != FireEmblemUpscale::FastFusionPrepassProgramKey &&
                                                   key != FireEmblemUpscale::FastFusionOutputProgramKey);
    }
    if (kepler_compute->IsNativeMode() && shader->lowered_native &&
        kepler_compute->BypassOotNetwork(program_id, shader->lowered_native->native_program_key)) {
        throw FireEmblemUpscale::DispatchReplaced{};
    }
    if (kepler_compute->IsNativeMode() && shader->lowered_native &&
        kepler_compute->ProcessGameDlss(program_id, shader->lowered_native->native_program_key)) {
        throw FireEmblemUpscale::DispatchReplaced{};
    }
    return shader;
}

const ShaderInfo* ShaderCache::KnownComputeShader() const {
    const auto& qmd{kepler_compute->launch_description};
    const std::optional<VAddr> cpu_shader_addr{
        gpu_memory->GpuToCpuAddress(kepler_compute->regs.code_loc.Address() + qmd.program_start)};
    return cpu_shader_addr ? TryGet(*cpu_shader_addr) : nullptr;
}

bool ShaderCache::KnownComputeShaderChecks(const ShaderInfo* shader) {
    if (!shader->lowered_native) {
        return true;
    }
    const u64 key = shader->lowered_native->native_program_key;
    if (kepler_compute->IsNativeMode()) {
        using namespace OotNetwork;
        const bool network_pass =
            BypassEnabled(program_id) &&
            (key == PrepassProgramKey || key == UnusedDispatchProgramKey ||
             key == NetworkProgramKey || key == OutputProgramKey ||
             std::ranges::find(BaseOutputPrograms, key, &BaseOutputProgram::key) !=
                 BaseOutputPrograms.end());
        if (network_pass || DlssContract::IsFastFusionCandidate(program_id, key) ||
            FireEmblemUpscale::CapturedPasses(program_id)) {
            return false;
        }
    }
    if (!Shader::Ampere::VerifyTrapGuards(
            shader->lowered_native->trap_prefix, [&](u32 bank, u32 offset) {
                return ReadNativeGuardConstant(*kepler_compute, *gpu_memory, bank, offset);
            })) {
        throw Shader::Ampere::TrapGuardError{};
    }
    // Any other program: the bypass notes the first one after the network, nothing else.
    if (kepler_compute->IsNativeMode() && kepler_compute->BypassOotNetwork(program_id, key)) {
        throw FireEmblemUpscale::DispatchReplaced{};
    }
    return true;
}

std::exception_ptr ShaderCache::LookupRejection(VAddr addr, GPUVAddr gpu_addr, u64 map_serial) {
    std::scoped_lock lock{rejected_mutex};
    const auto it = rejected_native.find(addr);
    if (it == rejected_native.end()) {
        return {};
    }
    const Rejection& rejection = it->second;
    if (rejection.gpu_addr == gpu_addr && rejection.address_space == current_address_space &&
        rejection.map_serial == map_serial) {
        return rejection.error;
    }
    UnwatchRejection(rejection);
    rejected_native.erase(it);
    removal_serial.fetch_add(1, std::memory_order_release);
    return {};
}

void ShaderCache::RememberRejection(VAddr addr, GPUVAddr gpu_addr, u64 map_serial) {
    constexpr VAddr page_mask = Core::DEVICE_PAGEMASK;
    constexpr size_t watch_bytes = 0x100;
    Rejection rejection{std::current_exception(), addr & ~page_mask, std::nullopt, gpu_addr,
                        current_address_space, map_serial};
    if ((gpu_addr & page_mask) + watch_bytes > Core::DEVICE_PAGESIZE) {
        rejection.second_page = gpu_memory->GpuToCpuAddress((gpu_addr | page_mask) + 1);
        if (rejection.second_page == rejection.first_page) {
            rejection.second_page.reset();
        }
    }
    std::scoped_lock lock{rejected_mutex};
    if (!rejected_native.try_emplace(addr, rejection).second) {
        return;
    }
    const auto watch = [&](VAddr page) {
        const auto [it, inserted] = rejected_page_refs.try_emplace(page, RejectionPage{});
        ++it->second.refs;
        if (inserted) {
            page_filter.Mark(page, Core::DEVICE_PAGESIZE);
            rejected_lowest.store((std::min)(rejected_lowest.load(std::memory_order_relaxed), page),
                                  std::memory_order_relaxed);
            rejected_highest.store((std::max)(rejected_highest.load(std::memory_order_relaxed),
                                              page + Core::DEVICE_PAGESIZE),
                                   std::memory_order_relaxed);
        }
        if (!it->second.cpu_watched && device_memory.GetPointer<u8>(page)) {
            device_memory.UpdatePagesCachedCount(page, Core::DEVICE_PAGESIZE, 1);
            it->second.cpu_watched = true;
        }
    };
    watch(rejection.first_page);
    if (rejection.second_page) {
        watch(*rejection.second_page);
    }
}

void ShaderCache::UnwatchRejection(const Rejection& rejection) {
    const auto unwatch = [&](VAddr page) {
        const auto it = rejected_page_refs.find(page);
        if (--it->second.refs == 0) {
            if (it->second.cpu_watched) {
                device_memory.UpdatePagesCachedCount(page, Core::DEVICE_PAGESIZE, -1);
            }
            rejected_page_refs.erase(it);
        }
    };
    unwatch(rejection.first_page);
    if (rejection.second_page) {
        unwatch(*rejection.second_page);
    }
}

void ShaderCache::ClearRejections() {
    std::scoped_lock lock{rejected_mutex};
    if (rejected_native.empty()) {
        return;
    }
    for (const auto& entry : rejected_native) {
        UnwatchRejection(entry.second);
    }
    rejected_native.clear();
    removal_serial.fetch_add(1, std::memory_order_release);
}

void ShaderCache::GetGraphicsEnvironments(GraphicsEnvironments& result,
                                          const std::array<u64, NUM_PROGRAMS>& unique_hashes) {
    size_t env_index{};
    const GPUVAddr base_addr{maxwell3d->regs.program_region.Address()};
    const bool native = maxwell3d->GetNativeMacroEngine().native_turing;
    for (size_t index = 0; index < NUM_PROGRAMS; ++index) {
        if (unique_hashes[index] == 0) {
            continue;
        }
        const auto program{static_cast<Tegra::Engines::Maxwell3D::Regs::ShaderType>(index)};
        auto& env{result.envs[index]};
        const auto& config = maxwell3d->regs.pipelines[index];
        const u32 start_address{native ? 0 : config.offset};
        const GPUVAddr address = native
            ? (static_cast<u64>(config.reserved[0] & 0xff) << 32) | config.reserved[1]
            : base_addr;
        env = GraphicsEnvironment{*maxwell3d, *gpu_memory, program, address, start_address,
                                  shader_infos[index]->lowered_native};
        env.SetCachedSize(shader_infos[index]->size_bytes);
        result.env_ptrs[env_index++] = &env;
    }
}

ShaderInfo* ShaderCache::TryGet(VAddr addr) const {
    std::scoped_lock lock{lookup_mutex};

    const auto it = lookup_cache.find(addr);
    if (it == lookup_cache.end()) {
        return nullptr;
    }
    return it->second->data;
}

void ShaderCache::Register(std::unique_ptr<ShaderInfo> data, VAddr addr, size_t size) {
    std::scoped_lock lock{invalidation_mutex, lookup_mutex};

    const VAddr addr_end = addr + size;
    Entry* const entry = NewEntry(addr, addr_end, data.get());
    page_filter.Mark(addr, size);

    const u64 page_end = (addr_end + LICHII_PAGESIZE - 1) >> LICHII_PAGEBITS;
    for (u64 page = addr >> LICHII_PAGEBITS; page < page_end; ++page) {
        invalidation_cache[page].push_back(entry);
    }

    storage.push_back(std::move(data));

    device_memory.UpdatePagesCachedCount(addr, size, 1);
}

void ShaderCache::InvalidatePagesInRegion(VAddr addr, size_t size) {
    if (size == 0) {
        return;
    }
    const VAddr addr_end = addr + size;
    // Rejected programs are few and in a few places: look at them only for writes that can
    // reach them (this runs for every inline upload and pre-draw invalidation).
    if (addr_end > rejected_lowest.load(std::memory_order_relaxed) &&
        addr < rejected_highest.load(std::memory_order_relaxed)) {
        std::scoped_lock lock{rejected_mutex};
        const auto overlaps = [addr, addr_end](VAddr page) {
            return page < addr_end && addr < page + Core::DEVICE_PAGESIZE;
        };
        const auto removed = boost::unordered::erase_if(rejected_native, [&](const auto& entry) {
            const Rejection& rejection = entry.second;
            if (!overlaps(rejection.first_page) &&
                !(rejection.second_page && overlaps(*rejection.second_page))) {
                return false;
            }
            UnwatchRejection(rejection);
            return true;
        });
        if (removed != 0) {
            removal_serial.fetch_add(1, std::memory_order_release);
        }
    }
    const u64 page_end = (addr_end + LICHII_PAGESIZE - 1) >> LICHII_PAGEBITS;
    for (u64 page = addr >> LICHII_PAGEBITS; page < page_end; ++page) {
        auto it = invalidation_cache.find(page);
        if (it == invalidation_cache.end()) {
            continue;
        }
        InvalidatePageEntries(it->second, addr, addr_end);
    }
}

void ShaderCache::RemovePendingShaders() {
    if (marked_for_removal.empty()) {
        return;
    }
    VideoCommon::Nx2ComputeWrites::InvalidateAll();
    // Remove duplicates
    std::ranges::sort(marked_for_removal);
    marked_for_removal.erase(std::unique(marked_for_removal.begin(), marked_for_removal.end()),
                             marked_for_removal.end());
    // Linear growth anyways - maybe consider static_vector instead?
    boost::container::small_vector<ShaderInfo*, 16> removed_shaders;
    std::scoped_lock lock{lookup_mutex};
    for (Entry* const entry : marked_for_removal) {
        removed_shaders.push_back(entry->data);
        auto const it = lookup_cache.find(entry->addr_start);
        ASSERT(it != lookup_cache.end());
        lookup_cache.erase(it);
    }
    marked_for_removal.clear();

    if (!removed_shaders.empty()) {
        Nx2FastDraw::Break(Nx2FastDraw::Reason::Invalidation);
        removal_serial.fetch_add(1, std::memory_order_release);
        if (removed_shaders.size() > 16) {
            std::ranges::sort(removed_shaders, std::less<ShaderInfo*>{});
            std::erase_if(storage, [&removed_shaders](const std::unique_ptr<ShaderInfo>& shader) {
                return std::binary_search(removed_shaders.begin(), removed_shaders.end(),
                                          shader.get(), std::less<ShaderInfo*>{});
            });
        } else {
            std::erase_if(storage, [&removed_shaders](const std::unique_ptr<ShaderInfo>& shader) {
                return std::ranges::find(removed_shaders, shader.get()) != removed_shaders.end();
            });
        }
    }
}

void ShaderCache::InvalidatePageEntries(std::vector<Entry*>& entries, VAddr addr, VAddr addr_end) {
    size_t index = 0;
    while (index < entries.size()) {
        Entry* const entry = entries[index];
        if (!entry->Overlaps(addr, addr_end)) {
            ++index;
            continue;
        }

        UnmarkMemory(entry);
        RemoveEntryFromInvalidationCache(entry);
        marked_for_removal.push_back(entry);
    }
}

void ShaderCache::RemoveEntryFromInvalidationCache(const Entry* entry) {
    const u64 page_end = (entry->addr_end + LICHII_PAGESIZE - 1) >> LICHII_PAGEBITS;
    for (u64 page = entry->addr_start >> LICHII_PAGEBITS; page < page_end; ++page) {
        const auto entries_it = invalidation_cache.find(page);
        ASSERT(entries_it != invalidation_cache.end());
        std::vector<Entry*>& entries = entries_it->second;

        const auto entry_it = std::ranges::find(entries, entry);
        ASSERT(entry_it != entries.end());
        entries.erase(entry_it);
    }
}

void ShaderCache::UnmarkMemory(Entry* entry) {
    if (!entry->is_memory_marked) {
        return;
    }
    entry->is_memory_marked = false;

    const VAddr addr = entry->addr_start;
    const size_t size = entry->addr_end - addr;
    device_memory.UpdatePagesCachedCount(addr, size, -1);
}

ShaderCache::Entry* ShaderCache::NewEntry(VAddr addr, VAddr addr_end, ShaderInfo* data) {
    auto entry = std::make_unique<Entry>(Entry{addr, addr_end, data});
    Entry* const entry_pointer = entry.get();

    lookup_cache.emplace(addr, std::move(entry));
    return entry_pointer;
}

const ShaderInfo* ShaderCache::MakeShaderInfo(GenericEnvironment& env, VAddr cpu_addr) {
    auto info = std::make_unique<ShaderInfo>();
    if (const std::optional<u64> cached_hash{env.Analyze()}) {
        info->unique_hash = *cached_hash;
        info->size_bytes = env.CachedSizeBytes();
    } else {
        // Slow path, not really hit on commercial games
        // Build a control flow graph to get the real shader size
        Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_block;
        Shader::Maxwell::Flow::CFG cfg{env, flow_block, env.StartAddress()};
        info->unique_hash = env.CalculateHash();
        info->size_bytes = env.ReadSizeBytes();
    }
    info->lowered_native = env.LoweredNative();
    if (const auto record = env.TakeProgramRecord(); record && shader_cache_v2) {
        shader_cache_v2->RecordProgram(*record);
    }
    const size_t size_bytes{env.SourceSizeBytes() ? env.SourceSizeBytes() : info->size_bytes};
    const ShaderInfo* const result{info.get()};
    Register(std::move(info), cpu_addr, size_bytes);
    return result;
}

} // namespace VideoCommon
