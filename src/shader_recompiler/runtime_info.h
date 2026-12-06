// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <bitset>
#include <map>
#include <optional>
#include <vector>

#include "common/common_types.h"
#include "shader_recompiler/varying_state.h"

namespace Shader {

enum class AttributeType : u8 {
    Float,
    SignedInt,
    UnsignedInt,
    SignedScaled,
    UnsignedScaled,
    Disabled,
};

enum class InputTopology {
    Points,
    Lines,
    LinesAdjacency,
    Triangles,
    TrianglesAdjacency,
};

struct InputTopologyVertices {
    static u32 vertices(InputTopology input_topology) {
        switch (input_topology) {
        case InputTopology::Lines:
            return 2;
        case InputTopology::LinesAdjacency:
            return 4;
        case InputTopology::Triangles:
            return 3;
        case InputTopology::TrianglesAdjacency:
            return 6;
        case InputTopology::Points:
        default:
            return 1;
        }
    }
};

enum class CompareFunction {
    Never,
    Less,
    Equal,
    LessThanEqual,
    Greater,
    NotEqual,
    GreaterThanEqual,
    Always,
};

enum class TessPrimitive {
    Isolines,
    Triangles,
    Quads,
};

enum class TessSpacing {
    Equal,
    FractionalOdd,
    FractionalEven,
};

struct TransformFeedbackVarying {
    u32 buffer{};
    u32 stream{};
    u32 stride{};
    u32 offset{};
    u32 components{};
};

struct RuntimeInfo {
    std::array<AttributeType, 32> generic_input_types{};
    VaryingState previous_stage_stores;
    /// Fragment stage after a mesh program: generic inputs it writes per primitive.
    std::bitset<32> per_primitive_generics{};
    /// Fragment stage after the mesh emulation's vertex shader: per_primitive_generics arrive
    /// flat from each primitive's own vertices instead of as PerPrimitiveEXT inputs.
    bool per_primitive_flat{};
    /// Fragment stage after the mesh emulation's vertex shader: PrimitiveId is the flat input at
    /// this generic location, not the built-in. ~0 when the mesh program writes no PrimitiveId.
    u32 primitive_id_location{~0U};
    bool mesh_primitive_id_base{};
    /// Last pre-rasterization stage: generic outputs the fragment stage reads screen-linear.
    /// They are written times Position.w and the fragment stage reads them perspective-correct
    /// times FragCoord.w, so clipping a primitive close to the camera interpolates them right.
    std::bitset<32> noperspective_outputs{};
    /// Fragment stage: the previous stage writes noperspective_outputs (not a mesh program).
    bool scaled_noperspective_inputs{};
    std::map<IR::Attribute, IR::Attribute> previous_stage_legacy_stores_mapping;

    bool convert_depth_mode{};
    bool force_early_z{};
    /// Fragment stage: float color outputs replace NaN with 0 (EDEN_NX2_NAN_GUARD).
    bool nan_guard_frag_colors{};

    /// Descriptor set of every resource the stage declares (0 normally; per-stage sets for
    /// graphics pipeline libraries: vertex 0, fragment 1).
    u32 descriptor_set{};
    /// Fragment stage: the guest depth buffer is 24-bit UNORM but the host stores it as a float,
    /// so FragDepth is rounded to the 24-bit values the guest would store.
    bool quantize_frag_depth_d24{};

    TessPrimitive tess_primitive{};
    TessSpacing tess_spacing{};
    bool tess_clockwise{};

    InputTopology input_topology{};

    std::optional<float> fixed_state_point_size;
    std::optional<CompareFunction> alpha_test_func;
    float alpha_test_reference{};

    /// Static Y negate value
    bool y_negate{};
    /// Use storage buffers instead of global pointers on GLASM
    bool glasm_use_storage_buffers{};

    /// Transform feedback state for each varying
    std::array<TransformFeedbackVarying, 256> xfb_varyings{};
    u32 xfb_count{0};

    /// Output types for each color attachment
    std::array<AttributeType, 8> color_output_types{};

    /// Dual source blending
    bool dual_source_blend{};

    /// Mesh program on a device without VK_EXT_mesh_shader: emit it as a compute shader that
    /// writes its vertices and primitives to the storage buffer at mesh_output_binding (see
    /// EmitMeshEmulationVertex for the layout), for a vertex shader to draw them.
    bool mesh_as_compute{};
    u32 mesh_output_binding{};
    /// Mesh emulation with a task program (mesh_as_compute on both). The task's compute shader
    /// writes its payload (count at word 1) to the payload buffer, task_payload_words words per
    /// task workgroup. Each mesh workgroup finds its task by a binary search of the offsets
    /// buffer (first mesh workgroup of each task) and copies that task's payload. The arguments
    /// buffer holds the draw's output base and task count (MESH_EMULATION_ARGS_*). ~0 when there
    /// is no task program.
    u32 mesh_task_payload_binding{~0U};
    u32 mesh_task_offsets_binding{~0U};
    u32 mesh_task_args_binding{~0U};
    u32 mesh_task_payload_stride{}; ///< payload buffer words per task workgroup
};

} // namespace Shader
