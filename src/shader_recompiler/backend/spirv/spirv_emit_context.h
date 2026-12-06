// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <bit>
#include <optional>
#include <unordered_map>
#include <vector>

#include <sirit/sirit.h>
#include "common/container/unordered_map.h"
#include "common/container/unordered_set.h"

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/runtime_info.h"
#include "shader_recompiler/shader_info.h"

namespace Shader::Backend::SPIRV {

using Sirit::Id;

class VectorTypes {
public:
    void Define(Sirit::Module& sirit_ctx, Id base_type, std::string_view name);

    [[nodiscard]] Id operator[](size_t size) const noexcept {
        return defs[size - 1];
    }

private:
    std::array<Id, 4> defs{};
};

struct TextureDefinition {
    Id id;
    Id sampled_type;
    Id pointer_type;
    Id image_type;
    u32 count;
    bool is_multisample;
    bool is_integer;
};

struct TextureBufferDefinition {
    Id id;
    u32 count;
};

struct ImageBufferDefinition {
    Id id;
    Id image_type;
    Id pointer_type;
    u32 count;
    bool is_integer;
};

struct ImageDefinition {
    Id id;
    Id image_type;
    Id pointer_type;
    u32 count;
    bool is_integer;
    bool has_read_format{};
};

struct UniformDefinitions {
    Id U8{};
    Id S8{};
    Id U16{};
    Id S16{};
    Id U32{};
    Id F32{};
    Id U32x2{};
    Id U32x4{};

    constexpr static size_t NumElements(Id UniformDefinitions::*member_ptr) {
        if (member_ptr == &UniformDefinitions::U8) {
            return 1;
        }
        if (member_ptr == &UniformDefinitions::S8) {
            return 1;
        }
        if (member_ptr == &UniformDefinitions::U16) {
            return 1;
        }
        if (member_ptr == &UniformDefinitions::S16) {
            return 1;
        }
        if (member_ptr == &UniformDefinitions::U32) {
            return 1;
        }
        if (member_ptr == &UniformDefinitions::F32) {
            return 1;
        }
        if (member_ptr == &UniformDefinitions::U32x2) {
            return 2;
        }
        if (member_ptr == &UniformDefinitions::U32x4) {
            return 4;
        }
        ASSERT(false);
        return 1;
    }

    constexpr static bool IsFloat(Id UniformDefinitions::*member_ptr) {
        if (member_ptr == &UniformDefinitions::F32) {
            return true;
        }
        return false;
    }
};

struct StorageTypeDefinition {
    Id array{};
    Id element{};
};

struct StorageTypeDefinitions {
    StorageTypeDefinition U8{};
    StorageTypeDefinition S8{};
    StorageTypeDefinition U16{};
    StorageTypeDefinition S16{};
    StorageTypeDefinition U32{};
    StorageTypeDefinition U64{};
    StorageTypeDefinition F32{};
    StorageTypeDefinition U32x2{};
    StorageTypeDefinition U32x4{};
};

struct StorageDefinitions {
    Id U8{};
    Id S8{};
    Id U16{};
    Id S16{};
    Id U32{};
    Id F32{};
    Id U64{};
    Id U32x2{};
    Id U32x4{};
};

enum class InputGenericLoadOp {
    None,
    Bitcast,
    SToF,
    UToF,
};

struct InputGenericInfo {
    Id id;
    Id pointer_type;
    Id component_type;
    InputGenericLoadOp load_op;
};

struct GenericElementInfo {
    Id id{};
    u32 first_element{};
    u32 num_components{};
};

struct CooperativeHmmaTypes {
    Id float16{};
    Id float16x2{};
    Id matrix_a{};
    Id matrix_b{};
    Id matrix_c{};
    Id matrix_f32{}; ///< The fp32 accumulator of 8x8 tiles, unset for the other shapes
    Id product{};    ///< The type multiply-adds return
};

class EmitContext final : public Sirit::Module {
public:
    explicit EmitContext(const Profile& profile, const RuntimeInfo& runtime_info,
                         IR::Program& program, Bindings& binding, bool vulkan_memory_model);
    ~EmitContext();

    [[nodiscard]] Id Def(const IR::Value& value);

    /// Workgroup memory loads and stores. GLSL450 keeps workgroup memory coherent within the
    /// workgroup. Under the Vulkan memory model a plain access is private, so each one is
    /// non-private and makes itself visible or available to the workgroup, as glslang does for
    /// GLSL's shared variables.
    [[nodiscard]] Id LoadShared(Id result_type, Id pointer);
    void StoreShared(Id pointer, Id object);
    /// The memory operands LoadShared and StoreShared use under the Vulkan memory model.
    [[nodiscard]] std::array<Sirit::MemoryAccessLiteral, 2> SharedMemoryAccess(
        spv::MemoryAccessMask availability);
    /// Barrier semantics. Under the Vulkan memory model a barrier also makes the writes before it
    /// available and the writes it orders visible.
    [[nodiscard]] Id BarrierSemantics(spv::MemorySemanticsMask semantics);
    /// Workgroup memory semantics of a guest barrier.
    [[nodiscard]] Id GuestBarrierSemantics();
    /// The shared word ConditionalBarrierPass counts branch conditions in.
    [[nodiscard]] Id BarrierVoteWord(Id offset);

    [[nodiscard]] Id BitOffset8(const IR::Value& offset);
    [[nodiscard]] Id BitOffset16(const IR::Value& offset);

    /// Whether this stage has subgroup operations. Mesh emulation runs task and mesh programs
    /// as compute shaders, so they have what compute shaders have.
    [[nodiscard]] bool SupportsSubgroups() const {
        return profile.SupportsSubgroupStage(runtime_info.mesh_as_compute ? Stage::Compute
                                                                          : stage);
    }

    Id Const(u32 value) {
        return CachedConstant(u32_constants, U32[1], value);
    }

    Id Const(u32 element_1, u32 element_2) {
        return ConstantComposite(U32[2], Const(element_1), Const(element_2));
    }

    Id Const(u32 element_1, u32 element_2, u32 element_3) {
        return ConstantComposite(U32[3], Const(element_1), Const(element_2), Const(element_3));
    }

    Id Const(u32 element_1, u32 element_2, u32 element_3, u32 element_4) {
        return ConstantComposite(U32[4], Const(element_1), Const(element_2), Const(element_3),
                                 Const(element_4));
    }

    Id SConst(s32 value) {
        return Constant(S32[1], value);
    }

    Id SConst(s32 element_1, s32 element_2) {
        return ConstantComposite(S32[2], SConst(element_1), SConst(element_2));
    }

    Id SConst(s32 element_1, s32 element_2, s32 element_3) {
        return ConstantComposite(S32[3], SConst(element_1), SConst(element_2), SConst(element_3));
    }

    Id SConst(s32 element_1, s32 element_2, s32 element_3, s32 element_4) {
        return ConstantComposite(S32[4], SConst(element_1), SConst(element_2), SConst(element_3),
                                 SConst(element_4));
    }

    Id Const(f32 value) {
        return CachedConstant(f32_constants, F32[1], value);
    }

    const Profile& profile;
    const RuntimeInfo& runtime_info;
    const bool requires_coherent_global_memory;
    const bool requires_coherent_image_memory;
    /// Set when HMMA lowers to cooperative matrices, which need the Vulkan memory model.
    const bool vulkan_memory_model;
    Stage stage{};

    Id void_id{};
    Id U1{};
    Id U8{};
    Id S8{};
    Id U16{};
    Id S16{};
    Id U64{};
    VectorTypes F32;
    VectorTypes U32;
    VectorTypes S32;
    VectorTypes F16;
    VectorTypes F64;

    Id true_value{};
    Id false_value{};
    Id u32_zero_value{};
    Id f32_zero_value{};

    UniformDefinitions uniform_types;
    StorageTypeDefinitions storage_types;

    Id private_u32{};

    Id shared_u8{};
    Id shared_u16{};
    Id shared_u32{};
    Id shared_u64{};
    Id shared_u32x2{};
    Id shared_u32x4{};

    Id input_f32{};
    Id input_u32{};
    Id input_s32{};

    Id output_f32{};
    Id output_u32{};

    Id image_buffer_type{};
    Id image_u32{};

    std::array<UniformDefinitions, Info::MAX_CBUFS> cbufs{};
    std::array<StorageDefinitions, Info::MAX_SSBOS> ssbos{};
    std::vector<TextureBufferDefinition> texture_buffers;
    std::vector<ImageBufferDefinition> image_buffers;
    std::vector<TextureDefinition> textures;
    std::vector<ImageDefinition> images;

    Id workgroup_id{};
    Id local_invocation_id{};
    Id invocation_id{};
    Id patch_vertices_in{};
    Id sample_id{};
    Id is_helper_invocation{};
    Id subgroup_local_invocation_id{};
    Id subgroup_mask_eq{};
    Id subgroup_mask_lt{};
    Id subgroup_mask_le{};
    Id subgroup_mask_gt{};
    Id subgroup_mask_ge{};
    Id instance_id{};
    Id instance_index{};
    Id base_instance{};
    Id vertex_id{};
    Id vertex_index{};
    Id draw_index{};
    Id base_vertex{};
    Id front_face{};
    Id point_coord{};
    Id tess_coord{};
    Id clip_distances{};
    Id layer{};
    Id viewport_index{};
    Id viewport_mask{};
    Id primitive_id{};

    Id fswzadd_lut_a{};
    Id fswzadd_lut_b{};

    Id indexed_load_func{};
    Id indexed_store_func{};

    Id rescaling_uniform_constant{};
    Id rescaling_push_constants{};
    Id rescaling_textures_type{};
    Id rescaling_images_type{};
    u32 rescaling_textures_member_index{};
    u32 rescaling_images_member_index{};
    u32 rescaling_downfactor_member_index{};
    u32 mesh_base_member_index{};
    u32 texture_rescaling_index{};
    u32 image_rescaling_index{};

    Id render_area_push_constant{};
    u32 render_are_member_index{};

    Id local_memory{};
    u32 local_memory_words{};

    bool uses_explicit_workgroup_layout{};
    Id shared_memory_u8{};
    Id shared_memory_u16{};
    Id shared_memory_u32{};
    Id shared_memory_u64{};
    Id shared_memory_u32x2{};
    Id shared_memory_u32x4{};

    Id shared_memory_u32_type{};

    Id shared_store_u8_func{};
    Id shared_store_u16_func{};
    Id increment_cas_shared{};
    Id barrier_vote_func{};
    Id voted_barrier_func{};
    Id increment_cas_ssbo{};
    Id decrement_cas_shared{};
    Id decrement_cas_ssbo{};
    Id f32_add_cas{};
    Id f16x2_add_cas{};
    Id f16x2_min_cas{};
    Id f16x2_max_cas{};
    Id f32x2_add_cas{};
    Id f32x2_min_cas{};
    Id f32x2_max_cas{};

    Id write_storage_cas_loop_func{};

    // 32-bit global atomics on untracked addresses, routed to the storage buffer holding them.
    enum class GlobalAtomic : size_t {
        IAdd, SMin, UMin, SMax, UMax, Inc, Dec, And, Or, Xor, Exchange, AddF32, Count,
    };
    /// The functions that route global memory accesses among some of the bound storage buffers
    struct GlobalMemoryFunctions {
        Id load_u32{};
        Id load_u32x2{};
        Id load_u32x4{};
        Id write_u32{};
        Id write_u32x2{};
        Id write_u32x4{};
        std::array<Id, static_cast<size_t>(GlobalAtomic::Count)> atomics{};
        Id compare_exchange_u32{};
    };
    /// The first routes among every bound storage buffer, the others among
    /// IR::Program::global_memory_routes
    std::vector<GlobalMemoryFunctions> global_memory_functions;
    std::unordered_map<const IR::Inst*, u32> global_memory_route;
    [[nodiscard]] const GlobalMemoryFunctions& GlobalMemoryFunctionsOf(const IR::Inst& inst) const;

    bool need_input_position_indirect{};
    Id input_position{};
    std::array<InputGenericInfo, 32> input_generics{};
    /// Screen-linear fragment inputs read through perspective interpolation, times FragCoord.w.
    std::array<bool, 32> noperspective_as_smooth_inputs{};

    Id output_point_size{};
    Id output_position{};
    std::array<std::array<GenericElementInfo, 4>, 32> output_generics{};

    Id output_tess_level_outer{};
    Id output_tess_level_inner{};
    std::array<Id, 30> patches{};

    std::array<Id, 8> frag_color{};
    Id sample_mask{};
    Id frag_depth{};

    std::array<Id, 2> software_matrix_functions{};
    std::optional<CooperativeHmmaTypes> cooperative_hmma; ///< Set when a program lowers HMMA to it
    /// Set when HMMA runs through shared memory on 16x16x16 matrices or 8x8 tiles: each 32-lane
    /// subgroup owns 384 words (16x16x16: A, B and C/D of 16x16 fp16) or 256 words (8x8 tiles:
    /// 16x16 A, 16x8 B and C/D) of shared memory from this word.
    std::optional<u32> tensor_scratch_word;
    u32 tensor_scratch_warps{}; ///< The 32-lane warps tensor_scratch_word reserves for
    Id tensor_subgroup_id{};
    /// Set when the software matrix helpers stage their operands in shared memory: 48 uvec4 a
    /// 32-lane subgroup, A's 16 rows then B's 8 columns, 2 uvec4 each.
    Id software_hmma_stage{};
    /// The software matrix functions round to fp16 with a native conversion, which needs the
    /// entry point's fp16 round-to-nearest-even and denorm preserve modes.
    bool native_half_rounding{};
    std::vector<Id> interfaces;
    std::vector<std::pair<u32, spv::Op>> opcode_rewrites;

    // Task and mesh programs. Their stage buffer: the task's output region is the task payload
    // (the mesh stage's input region); the mesh output regions live in workgroup memory until
    // the epilogue copies them to the outputs. The two mesh instructions Sirit lacks are emitted
    // as OpStore markers with these operands and replaced after assembly (PatchMeshInstructions).
    struct MeshLineTarget {
        Id variable;    ///< arrayed output
        u32 element;    ///< vector element, or ~0 for a scalar output
        bool is_float;  ///< bitcast the stage buffer word to F32
    };
    Id mesh_payload{};
    Id mesh_payload_u32{};  ///< pointer type to one payload word
    Id mesh_attributes{};
    Id mesh_map{};
    Id mesh_primitive_count{};
    Id mesh_shared_u32{};   ///< pointer type to one workgroup word
    Id mesh_primitive_indices{};
    Id mesh_cull_primitive{};
    Id mesh_point_size{}; ///< PointSize output array of a mesh program, if any
    MeshInfo mesh_info{};
    u32 mesh_threads{};
    u32 mesh_attribute_words{};
    u32 mesh_map_bytes{};
    u32 mesh_primitive_base{}; ///< first word of the per-primitive groups
    std::vector<MeshLineTarget> mesh_vertex_targets;
    std::vector<MeshLineTarget> mesh_primitive_targets;
    std::array<Id, 2> mesh_outputs_marker{};
    std::array<Id, 4> mesh_tasks_marker{};
    /// Mesh emulation (RuntimeInfo::mesh_as_compute): the output storage buffer and the
    /// pointer type to one of its words.
    Id mesh_output_buffer{};
    Id mesh_output_u32{};
    // With a task program: its payload, offset and argument buffers (RuntimeInfo), and the mesh
    // workgroup's index within its task (what the mesh program reads at input address 0).
    Id mesh_task_payload_buffer{};
    Id mesh_task_offsets_buffer{};
    Id mesh_task_args_buffer{};
    Id mesh_task_lookup{};
    Id mesh_group_index{};

    Id compute_mesh_prologue{};
    /// NumWorkgroups of a native mesh program (Profile::has_broken_mesh_user_sgprs only).
    Id mesh_num_workgroups{};

    Id load_const_func_u8{};
    Id load_const_func_u16{};
    Id load_const_func_u32{};
    Id load_const_func_f32{};
    Id load_const_func_u32x2{};
    Id load_const_func_u32x4{};

    // Sirit::Id doesn't play nice with *::set<>
    ::Common::unordered_set<u32> non_uniform_ids;

    bool uses_nonuniform_sampled_image{};
    bool uses_nonuniform_storage_image{};
    bool uses_nonuniform_uniform_texel_buffer{};
    bool uses_nonuniform_storage_texel_buffer{};

private:
    /// Sirit deduplicates constants, but by hashing a freshly allocated copy of their words on
    /// every call; immediates are emitted over and over, so remember the ids of scalar constants.
    /// Keys are bit patterns, like Sirit's (0.0f and -0.0f, and NaN payloads, stay distinct).
    template <typename T>
    Id CachedConstant(::Common::unordered_map<u32, Id>& cache, Id type, T value) {
        const auto [it, is_new]{cache.try_emplace(std::bit_cast<u32>(value))};
        if (is_new) {
            it->second = Constant(type, value);
        }
        return it->second;
    }

    ::Common::unordered_map<u32, Id> u32_constants;
    ::Common::unordered_map<u32, Id> f32_constants;

    void DefineCommonTypes(const Info& info);
    void DefineCommonConstants();
    void DefineInterfaces(const IR::Program& program);
    void DefineLocalMemory(const IR::Program& program);
    void DefineSharedMemory(const IR::Program& program);
    void DefineSharedMemoryFunctions(const IR::Program& program);
    void DefineBarrierVoteFunctions(const IR::Program& program);
    void DefineConstantBuffers(const Info& info, u32& binding);
    void DefineConstantBufferIndirectFunctions(const Info& info);
    void DefineStorageBuffers(const Info& info, u32& binding);
    void DefineTextureBuffers(const Info& info, u32& binding);
    void DefineImageBuffers(const Info& info, u32& binding);
    void DefineTextures(const Info& info, u32& binding, u32& separate_binding, u32& scaling_index);
    void DefineImages(const Info& info, u32& binding, u32& scaling_index);
    void DefineAttributeMemAccess(const Info& info);
    void DefineWriteStorageCasLoopFunction(const Info& info);
    void DefineGlobalMemoryFunctions(const IR::Program& program);
    void DefineRescalingInput(const Info& info);
    bool UsesMeshPushConstants() const noexcept {
        return runtime_info.mesh_as_compute || runtime_info.mesh_primitive_id_base;
    }
    void DefineRescalingInputPushConstant(bool mesh_render_area = false);
    void DefineRescalingInputUniformConstant();
    void DefineRenderArea(const Info& info);

    void DefineInputs(const IR::Program& program);
    void DefineOutputs(const IR::Program& program);
    void DefineMesh(const IR::Program& program);
    void DefineMeshEmulationOutput();
    void DefineMeshTaskLookup();
    void DefineComputeMeshPrologue();
};

} // namespace Shader::Backend::SPIRV
