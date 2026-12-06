// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <vector>

#include "common/common_types.h"
#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/runtime_info.h"

namespace Shader::Backend::SPIRV {

constexpr u32 NUM_TEXTURE_SCALING_WORDS = 4;
constexpr u32 NUM_IMAGE_SCALING_WORDS = 2;
constexpr u32 NUM_TEXTURE_AND_IMAGE_SCALING_WORDS =
    NUM_TEXTURE_SCALING_WORDS + NUM_IMAGE_SCALING_WORDS;

struct RescalingLayout {
    alignas(16) std::array<u32, NUM_TEXTURE_SCALING_WORDS> rescaling_textures;
    alignas(16) std::array<u32, NUM_IMAGE_SCALING_WORDS> rescaling_images;
    u32 down_factor;
};
struct RenderAreaLayout {
    std::array<f32, 4> render_area;
};
constexpr u32 RESCALING_LAYOUT_WORDS_OFFSET = offsetof(RescalingLayout, rescaling_textures);
constexpr u32 RESCALING_LAYOUT_DOWN_FACTOR_OFFSET = offsetof(RescalingLayout, down_factor);
constexpr u32 RENDERAREA_LAYOUT_OFFSET = offsetof(RenderAreaLayout, render_area);
constexpr u32 MESH_EMULATION_RENDER_AREA_OFFSET = sizeof(RescalingLayout);
constexpr u32 MESH_EMULATION_BASE_OFFSET =
    MESH_EMULATION_RENDER_AREA_OFFSET + sizeof(RenderAreaLayout);

[[nodiscard]] std::vector<u32> EmitSPIRV(const Profile& profile, const RuntimeInfo& runtime_info, IR::Program& program, Bindings& bindings);
[[nodiscard]] inline std::vector<u32> EmitSPIRV(const Profile& profile, IR::Program& program) {
    Bindings binding;
    return EmitSPIRV(profile, {}, program, binding);
}

/// Words per lane in the buffer of EmitCooperativeHmmaTest: the guest registers a0 a1 a2 a3 b0 b1
/// c0 c1 as input, then d0 d1 as output.
constexpr u32 COOPERATIVE_HMMA_TEST_LANE_WORDS = 10;

/// A compute shader of one warp running the HMMA.16816.F16 lowering on the registers in its storage
/// buffer (set 0, binding 0), to check at startup that the driver's matrix layout is the expected.
[[nodiscard]] std::vector<u32> EmitCooperativeHmmaTest(u32 spirv_version);

/// The same for the 8x8 tile lowering, with one warp a workgroup: workgroup w reads and writes
/// lanes 32w to 32w + 31 of the buffer, in the layout above.
[[nodiscard]] std::vector<u32> EmitCooperativeHmmaTileTest(u32 spirv_version);

/// Index the emulation writes for every corner of an unused or invalid primitive. The vertex
/// shader clips it before rasterization.
constexpr u32 MESH_EMULATION_UNUSED_VERTEX = ~0U;

/// Mesh emulation without VK_EXT_mesh_shader. The mesh program runs as a compute shader
/// (RuntimeInfo::mesh_as_compute) that writes one block per workgroup to a u32 storage buffer:
/// max_vertices * vertex_lines words (vertex v, line l at v * vertex_lines + l), then
/// max_primitives * PrimitiveVertices() vertex indices (1 for points, 2 for lines, 3 for
/// triangles), then max_primitives * primitive_lines words (primitive p, line l at
/// p * primitive_lines + l).
[[nodiscard]] inline u32 MeshEmulationBlockWords(const MeshInfo& mesh) {
    return mesh.max_vertices * static_cast<u32>(mesh.vertex_lines.size()) +
           mesh.max_primitives *
               (mesh.PrimitiveVertices() + static_cast<u32>(mesh.primitive_lines.size()));
}

/// Vertex shader drawing the emulation's output as a point, line or triangle list of
/// groups * max_primitives * PrimitiveVertices() vertices, with the mesh program's vertex
/// outputs. Points get point_size unless the program writes its own. With a task program
/// (args_binding != ~0) the blocks start at the arguments' MESH_EMULATION_ARGS_BASE.
/// Per-primitive outputs go to every vertex of their primitive, which no other primitive
/// shares, for the fragment shader to read flat (RuntimeInfo::per_primitive_flat): generics at
/// their location, Layer and ViewportIndex as built-ins, and PrimitiveId as a u32 at
/// primitive_id_location (~0 drops it).
[[nodiscard]] std::vector<u32> EmitMeshEmulationVertex(const Profile& profile, const MeshInfo& mesh,
                                                       u32 binding, u32 args_binding,
                                                       bool convert_depth, float point_size = 1.0f,
                                                       u32 primitive_id_location = ~0U);

/// Mesh emulation with a task program: push constants of the distribution pass.
struct MeshEmulationDistributionConstants {
    u32 tasks;              ///< task workgroups of the draw
    u32 payload_words;      ///< words per task in the payload buffer (count at word 1)
    u32 capacity_words;     ///< words of the output arena
    u32 block_words;        ///< output words per mesh workgroup
    u32 vertices_per_group; ///< draw vertices per mesh workgroup
    u32 max_groups;         ///< the device's maxComputeWorkGroupCount[0]
    u32 args_base_words;    ///< this chunk's arguments; the first also holds the draw args
};
/// Words of the distribution's argument buffer: vkCmdDispatchIndirect at 0, the mesh workgroups
/// the tasks asked for at 3, vkCmdDrawIndirect at MESH_EMULATION_DRAW_ARGS_OFFSET, then the
/// draw's first output word in the arena and its task count.
constexpr u32 MESH_EMULATION_ARGS_REQUESTED = 3;
constexpr u32 MESH_EMULATION_DRAW_ARGS_OFFSET = 16;
constexpr u32 MESH_EMULATION_ARGS_BASE = 8;
constexpr u32 MESH_EMULATION_ARGS_TASKS = 9;
constexpr u32 MESH_EMULATION_ARGS_WORDS = 10;

/// Distribution pass (one invocation) between the task and mesh dispatches, set 0: payload
/// buffer (binding 0), offsets (1: first mesh workgroup of each task), arguments (2) and
/// the arena counter (3). A draw can share its argument buffer across chunks, with one indirect
/// draw at the first chunk's draw arguments. Mesh workgroups that do not fit the arena are not
/// dispatched.
[[nodiscard]] std::vector<u32> EmitMeshEmulationDistribution(const Profile& profile);

} // namespace Shader::Backend::SPIRV
