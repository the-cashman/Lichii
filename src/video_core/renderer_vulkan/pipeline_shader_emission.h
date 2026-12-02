// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <span>
#include <vector>

#include "common/assert.h"
#include "common/logging.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"

namespace Vulkan {

inline std::vector<u32> EmitPipelineShader(const Shader::Profile& profile,
                                           const Shader::RuntimeInfo& runtime_info,
                                           Shader::IR::Program& program,
                                           Shader::Backend::Bindings& binding, u64 shader_hash,
                                           std::span<const u32> reference = {},
                                           bool* used_reference = nullptr) {
    Shader::Profile routed_profile;
    const Shader::Profile* used{&profile};
    const bool hangs_on_routes{shader_hash == 0xf98012dc9a4465ffULL ||
                               shader_hash == 0xe78efceda31f97a8ULL};
    if (profile.select_global_memory_buffer && program.stage == Shader::Stage::Compute &&
        !hangs_on_routes) {
        routed_profile = profile;
        routed_profile.route_single_candidates = true;
        used = &routed_profile;
    }
    std::vector<u32> code{
        Shader::Backend::SPIRV::EmitSPIRV(*used, runtime_info, program, binding)};
    const bool replaced{!reference.empty() && !std::ranges::equal(code, reference)};
    if (used_reference) {
        *used_reference = replaced;
    }
    if (replaced) {
        LOG_ERROR(Render_Vulkan,
                  "Nx2Perf async_pipelines: shader {:016x} worker SPIR-V differs; "
                  "using GPU-thread SPIR-V",
                  shader_hash);
        code.assign(reference.begin(), reference.end());
    }
    return code;
}

/// A compute program's SPIR-V, as EmitPipelineShader emits a graphics stage's
inline std::vector<u32> EmitComputeShader(const Shader::Profile& profile,
                                          Shader::IR::Program& program, u64 shader_hash,
                                          std::span<const u32> reference = {},
                                          bool* used_reference = nullptr) {
    Shader::Backend::Bindings binding;
    return EmitPipelineShader(profile, {}, program, binding, shader_hash, reference,
                              used_reference);
}

/// The SPIR-V of a compute program whose pipeline copied the program's info before emitting it
/// (shader cache v2's deferred emission), and, in `uses_cooperative_matrix`, whether that SPIR-V
/// uses cooperative matrices (which need full subgroups). That is the program's after this
/// emission, or, when a `reference` (Nx2Perf::Verify) replaces a differing emission,
/// `reference_info`'s: the program's info as the reference emission left it. The pipeline's own
/// info is not written: the render thread reads it while the emission runs.
inline std::vector<u32> EmitDeferredComputeShader(const Shader::Profile& profile,
                                                  Shader::IR::Program& program, u64 shader_hash,
                                                  bool& uses_cooperative_matrix,
                                                  std::span<const u32> reference = {},
                                                  const Shader::Info* reference_info = nullptr) {
    // A reference that may replace the emission comes with the results it goes with.
    ASSERT(reference.empty() || reference_info != nullptr);
    bool used_reference{};
    std::vector<u32> code{
        EmitComputeShader(profile, program, shader_hash, reference, &used_reference)};
    uses_cooperative_matrix =
        (used_reference && reference_info ? *reference_info : program.info).uses_cooperative_matrix;
    return code;
}

} // namespace Vulkan
