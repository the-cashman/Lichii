// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <optional>
#include <unordered_map>
#include <vector>

#include <boost/container/small_vector.hpp>

#include "common/cityhash.h"
#include "common/common_types.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/shader_info.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/surface.h"
#include "video_core/texture_cache/types.h"
#include "video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {

using Shader::Backend::SPIRV::NUM_TEXTURE_AND_IMAGE_SCALING_WORDS;

[[nodiscard]] inline std::optional<PixelFormat> PixelFormatFromImageFormat(
    Shader::ImageFormat format) {
    switch (format) {
    case Shader::ImageFormat::Typeless:
        return std::nullopt;
    case Shader::ImageFormat::R8_UINT:
        return PixelFormat::R8_UINT;
    case Shader::ImageFormat::R8_SINT:
        return PixelFormat::R8_SINT;
    case Shader::ImageFormat::R16_UINT:
        return PixelFormat::R16_UINT;
    case Shader::ImageFormat::R16_SINT:
        return PixelFormat::R16_SINT;
    case Shader::ImageFormat::R32_UINT:
        return PixelFormat::R32_UINT;
    case Shader::ImageFormat::R32G32_UINT:
        return PixelFormat::R32G32_UINT;
    case Shader::ImageFormat::R32G32B32A32_UINT:
        return PixelFormat::R32G32B32A32_UINT;
    }
    return std::nullopt;
}

[[nodiscard]] inline VkDeviceSize DescriptorSizeForType(const Device& device,
                                                        VkDescriptorType type) {
    const auto& props = device.DescriptorBufferProperties();
    const bool robust = device.IsRobustBufferAccessEnabled();
    switch (type) {
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
        return robust ? props.robustUniformBufferDescriptorSize : props.uniformBufferDescriptorSize;
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
        return robust ? props.robustStorageBufferDescriptorSize : props.storageBufferDescriptorSize;
    case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        return robust ? props.robustUniformTexelBufferDescriptorSize
                      : props.uniformTexelBufferDescriptorSize;
    case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
        return robust ? props.robustStorageTexelBufferDescriptorSize
                      : props.storageTexelBufferDescriptorSize;
    case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
        return props.combinedImageSamplerDescriptorSize;
    case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
        return props.storageImageDescriptorSize;
    default:
        return 0;
    }
}

struct DescriptorBufferBinding {
    VkDescriptorType type;
    u32 count;
    VkDeviceSize offset;
    VkDeviceSize stride;
};

struct DescriptorBufferLayout {
    VkDeviceSize size{};
    boost::container::small_vector<DescriptorBufferBinding, 32> bindings;

    [[nodiscard]] bool Empty() const noexcept {
        return bindings.empty();
    }
};

inline void WriteDescriptorBuffer(const Device& device, const DescriptorBufferLayout& layout,
                                  const DescriptorUpdateEntry* payload, u8* host) {
    const vk::Device& dev = device.GetLogical();
    for (const DescriptorBufferBinding& binding : layout.bindings) {
        for (u32 index = 0; index < binding.count; ++index) {
            const DescriptorUpdateEntry& entry = *(payload++);
            const VkDescriptorAddressInfoEXT address_info{
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT,
                .pNext = nullptr,
                .address = entry.address.address,
                .range = entry.address.range,
                .format = entry.address.format,
            };
            VkDescriptorGetInfoEXT get_info{
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
                .pNext = nullptr,
                .type = binding.type,
                .data{},
            };
            switch (binding.type) {
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
                get_info.data.pUniformBuffer = &address_info;
                break;
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
                get_info.data.pStorageBuffer = &address_info;
                break;
            case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
                get_info.data.pUniformTexelBuffer = &address_info;
                break;
            case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
                get_info.data.pStorageTexelBuffer = &address_info;
                break;
            case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
                get_info.data.pCombinedImageSampler = &entry.image;
                break;
            case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
                get_info.data.pStorageImage = &entry.image;
                break;
            default:
                continue;
            }
            dev.GetDescriptorEXT(get_info, binding.stride,
                                 host + binding.offset + index * binding.stride);
        }
    }
}

[[nodiscard]] inline u32 NumDescriptorEntries(const Shader::Info& info) {
    return Shader::NumDescriptors(info.constant_buffer_descriptors) +
           Shader::NumDescriptors(info.storage_buffers_descriptors) +
           Shader::NumDescriptors(info.texture_buffer_descriptors) +
           Shader::NumDescriptors(info.image_buffer_descriptors) +
           Shader::NumDescriptors(info.texture_descriptors) +
           Shader::NumDescriptors(info.image_descriptors);
}

/// Whether graphics programs keep large texture arrays in descriptor set 1
/// (Shader::IsSeparateTextureArray): the shader profile and every layout follow this.
/// EDEN_NX2_NO_SEPARATE_ARRAYS=1 keeps them in set 0. Not with update-after-bind pools, whose
/// limits are counted over the whole layout.
[[nodiscard]] inline bool UsesSeparateTextureArrays(const Device& device) {
    static const bool disabled = [] {
        const char* const value = std::getenv("EDEN_NX2_NO_SEPARATE_ARRAYS");
        return value != nullptr && value[0] != '\0' && value[0] != '0';
    }();
    return !disabled && !device.UpdateAfterBindSampledLimits();
}

/// Whether a stage with these flags keeps its large texture arrays in set 1.
[[nodiscard]] inline bool StageSeparatesTextureArrays(VkShaderStageFlags stage) noexcept {
    return (stage & (VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_TASK_BIT_EXT |
                     VK_SHADER_STAGE_MESH_BIT_EXT)) == 0;
}

class DescriptorLayoutBuilder {
public:
    DescriptorLayoutBuilder(const Device& device_)
        : device{&device_}, separate_arrays{UsesSeparateTextureArrays(device_)} {}

    /// Whether the layout exceeds the core descriptor limits, which only sets from an
    /// update-after-bind pool may do: they count against the larger limits of such pools.
    bool UsesUpdateAfterBindPool() const {
        return device->UpdateAfterBindSampledLimits() &&
               ExceedsSampledDescriptorLimits(std::span(bindings.data(), bindings.size()),
                                              device->CoreSampledLimits());
    }

    bool CanUsePushDescriptor() const noexcept {
        if (!device->IsKhrPushDescriptorSupported() ||
            num_descriptors > device->MaxPushDescriptors() || UsesUpdateAfterBindPool()) {
            return false;
        }
        return !device->IsExtDescriptorBufferSupported() ||
               device->DescriptorBufferProperties().bufferlessPushDescriptors;
    }

    bool CanUseDescriptorBuffer() const noexcept {
        const auto& props = device->DescriptorBufferProperties();
        if (!device->IsExtDescriptorBufferSupported() || bindings.empty() ||
            !props.combinedImageSamplerDescriptorSingleArray || UsesUpdateAfterBindPool()) {
            return false;
        }
        return !props.bufferlessPushDescriptors || !CanUsePushDescriptor();
    }

    DescriptorBufferLayout MakeDescriptorBufferLayout(VkDescriptorSetLayout layout) const {
        DescriptorBufferLayout result;
        if (!layout) {
            return result;
        }
        const vk::Device& dev = device->GetLogical();
        result.size = dev.GetDescriptorSetLayoutSizeEXT(layout);
        result.bindings.reserve(bindings.size());
        for (const VkDescriptorSetLayoutBinding& entry : bindings) {
            result.bindings.push_back(DescriptorBufferBinding{
                .type = entry.descriptorType,
                .count = entry.descriptorCount,
                .offset = dev.GetDescriptorSetLayoutBindingOffsetEXT(layout, entry.binding),
                .stride = DescriptorSizeForType(*device, entry.descriptorType),
            });
        }
        return result;
    }

    vk::DescriptorSetLayout CreateDescriptorSetLayout(bool use_push_descriptor,
                                                      bool use_descriptor_buffer = false) const {
        if (bindings.empty() && separate_bindings.empty()) {
            return nullptr;
        }
        VkDescriptorSetLayoutCreateFlags flags = 0;
        if (use_push_descriptor) {
            flags |= VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        }
        if (use_descriptor_buffer) {
            flags |= VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
        }
        if (!use_push_descriptor && !use_descriptor_buffer && UsesUpdateAfterBindPool()) {
            flags |= VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        }
        boost::container::small_vector<VkDescriptorBindingFlags, 32> binding_flags;
        VkDescriptorSetLayoutBindingFlagsCreateInfo binding_flags_ci{};
        const void* pnext = nullptr;
        if (!use_push_descriptor && device->IsDescriptorBindingPartiallyBoundSupported()) {
            binding_flags.assign(bindings.size(), VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT);
            binding_flags_ci = {
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
                .pNext = nullptr,
                .bindingCount = static_cast<u32>(binding_flags.size()),
                .pBindingFlags = binding_flags.data(),
            };
            pnext = &binding_flags_ci;
        }
        return device->GetLogical().CreateDescriptorSetLayout({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .pNext = pnext,
            .flags = flags,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        });
    }

    vk::DescriptorUpdateTemplate CreateTemplate(VkDescriptorSetLayout descriptor_set_layout,
                                                VkPipelineLayout pipeline_layout,
                                                bool use_push_descriptor) const {
        if (entries.empty()) {
            return nullptr;
        }
        const VkDescriptorUpdateTemplateType type =
            use_push_descriptor ? VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR
                                : VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET;
        return device->GetLogical().CreateDescriptorUpdateTemplate({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .descriptorUpdateEntryCount = static_cast<u32>(entries.size()),
            .pDescriptorUpdateEntries = entries.data(),
            .templateType = type,
            .descriptorSetLayout = descriptor_set_layout,
            .pipelineBindPoint =
                is_compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS,
            .pipelineLayout = pipeline_layout,
            .set = 0,
        });
    }

    vk::DescriptorSetLayout CreateSeparateSetLayout() const {
        if (separate_bindings.empty()) {
            return nullptr;
        }
        return device->GetLogical().CreateDescriptorSetLayout({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .bindingCount = static_cast<u32>(separate_bindings.size()),
            .pBindings = separate_bindings.data(),
        });
    }

    vk::PipelineLayout CreatePipelineLayout(VkDescriptorSetLayout descriptor_set_layout,
                                            VkDescriptorSetLayout separate_set_layout = nullptr) const {
        using Shader::Backend::SPIRV::RenderAreaLayout;
        using Shader::Backend::SPIRV::RescalingLayout;
        const u32 size_offset = is_compute ? sizeof(RescalingLayout::down_factor) : 0u;
        const VkPushConstantRange range{
            .stageFlags = static_cast<VkShaderStageFlags>(
                is_compute ? VK_SHADER_STAGE_COMPUTE_BIT
                : mesh_emulation
                    ? VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT
                    : (uses_mesh ? VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_TASK_BIT_EXT |
                                       VK_SHADER_STAGE_MESH_BIT_EXT
                                 : VK_SHADER_STAGE_ALL_GRAPHICS)),
            .offset = 0,
            .size = mesh_emulation
                        ? Shader::Backend::SPIRV::MESH_EMULATION_BASE_OFFSET +
                              static_cast<u32>(sizeof(u32))
                        : static_cast<u32>(sizeof(RescalingLayout)) - size_offset +
                              static_cast<u32>(sizeof(RenderAreaLayout)),
        };
        if (separate_set_layout) {
            const std::array set_layouts{descriptor_set_layout, separate_set_layout};
            return device->GetLogical().CreatePipelineLayout({
                .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .setLayoutCount = 2,
                .pSetLayouts = set_layouts.data(),
                .pushConstantRangeCount = 1,
                .pPushConstantRanges = &range,
            });
        }
        return device->GetLogical().CreatePipelineLayout({
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .setLayoutCount = descriptor_set_layout ? 1U : 0U,
            .pSetLayouts = descriptor_set_layout ? &descriptor_set_layout : nullptr,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &range,
        });
    }

    /// The set and pipeline layouts from the cache, made on the first pipeline with these
    /// bindings, set flags and push constant range.
    const PipelineLayoutCache::Entry& GetLayouts(PipelineLayoutCache& cache,
                                                 bool use_push_descriptor,
                                                 bool use_descriptor_buffer = false) const {
        std::vector<u32> key{PipelineLayoutCache::MakeKey(
            use_push_descriptor, use_descriptor_buffer, is_compute, uses_mesh, mesh_emulation,
            std::span(bindings.data(), bindings.size()))};
        if (!separate_bindings.empty()) {
            key.push_back(~0U);
            for (const VkDescriptorSetLayoutBinding& entry : separate_bindings) {
                key.insert(key.end(), {entry.binding, entry.descriptorCount, entry.stageFlags});
            }
        }
        return cache.Get(std::move(key), [&] {
            PipelineLayoutCache::Entry entry;
            entry.set = CreateDescriptorSetLayout(use_push_descriptor, use_descriptor_buffer);
            entry.separate_set = CreateSeparateSetLayout();
            entry.pipeline = CreatePipelineLayout(*entry.set, *entry.separate_set);
            return entry;
        });
    }

    /// Mesh emulation: a graphics pipeline layout whose mesh program runs as a compute shader
    /// (its bindings carry VK_SHADER_STAGE_COMPUTE_BIT and so does the push constant range).
    void EnableMeshEmulation() noexcept {
        mesh_emulation = true;
    }

    /// Mesh emulation: the output storage buffer the compute shader writes and the vertex
    /// shader reads, at an explicit binding (after every program's bindings).
    void AddMeshEmulationOutput(u32 output_binding) {
        bindings.push_back({
            .binding = output_binding,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_COMPUTE_BIT,
            .pImmutableSamplers = nullptr,
        });
        entries.push_back({
            .dstBinding = output_binding,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .offset = offset,
            .stride = sizeof(DescriptorUpdateEntry),
        });
        binding = (std::max)(binding, output_binding + 1);
        ++num_descriptors;
        offset += sizeof(DescriptorUpdateEntry);
    }

    /// Update template entries start at this entry of the descriptor payload (the second stage
    /// of a library pipeline has its own set but shares the payload).
    void SetFirstEntry(size_t entry_index) noexcept {
        offset = entry_index * sizeof(DescriptorUpdateEntry);
    }

    [[nodiscard]] u32 NumDescriptors() const noexcept {
        return num_descriptors;
    }

    void Add(const Shader::Info& info, VkShaderStageFlags stage) {
        is_compute |= (stage & VK_SHADER_STAGE_COMPUTE_BIT) != 0 && !mesh_emulation;
        uses_mesh |= (stage & (VK_SHADER_STAGE_TASK_BIT_EXT | VK_SHADER_STAGE_MESH_BIT_EXT)) != 0;

        Add(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, stage, info.constant_buffer_descriptors);
        Add(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, stage, info.storage_buffers_descriptors);
        Add(VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, stage, info.texture_buffer_descriptors);
        Add(VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, stage, info.image_buffer_descriptors);
        if (separate_arrays && StageSeparatesTextureArrays(stage)) {
            AddTextures(stage, info.texture_descriptors);
        } else {
            Add(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, stage, info.texture_descriptors);
        }
        Add(VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, stage, info.image_descriptors);
    }

    /// Set 1: the large texture arrays, in binding order, with the descriptors they hold.
    struct SeparateArray {
        u32 binding;
        u32 count;
    };
    [[nodiscard]] std::span<const SeparateArray> SeparateArrays() const noexcept {
        return {separate_arrays_list.data(), separate_arrays_list.size()};
    }
    [[nodiscard]] std::span<const VkDescriptorSetLayoutBinding> SeparateBindings() const noexcept {
        return {separate_bindings.data(), separate_bindings.size()};
    }

private:
    void AddTextures(VkShaderStageFlags stage, const Shader::TextureDescriptors& descriptors) {
        for (const auto& desc : descriptors) {
            if (!Shader::IsSeparateTextureArray(desc)) {
                Add(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, stage, std::span(&desc, 1));
                continue;
            }
            const u32 separate_binding = static_cast<u32>(separate_bindings.size());
            separate_bindings.push_back({
                .binding = separate_binding,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .descriptorCount = desc.count,
                .stageFlags = stage,
                .pImmutableSamplers = nullptr,
            });
            separate_arrays_list.push_back({separate_binding, desc.count});
        }
    }

    template <typename Descriptors>
    void Add(VkDescriptorType type, VkShaderStageFlags stage, const Descriptors& descriptors) {
        const size_t num{descriptors.size()};
        for (size_t i = 0; i < num; ++i) {
            bindings.push_back({
                .binding = binding,
                .descriptorType = type,
                .descriptorCount = descriptors[i].count,
                .stageFlags = stage,
                .pImmutableSamplers = nullptr,
            });
            entries.push_back({
                .dstBinding = binding,
                .dstArrayElement = 0,
                .descriptorCount = descriptors[i].count,
                .descriptorType = type,
                .offset = offset,
                .stride = sizeof(DescriptorUpdateEntry),
            });
            ++binding;
            num_descriptors += descriptors[i].count;
            offset += sizeof(DescriptorUpdateEntry) * descriptors[i].count;
        }
    }

    const Device* device{};
    bool separate_arrays{};
    bool is_compute{};
    bool uses_mesh{};
    bool mesh_emulation{};
    boost::container::small_vector<VkDescriptorSetLayoutBinding, 4> separate_bindings;
    boost::container::small_vector<SeparateArray, 4> separate_arrays_list;
    boost::container::small_vector<VkDescriptorSetLayoutBinding, 32> bindings;
    boost::container::small_vector<VkDescriptorUpdateTemplateEntry, 32> entries;
    u32 binding{};
    u32 num_descriptors{};
    size_t offset{};
};

class RescalingPushConstant {
public:
    explicit RescalingPushConstant() noexcept {}

    void PushTexture(bool is_rescaled) noexcept {
        *texture_ptr |= is_rescaled ? texture_bit : 0u;
        texture_bit <<= 1u;
        if (texture_bit == 0u) {
            texture_bit = 1u;
            ++texture_ptr;
        }
    }

    void PushImage(bool is_rescaled) noexcept {
        *image_ptr |= is_rescaled ? image_bit : 0u;
        image_bit <<= 1u;
        if (image_bit == 0u) {
            image_bit = 1u;
            ++image_ptr;
        }
    }

    const std::array<u32, NUM_TEXTURE_AND_IMAGE_SCALING_WORDS>& Data() const noexcept {
        return words;
    }

    /// Continues at these texture/image bit indices (per-stage bases of library pipelines).
    void Seek(u32 texture_index, u32 image_index) noexcept {
        texture_ptr = words.data() + texture_index / 32;
        texture_bit = 1u << (texture_index % 32);
        image_ptr = words.data() + Shader::Backend::SPIRV::NUM_TEXTURE_SCALING_WORDS + image_index / 32;
        image_bit = 1u << (image_index % 32);
    }

    /// The words of an earlier draw's pushes (delta draws); push no more.
    void Assign(const std::array<u32, NUM_TEXTURE_AND_IMAGE_SCALING_WORDS>& data) noexcept {
        words = data;
    }

private:
    std::array<u32, NUM_TEXTURE_AND_IMAGE_SCALING_WORDS> words{};
    u32* texture_ptr{words.data()};
    u32* image_ptr{words.data() + Shader::Backend::SPIRV::NUM_TEXTURE_SCALING_WORDS};
    u32 texture_bit{1u};
    u32 image_bit{1u};
};

class RenderAreaPushConstant {
public:
    bool uses_render_area{};
    std::array<f32, 4> words{};
};

/// Whether a depth-compare sample of image_view is undefined and its handle garbage: its format
/// has no depth comparison on this device (what the sample returns then differs between vendors)
/// and it is an integer or block-compressed color texture, or its handle was read from memory (a
/// handle program). A single-channel color texture with a cbuf handle may be one a game compares
/// on purpose, and keeps its view.
[[nodiscard]] inline bool IsUncomparable(const ImageView& image_view, bool read_from_memory) {
    if (image_view.SupportsDepthComparison()) {
        return false;
    }
    const VideoCore::Surface::PixelFormat format{image_view.format};
    return read_from_memory || VideoCore::Surface::IsPixelFormatInteger(format) ||
           VideoCore::Surface::IsPixelFormatASTC(format) ||
           VideoCore::Surface::IsPixelFormatBCn(format) ||
           VideoCore::Surface::IsPixelFormatETC2(format);
}

/// PushImageDescriptors: the entries a large array of view and sampler pairs pushed.
struct KeptArrayDescriptors {
    std::vector<u64> pairs;
    std::vector<DescriptorUpdateEntry> entries;
    u64 kind{};
    u64 removal_serial{};
    u64 scale_epoch{};
    u64 sampler_changes{};
    const void* sampler_table{};
    u64 serial{};    ///< Changes whenever the entries do
    u64 last_draw{}; ///< SeparateArrayRefs::draw of the last draw that took them
    bool rescaled{};
    bool valid{};
};

/// PushImageDescriptors' per-descriptor table of resolved view and sampler pairs.
struct SampledDescriptorMemo {
    struct Entry {
        VkImageView view;
        VkSampler sampler;
        bool rescaled;
    };
    static constexpr u32 SIZE = 8192;
    std::array<u32, SIZE> stamps{};
    std::array<u64, SIZE> keys{};
    std::array<Entry, SIZE> entries{};
    u32 stamp{};
};

/// The large texture arrays of a draw's set 1, in binding order: each array's entries and the
/// serial its kept entries had when written (a new serial whenever they change).
struct SeparateArrayRefs {
    struct Ref {
        u64 serial;
        const std::vector<DescriptorUpdateEntry>* entries;
    };
    boost::container::small_vector<Ref, 8> arrays;
    u64 draw{}; ///< Nonzero: keeps the arrays it refers to from eviction while it is filled
    /// In: per array in order, a number the same exactly when its views and samplers are
    /// (TextureCache fill serials), or 0 when unknown: then they are compared.
    boost::container::small_vector<u64, 8> keys;
    size_t next_key{};
};

/// `separate`: the stage keeps its large texture arrays in set 1; their entries go there.
inline void PushImageDescriptors(TextureCache& texture_cache,
                                 GuestDescriptorQueue& guest_descriptor_queue,
                                 const Shader::Info& info, RescalingPushConstant& rescaling,
                                 const VideoCommon::SamplerId*& samplers,
                                 const VideoCommon::ImageViewInOut*& views,
                                 SeparateArrayRefs* separate = nullptr) {
    const u32 num_texture_buffers = Shader::NumDescriptors(info.texture_buffer_descriptors);
    const u32 num_image_buffers = Shader::NumDescriptors(info.image_buffer_descriptors);
    views += num_texture_buffers;
    views += num_image_buffers;
    const bool rescaling_active = texture_cache.IsRescaling();
    using SampledEntry = SampledDescriptorMemo::Entry;
    for (const auto& desc : info.texture_descriptors) {
        bool is_rescaled{};
        const auto resolve = [&](VideoCommon::ImageViewId image_view_id,
                                 VideoCommon::SamplerId sampler_id) -> SampledEntry {
            ImageView* image_view{&texture_cache.GetImageView(image_view_id)};
            if (desc.is_depth && image_view_id != VideoCommon::NULL_IMAGE_VIEW_ID &&
                IsUncomparable(*image_view, desc.handle_program != ~0U)) {
                image_view = &texture_cache.GetImageView(VideoCommon::NULL_IMAGE_VIEW_ID);
            }
            VkImageView vk_image_view{image_view->Handle(desc.type)};
            if (vk_image_view == VK_NULL_HANDLE) {
                const VkImageView null_image_view{
                    texture_cache.GetImageView(VideoCommon::NULL_IMAGE_VIEW_ID).Handle(desc.type)};
                if (null_image_view != VK_NULL_HANDLE) {
                    vk_image_view = null_image_view;
                }
            }
            Sampler& sampler{texture_cache.GetSampler(sampler_id)};
            return {vk_image_view, sampler.HandleFor(*image_view, desc.is_depth),
                    rescaling_active && texture_cache.IsRescaling(*image_view)};
        };
        if (Shader::IsSeparateTextureArray(desc)) {
            const bool stable_samplers = texture_cache.GetRuntime().OcarinaFsrLodBias() == 0.0f;
            // The same array of views and samplers (the same table bound to many draws) takes
            // the entries it had before, while no view went away, no image changed its scale
            // and the sampler table is the same. In set 1 (`separate`) they go to the draw's
            // set 1 instead of its set 0 entries.
            static thread_local std::vector<u64> pairs;
            static thread_local std::unordered_map<u64, KeptArrayDescriptors> kept_arrays;
            static thread_local std::unordered_map<u64, std::pair<u64, u64>> kept_by_fill;
            static std::atomic<u64> next_serial{};
            const u64 kind = (u64{static_cast<u32>(desc.type)} << 2) | (desc.is_depth ? 1 : 0) |
                             (desc.handle_program != ~0U ? 2 : 0);
            const u64 fill_key =
                separate != nullptr && separate->next_key < separate->keys.size()
                    ? separate->keys[separate->next_key++]
                    : 0;
            const u64 fill_lookup = (fill_key * 0x9E3779B97F4A7C15ULL) ^ kind;
            const auto fresh = [&](const KeptArrayDescriptors& kept) {
                return stable_samplers && kept.valid && kept.kind == kind &&
                       kept.removal_serial == texture_cache.ImageViewRemovalSerial() &&
                       kept.scale_epoch == texture_cache.ScaleEpoch() &&
                       kept.sampler_table == texture_cache.GraphicsSamplerTableKey() &&
                       kept.sampler_changes == texture_cache.GraphicsSamplerTableChanges();
            };
            u64 array_key{};
            bool linked{};
            if (fill_key != 0) {
                // The same fill serial: the same views and samplers as when it was linked.
                if (const auto link = kept_by_fill.find(fill_lookup); link != kept_by_fill.end()) {
                    const auto [key, serial] = link->second;
                    if (const auto it = kept_arrays.find(key);
                        it != kept_arrays.end() && it->second.serial == serial && fresh(it->second)) {
                        array_key = key;
                        linked = true;
                    }
                }
            }
            if (!linked) {
                pairs.resize(desc.count);
                for (u32 index = 0; index < desc.count; ++index) {
                    pairs[index] = (u64{views[index].id.index} << 32) | samplers[index].index;
                }
                array_key = Common::CityHash64(reinterpret_cast<const char*>(pairs.data()),
                                               pairs.size() * sizeof(u64)) ^
                            (kind * 0x9E3779B97F4A7C15ULL);
                for (auto it = kept_arrays.find(array_key);
                     it != kept_arrays.end() &&
                     (it->second.kind != kind || it->second.pairs != pairs);
                     it = kept_arrays.find(array_key)) {
                    ++array_key;
                }
            }
            const u64 draw = separate != nullptr ? separate->draw : 0;
            if (kept_arrays.size() >= 64 && !kept_arrays.contains(array_key)) {
                // Arrays this draw took stay: `separate` points at their entries.
                std::erase_if(kept_arrays, [draw](const auto& item) {
                    return draw == 0 || item.second.last_draw != draw;
                });
            }
            KeptArrayDescriptors& kept = kept_arrays[array_key];
            if (!linked && !(fresh(kept) && kept.pairs == pairs)) {
                // Large arrays repeat few view and sampler pairs (Kirby Air Riders: ~410
                // textures in 4,096 elements a draw); within one descriptor the entry depends on
                // the pair alone.
                using Memo = SampledDescriptorMemo;
                static thread_local std::unique_ptr<Memo> memo_storage;
                if (!memo_storage) {
                    memo_storage = std::make_unique<Memo>();
                }
                Memo& memo = *memo_storage;
                if (++memo.stamp == 0) {
                    memo.stamps.fill(0);
                    memo.stamp = 1;
                }
                kept.entries.resize(desc.count);
                for (u32 index = 0; index < desc.count; ++index) {
                    const u64 key = pairs[index];
                    u32 slot = static_cast<u32>((key * 0x9E3779B97F4A7C15ULL) >> 51);
                    while (memo.stamps[slot] == memo.stamp && memo.keys[slot] != key) {
                        slot = (slot + 1) & (Memo::SIZE - 1);
                    }
                    if (memo.stamps[slot] != memo.stamp) {
                        memo.stamps[slot] = memo.stamp;
                        memo.keys[slot] = key;
                        memo.entries[slot] = resolve(views[index].id, samplers[index]);
                    }
                    const SampledEntry& entry = memo.entries[slot];
                    kept.entries[index] = VkDescriptorImageInfo{
                        .sampler = entry.sampler,
                        .imageView = entry.view,
                        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                    };
                    is_rescaled |= entry.rescaled;
                }
                kept.pairs = pairs;
                kept.kind = kind;
                kept.rescaled = is_rescaled;
                kept.removal_serial = texture_cache.ImageViewRemovalSerial();
                kept.scale_epoch = texture_cache.ScaleEpoch();
                kept.sampler_table = texture_cache.GraphicsSamplerTableKey();
                kept.sampler_changes = texture_cache.GraphicsSamplerTableChanges();
                kept.serial = next_serial.fetch_add(1, std::memory_order_relaxed) + 1;
                kept.valid = true;
            }
            kept.last_draw = draw;
            if (fill_key != 0 && !linked) {
                if (kept_by_fill.size() >= 1024) {
                    kept_by_fill.clear();
                }
                kept_by_fill[fill_lookup] = {array_key, kept.serial};
            }
            if (separate != nullptr) {
                separate->arrays.push_back({kept.serial, &kept.entries});
            } else {
                guest_descriptor_queue.AddEntries(
                    std::span<const DescriptorUpdateEntry>{kept.entries.data(), kept.entries.size()});
            }
            views += desc.count;
            samplers += desc.count;
            rescaling.PushTexture(kept.rescaled);
            continue;
        }
        for (u32 index = 0; index < desc.count; ++index) {
            const VideoCommon::ImageViewId image_view_id{(views++)->id};
            const VideoCommon::SamplerId sampler_id{*(samplers++)};
            const SampledEntry entry = resolve(image_view_id, sampler_id);
            guest_descriptor_queue.AddSampledImage(entry.view, entry.sampler);
            is_rescaled |= entry.rescaled;
        }
        rescaling.PushTexture(is_rescaled);
    }
    for (const auto& desc : info.image_descriptors) {
        bool is_rescaled{};
        for (u32 index = 0; index < desc.count; ++index) {
            const VideoCommon::ImageViewId image_view_id{(views++)->id};
            ImageView& image_view{texture_cache.GetImageView(image_view_id)};
            const VkImageView vk_image_view{
                image_view.StorageView(desc.type, desc.format, desc.is_byte_addressed,
                                       desc.read_format)};
            if (desc.is_written) {
                texture_cache.MarkStorageWrite(image_view_id);
            }
            guest_descriptor_queue.AddImage(vk_image_view);
            if (rescaling_active) {
                is_rescaled |= texture_cache.IsRescaling(image_view);
            }
        }
        rescaling.PushImage(is_rescaled);
    }
}

} // namespace Vulkan
